/*****************************************************************************
 * wam - a distilled Warren Abstract Machine for Prolog.
 *
 * A clause set and a query are compiled to WAM instructions, then run on a
 * heap of tagged cells, an environment/choice-point stack and a trail.  The
 * dumps after every stage go to stderr; the query's write/nl output goes to
 * stdout.
 *****************************************************************************/

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_ATOM 32
#define MAX_FUNCTOR 16
#define MAX_ARGS 4
#define MAX_TERM 512
#define MAX_VARS 16
#define MAX_PRED 16
#define MAX_PRED_CLAUSES 8
#define MAX_CLAUSES 64
#define MAX_GOALS 8
#define MAX_CODE 1024
#define MAX_HEAP 1024
#define MAX_STACK 1024
#define MAX_TRAIL 512
#define MAX_PDL 128
#define MAX_QUERIES 32
#define MAX_SOLUTIONS 16
#define MAX_RENDER 96

/*****************************************************************************
 * Atoms, functors and terms.
 *****************************************************************************/

static char atoms[MAX_ATOM][32];
static int natoms;

static char functor_names[MAX_FUNCTOR][32];
static int functor_arity[MAX_FUNCTOR];
static int nfunctors;

static int A_CUT;

static int atom_id(const char *name)
{
    int i;

    for (i = 0; i < natoms; i++) {
        if (strcmp(atoms[i], name) == 0) {
            return i;
        }
    }
    strncpy(atoms[natoms], name, sizeof(atoms[natoms]) - 1);
    atoms[natoms][sizeof(atoms[natoms]) - 1] = '\0';
    natoms++;
    return natoms - 1;
}

static int functor_id(const char *name, int arity)
{
    int i;

    for (i = 0; i < nfunctors; i++) {
        if (functor_arity[i] == arity && strcmp(functor_names[i], name) == 0) {
            return i;
        }
    }
    strncpy(functor_names[nfunctors], name, sizeof(functor_names[nfunctors]) - 1);
    functor_names[nfunctors][sizeof(functor_names[nfunctors]) - 1] = '\0';
    functor_arity[nfunctors] = arity;
    nfunctors++;
    return nfunctors - 1;
}

typedef enum { TERM_VAR, TERM_INT, TERM_ATOM, TERM_STR } TermKind;

typedef struct Term Term;
struct Term {
    TermKind kind;
    int a;              /* variable index, integer, atom id or functor id */
    int n;              /* structure arity */
    Term *arg[MAX_ARGS];
};

static Term terms[MAX_TERM];
static int nterms;

static Term *term_new(TermKind kind)
{
    Term *t = &terms[nterms];

    nterms++;
    t->kind = kind;
    t->a = 0;
    t->n = 0;
    return t;
}

static Term *t_int(int value)
{
    Term *t = term_new(TERM_INT);

    t->a = value;
    return t;
}

static Term *t_atom(const char *name)
{
    Term *t = term_new(TERM_ATOM);

    t->a = atom_id(name);
    return t;
}

static Term *t_str1(const char *name, Term *a)
{
    Term *t = term_new(TERM_STR);

    t->a = functor_id(name, 1);
    t->n = 1;
    t->arg[0] = a;
    return t;
}

static Term *t_str2(const char *name, Term *a, Term *chp)
{
    Term *t = term_new(TERM_STR);

    t->a = functor_id(name, 2);
    t->n = 2;
    t->arg[0] = a;
    t->arg[1] = chp;
    return t;
}

/*****************************************************************************
 * Clause and query builders.  Variable names are interned per clause, which
 * normalises every clause to X1, X2, ... in order of first appearance.
 *****************************************************************************/

static char var_names[MAX_VARS][16];
static int nvars;

static int var_slot(const char *name)
{
    int i;

    for (i = 0; i < nvars; i++) {
        if (strcmp(var_names[i], name) == 0) {
            return i;
        }
    }
    strncpy(var_names[nvars], name, sizeof(var_names[nvars]) - 1);
    var_names[nvars][sizeof(var_names[nvars]) - 1] = '\0';
    nvars++;
    return nvars - 1;
}

static Term *t_var(const char *name)
{
    Term *t = term_new(TERM_VAR);

    t->a = var_slot(name);
    return t;
}

typedef struct {
    int atom;
    int nargs;
    Term *arg[MAX_ARGS];
} Goal;

typedef struct {
    int atom;
    int arity;
    int clauses[MAX_PRED_CLAUSES];
    int nclauses;
    int entry;
    int builtin;
} Pred;

typedef struct {
    int pred;
    int nargs;
    Term *head[MAX_ARGS];
    Goal body[MAX_GOALS];
    int nbody;
    int nvars;
} Clause;

typedef struct {
    Goal goal[MAX_GOALS];
    int ngoals;
    int nvars;
} Query;

static Pred preds[MAX_PRED];
static int npreds;
static Clause clauses[MAX_CLAUSES];
static int nclauses;
static Query queries[MAX_QUERIES];
static int nqueries;

static Clause *cur_clause;
static Query *cur_query;
static bool in_query;

static int pred_id(int atom, int arity)
{
    int i;

    for (i = 0; i < npreds; i++) {
        if (preds[i].arity == arity && preds[i].atom == atom) {
            return i;
        }
    }
    preds[npreds].atom = atom;
    preds[npreds].arity = arity;
    preds[npreds].nclauses = 0;
    preds[npreds].entry = -1;
    preds[npreds].builtin = -1;
    npreds++;
    return npreds - 1;
}

static void clause_begin(const char *name, int arity)
{
    int atom = atom_id(name);
    int pred = pred_id(atom, arity);

    nvars = 0;
    in_query = false;
    cur_clause = &clauses[nclauses];
    cur_clause->pred = pred;
    cur_clause->nargs = 0;
    cur_clause->nbody = 0;
    cur_clause->nvars = 0;
    preds[pred].clauses[preds[pred].nclauses] = nclauses;
    preds[pred].nclauses++;
}

static void head_arg(Term *t)
{
    cur_clause->head[cur_clause->nargs] = t;
    cur_clause->nargs++;
}

static void clause_end(void)
{
    cur_clause->nvars = nvars;
    nclauses++;
}

static void goal_store(Goal *g, int atom, int nargs, Term *a, Term *chp)
{
    g->atom = atom;
    g->nargs = nargs;
    if (nargs > 0) {
        g->arg[0] = a;
    }
    if (nargs > 1) {
        g->arg[1] = chp;
    }
}

static void goal0(const char *name)
{
    if (in_query) {
        goal_store(&cur_query->goal[cur_query->ngoals], atom_id(name), 0, NULL, NULL);
        cur_query->ngoals++;
    } else {
        goal_store(&cur_clause->body[cur_clause->nbody], atom_id(name), 0, NULL, NULL);
        cur_clause->nbody++;
    }
}

static void goal1(const char *name, Term *a)
{
    if (in_query) {
        goal_store(&cur_query->goal[cur_query->ngoals], atom_id(name), 1, a, NULL);
        cur_query->ngoals++;
    } else {
        goal_store(&cur_clause->body[cur_clause->nbody], atom_id(name), 1, a, NULL);
        cur_clause->nbody++;
    }
}

static void goal2(const char *name, Term *a, Term *chp)
{
    if (in_query) {
        goal_store(&cur_query->goal[cur_query->ngoals], atom_id(name), 2, a, chp);
        cur_query->ngoals++;
    } else {
        goal_store(&cur_clause->body[cur_clause->nbody], atom_id(name), 2, a, chp);
        cur_clause->nbody++;
    }
}

static void goal4(const char *name, Term *a, Term *chp, Term *c, Term *d)
{
    Goal *g;
    int atom = atom_id(name);
    int nargs = 4;

    if (in_query) {
        g = &cur_query->goal[cur_query->ngoals];
        cur_query->ngoals++;
    } else {
        g = &cur_clause->body[cur_clause->nbody];
        cur_clause->nbody++;
    }
    g->atom = atom;
    g->nargs = nargs;
    g->arg[0] = a;
    g->arg[1] = chp;
    g->arg[2] = c;
    g->arg[3] = d;
}

static void query_begin(void)
{
    nvars = 0;
    in_query = true;
    cur_query = &queries[nqueries];
    cur_query->ngoals = 0;
    cur_query->nvars = 0;
}

static void query_end(void)
{
    cur_query->nvars = nvars;
    nqueries++;
    in_query = false;
}
/*****************************************************************************
 * Printing of the clause set (stage_clauses) and of instructions.
 *****************************************************************************/

static void print_atom(int id)
{
    fputs(atoms[id], stderr);
}

static void print_functor(int id)
{
    fputs(functor_names[id], stderr);
}

static void print_term(const Term *t)
{
    int i;

    if (t->kind == TERM_VAR) {
        fprintf(stderr, "X%d", t->a + 1);
    } else if (t->kind == TERM_INT) {
        fprintf(stderr, "%d", t->a);
    } else if (t->kind == TERM_ATOM) {
        print_atom(t->a);
    } else {
        print_functor(t->a);
        fputc('(', stderr);
        for (i = 0; i < t->n; i++) {
            if (i > 0) {
                fputs(", ", stderr);
            }
            print_term(t->arg[i]);
        }
        fputc(')', stderr);
    }
}

static void print_goal(const Goal *g)
{
    int i;

    print_atom(g->atom);
    if (g->nargs > 0) {
        fputc('(', stderr);
        for (i = 0; i < g->nargs; i++) {
            if (i > 0) {
                fputs(", ", stderr);
            }
            print_term(g->arg[i]);
        }
        fputc(')', stderr);
    }
}

static void stage_clauses(void)
{
    int c;
    int q;
    int i;

    fputs("== stage_clauses ==\n", stderr);
    fputs("the program is a clause set over these predicates:\n", stderr);
    for (i = 0; i < npreds; i++) {
        fputs("  ", stderr);
        print_atom(preds[i].atom);
        fprintf(stderr, "/%d, %d clause(s)\n", preds[i].arity, preds[i].nclauses);
    }
    for (c = 0; c < nclauses; c++) {
        fprintf(stderr, "clause %d: ", c + 1);
        print_atom(preds[clauses[c].pred].atom);
        if (clauses[c].nargs > 0) {
            fputc('(', stderr);
            for (i = 0; i < clauses[c].nargs; i++) {
                if (i > 0) {
                    fputs(", ", stderr);
                }
                print_term(clauses[c].head[i]);
            }
            fputc(')', stderr);
        }
        if (clauses[c].nbody == 0) {
            fputs(".\n", stderr);
        } else {
            fputs(" :-\n    ", stderr);
            for (i = 0; i < clauses[c].nbody; i++) {
                if (i > 0) {
                    fputs(",\n    ", stderr);
                }
                print_goal(&clauses[c].body[i]);
            }
            fputs(".\n", stderr);
        }
    }
    for (q = 0; q < nqueries; q++) {
        fprintf(stderr, "query %d: ?-\n    ", q + 1);
        for (i = 0; i < queries[q].ngoals; i++) {
            if (i > 0) {
                fputs(",\n    ", stderr);
            }
            print_goal(&queries[q].goal[i]);
        }
        fputs(".\n", stderr);
    }
}

/*****************************************************************************
 * Instructions.  A register is kind*32 + zero-based index, where the kind is
 * an argument register A, a temporary X or a permanent Y.
 *****************************************************************************/

typedef enum { TAG_REF, TAG_STR, TAG_FUN, TAG_CON, TAG_INT } CellTag;

typedef enum { B_IS, B_LT, B_WRITE, B_NL, B_UNDEF } Builtin;

typedef struct {
    unsigned char tag;
    int val;
} Cell;

typedef enum {
    OP_ALLOCATE,
    OP_DEALLOCATE,
    OP_GET_STRUCTURE,
    OP_GET_VARIABLE,
    OP_GET_VALUE,
    OP_GET_CONSTANT,
    OP_PUT_STRUCTURE,
    OP_PUT_VARIABLE,
    OP_PUT_VALUE,
    OP_PUT_CONSTANT,
    OP_UNIFY_VARIABLE,
    OP_UNIFY_VALUE,
    OP_UNIFY_CONSTANT,
    OP_BUILTIN,
    OP_CALL,
    OP_PROCEED,
    OP_TRY_ME_ELSE,
    OP_RETRY_ME_ELSE,
    OP_TRUST_ME,
    OP_NECK_CUT
} Op;

#define REG_A 0
#define REG_X 1
#define REG_Y 2
#define REG(kind, index) ((kind) * 32 + (index))

typedef struct {
    Op op;
    int reg1;
    int reg2;
    int functor;
    int label;
    int atom;
    int arity;
    int pred;
    int n;
    CellTag ctag;
    int cval;
    char text[72];
} Instr;

static Instr code[MAX_CODE];
static int ncode;
static int query_entry[MAX_QUERIES];

static void reg_name(int reg, char *buf, size_t size)
{
    int kind = reg / 32;
    int index = reg % 32;
    char letter = 'A';

    if (kind == REG_X) {
        letter = 'X';
    } else if (kind == REG_Y) {
        letter = 'Y';
    }
    snprintf(buf, size, "%c%d", letter, index + 1);
}

static int emit(Op op)
{
    Instr *in = &code[ncode];

    memset(in, 0, sizeof(*in));
    in->op = op;
    return ncode++;
}

static int emit0(Op op, const char *name)
{
    int idx = emit(op);

    snprintf(code[idx].text, sizeof(code[idx].text), "%s", name);
    return idx;
}

static int emit_reg1(Op op, const char *name, int reg)
{
    int idx = emit(op);
    char r[8];

    reg_name(reg, r, sizeof(r));
    snprintf(code[idx].text, sizeof(code[idx].text), "%s %s", name, r);
    code[idx].reg1 = reg;
    return idx;
}

static int emit_reg2(Op op, const char *name, int r1, int r2)
{
    int idx = emit(op);
    char a[8];
    char chp[8];

    reg_name(r1, a, sizeof(a));
    reg_name(r2, chp, sizeof(chp));
    snprintf(code[idx].text, sizeof(code[idx].text), "%s %s, %s", name, a, chp);
    code[idx].reg1 = r1;
    code[idx].reg2 = r2;
    return idx;
}

static int emit_fun_reg(Op op, const char *name, int functor, int reg)
{
    int idx = emit(op);
    char r[8];
    char f[40];

    reg_name(reg, r, sizeof(r));
    snprintf(f, sizeof(f), "%s/%d", functor_names[functor], functor_arity[functor]);
    snprintf(code[idx].text, sizeof(code[idx].text), "%s %s, %s", name, f, r);
    code[idx].functor = functor;
    code[idx].reg1 = reg;
    return idx;
}

static int emit_const(Op op, const char *name, CellTag tag, int value, int reg)
{
    int idx = emit(op);
    char r[8];
    char c[40];

    if (tag == TAG_INT) {
        snprintf(c, sizeof(c), "%d", value);
    } else {
        snprintf(c, sizeof(c), "%s", atoms[value]);
    }
    if (reg < 0) {
        snprintf(code[idx].text, sizeof(code[idx].text), "%s %s", name, c);
    } else {
        reg_name(reg, r, sizeof(r));
        snprintf(code[idx].text, sizeof(code[idx].text), "%s %s, %s", name, c, r);
    }
    code[idx].ctag = tag;
    code[idx].cval = value;
    code[idx].reg1 = reg;
    return idx;
}

static int emit_allocate(int n)
{
    int idx = emit(OP_ALLOCATE);

    snprintf(code[idx].text, sizeof(code[idx].text), "allocate %d", n);
    code[idx].n = n;
    return idx;
}

static int find_pred(int atom, int arity)
{
    int i;

    for (i = 0; i < npreds; i++) {
        if (preds[i].arity == arity && preds[i].atom == atom) {
            return i;
        }
    }
    return -1;
}

static int emit_call(int atom, int arity)
{
    int idx = emit(OP_CALL);

    snprintf(code[idx].text, sizeof(code[idx].text), "call %s/%d", atoms[atom], arity);
    code[idx].atom = atom;
    code[idx].arity = arity;
    code[idx].pred = find_pred(atom, arity);
    return idx;
}

static int emit_jump(Op op, const char *name)
{
    int idx = emit(op);

    snprintf(code[idx].text, sizeof(code[idx].text), "%s L?", name);
    return idx;
}

static void patch_jump(int idx, int label)
{
    const char *name = "try_me_else";

    if (code[idx].op == OP_RETRY_ME_ELSE) {
        name = "retry_me_else";
    }
    code[idx].label = label;
    snprintf(code[idx].text, sizeof(code[idx].text), "%s L%d", name, label);
}

/*****************************************************************************
 * Compiler: clauses to WAM instructions.
 *****************************************************************************/

static int x_of[MAX_VARS];
static int y_of[MAX_VARS];
static int clause_nx;
static int clause_ny;
static int pred_end[MAX_PRED];

static void count_term_vars(const Term *t, int *counts)
{
    int i;

    if (t->kind == TERM_VAR) {
        counts[t->a]++;
    } else if (t->kind == TERM_STR) {
        for (i = 0; i < t->n; i++) {
            count_term_vars(t->arg[i], counts);
        }
    }
}

static void mark_term_vars(const Term *t, bool *seen)
{
    int i;

    if (t->kind == TERM_VAR) {
        seen[t->a] = true;
    } else if (t->kind == TERM_STR) {
        for (i = 0; i < t->n; i++) {
            mark_term_vars(t->arg[i], seen);
        }
    }
}

/* A variable is permanent when it must survive a call: it occurs in the head
 * and in a body goal, or in two body goals.  Everything else stays in an X
 * register.  The book's unsafe-variable and trimming analyses are dropped. */
static void classify_vars(const Clause *c, bool *perm)
{
    int head[MAX_VARS] = {0};
    int body[MAX_VARS] = {0};
    bool seen[MAX_VARS];
    int v;
    int i;

    for (i = 0; i < c->nargs; i++) {
        count_term_vars(c->head[i], head);
    }
    for (i = 0; i < c->nbody; i++) {
        int a;

        memset(seen, 0, sizeof(seen));
        for (a = 0; a < c->body[i].nargs; a++) {
            mark_term_vars(c->body[i].arg[a], seen);
        }
        for (v = 0; v < c->nvars; v++) {
            if (seen[v]) {
                body[v]++;
            }
        }
    }
    for (v = 0; v < c->nvars; v++) {
        perm[v] = (head[v] > 0 && body[v] > 0) || body[v] >= 2;
    }
}

static void assign_regs(const Clause *c, const bool *perm)
{
    int nx = 0;
    int ny = 0;
    int v;

    for (v = 0; v < c->nvars; v++) {
        x_of[v] = -1;
        y_of[v] = -1;
        if (perm[v]) {
            y_of[v] = ny;
            ny++;
        } else {
            x_of[v] = nx;
            nx++;
        }
    }
    clause_nx = nx;
    clause_ny = ny;
}

static int var_reg(int v)
{
    if (y_of[v] >= 0) {
        return REG(REG_Y, y_of[v]);
    }
    return REG(REG_X, x_of[v]);
}

/* A structure argument of a structure is written as an unify_variable into a
 * fresh X register, and the structure is built after the whole argument list
 * has been written.  Otherwise the write cursor would move into the nested
 * structure before the outer one was complete. */
typedef struct {
    int functor;
    const Term *term;
    int reg;
} BuildTask;

static BuildTask build_tasks[MAX_CODE];
static int build_queued;
static int build_done;

static void compile_unify(const Term *t, bool *first, int *next_x);

static void flush_build(bool *first, int *next_x)
{
    while (build_done < build_queued) {
        BuildTask task = build_tasks[build_done];
        int i;

        build_done++;
        emit_fun_reg(OP_GET_STRUCTURE, "get_structure", task.functor, task.reg);
        for (i = 0; i < task.term->n; i++) {
            compile_unify(task.term->arg[i], first, next_x);
        }
    }
}

static void compile_unify(const Term *t, bool *first, int *next_x)
{
    int tmp;

    if (t->kind == TERM_VAR) {
        if (first[t->a]) {
            emit_reg1(OP_UNIFY_VALUE, "unify_value", var_reg(t->a));
        } else {
            emit_reg1(OP_UNIFY_VARIABLE, "unify_variable", var_reg(t->a));
            first[t->a] = true;
        }
    } else if (t->kind == TERM_INT) {
        emit_const(OP_UNIFY_CONSTANT, "unify_constant", TAG_INT, t->a, -1);
    } else if (t->kind == TERM_ATOM) {
        emit_const(OP_UNIFY_CONSTANT, "unify_constant", TAG_CON, t->a, -1);
    } else {
        tmp = *next_x;
        (*next_x)++;
        emit_reg1(OP_UNIFY_VARIABLE, "unify_variable", REG(REG_X, tmp));
        build_tasks[build_queued].functor = t->a;
        build_tasks[build_queued].term = t;
        build_tasks[build_queued].reg = REG(REG_X, tmp);
        build_queued++;
    }
}

static void compile_head_arg(const Term *t, int areg, bool *first, int *next_x)
{
    int i;

    if (t->kind == TERM_VAR) {
        if (first[t->a]) {
            emit_reg2(OP_GET_VALUE, "get_value", var_reg(t->a), areg);
        } else {
            emit_reg2(OP_GET_VARIABLE, "get_variable", var_reg(t->a), areg);
            first[t->a] = true;
        }
    } else if (t->kind == TERM_INT) {
        emit_const(OP_GET_CONSTANT, "get_constant", TAG_INT, t->a, areg);
    } else if (t->kind == TERM_ATOM) {
        emit_const(OP_GET_CONSTANT, "get_constant", TAG_CON, t->a, areg);
    } else {
        emit_fun_reg(OP_GET_STRUCTURE, "get_structure", t->a, areg);
        for (i = 0; i < t->n; i++) {
            compile_unify(t->arg[i], first, next_x);
        }
        flush_build(first, next_x);
    }
}

static void compile_body_arg(const Term *t, int areg, bool *first, int *next_x)
{
    int i;

    if (t->kind == TERM_VAR) {
        if (first[t->a]) {
            emit_reg2(OP_PUT_VALUE, "put_value", var_reg(t->a), areg);
        } else {
            emit_reg2(OP_PUT_VARIABLE, "put_variable", var_reg(t->a), areg);
            first[t->a] = true;
        }
    } else if (t->kind == TERM_INT) {
        emit_const(OP_PUT_CONSTANT, "put_constant", TAG_INT, t->a, areg);
    } else if (t->kind == TERM_ATOM) {
        emit_const(OP_PUT_CONSTANT, "put_constant", TAG_CON, t->a, areg);
    } else {
        emit_fun_reg(OP_PUT_STRUCTURE, "put_structure", t->a, areg);
        for (i = 0; i < t->n; i++) {
            compile_unify(t->arg[i], first, next_x);
        }
        flush_build(first, next_x);
    }
}

static void compile_goal(const Goal *g, bool *first, int *next_x)
{
    int i;

    if (g->atom == A_CUT) {
        emit0(OP_NECK_CUT, "neck_cut");
        return;
    }
    for (i = 0; i < g->nargs; i++) {
        compile_body_arg(g->arg[i], REG(REG_A, i), first, next_x);
    }
    emit_call(g->atom, g->nargs);
}

static void compile_clause(const Clause *c)
{
    bool perm[MAX_VARS];
    bool first[MAX_VARS];
    int next_x;
    int i;

    memset(first, 0, sizeof(first));
    build_queued = 0;
    build_done = 0;
    classify_vars(c, perm);
    assign_regs(c, perm);
    if (clause_ny > 0 || c->nbody > 0) {
        emit_allocate(clause_ny);
    }
    next_x = clause_nx;
    for (i = 0; i < c->nargs; i++) {
        compile_head_arg(c->head[i], REG(REG_A, i), first, &next_x);
    }
    for (i = 0; i < c->nbody; i++) {
        compile_goal(&c->body[i], first, &next_x);
    }
    if (clause_ny > 0 || c->nbody > 0) {
        emit0(OP_DEALLOCATE, "deallocate");
    }
    emit0(OP_PROCEED, "proceed");
}

static void compile_pred(int pid)
{
    Pred *pc = &preds[pid];
    int k;
    int jump;

    pc->entry = ncode;
    if (pc->builtin >= 0) {
        int idx = emit(OP_BUILTIN);

        snprintf(code[idx].text, sizeof(code[idx].text), "builtin %s/%d",
                 atoms[pc->atom], pc->arity);
        code[idx].n = pc->builtin;
        code[idx].atom = pc->atom;
        code[idx].arity = pc->arity;
        emit0(OP_PROCEED, "proceed");
        pred_end[pid] = ncode;
        return;
    }
    for (k = 0; k < pc->nclauses; k++) {
        jump = -1;
        if (pc->nclauses > 1) {
            if (k == 0) {
                jump = emit_jump(OP_TRY_ME_ELSE, "try_me_else");
            } else if (k + 1 < pc->nclauses) {
                jump = emit_jump(OP_RETRY_ME_ELSE, "retry_me_else");
            } else {
                emit0(OP_TRUST_ME, "trust_me");
            }
        }
        compile_clause(&clauses[pc->clauses[k]]);
        if (jump >= 0) {
            patch_jump(jump, ncode);
        }
    }
    pred_end[pid] = ncode;
}

static void compile_query(int qi)
{
    const Query *q = &queries[qi];
    bool first[MAX_VARS];
    int next_x = 0;
    int v;
    int i;

    memset(first, 0, sizeof(first));
    build_queued = 0;
    build_done = 0;
    for (v = 0; v < q->nvars; v++) {
        x_of[v] = -1;
        y_of[v] = v;
    }
    clause_nx = 0;
    clause_ny = q->nvars;
    query_entry[qi] = ncode;
    emit_allocate(q->nvars);
    for (i = 0; i < q->ngoals; i++) {
        compile_goal(&q->goal[i], first, &next_x);
    }
    emit0(OP_DEALLOCATE, "deallocate");
    emit0(OP_PROCEED, "proceed");
}

/* A call whose predicate has no clauses is resolved to the undefined-procedure
 * builtin, which reports the name and fails when the machine reaches it. */
static void resolve_calls(void)
{
    int i;

    for (i = 0; i < ncode; i++) {
        if (code[i].op == OP_CALL) {
            int pid = find_pred(code[i].atom, code[i].arity);

            if (pid < 0) {
                pid = pred_id(code[i].atom, code[i].arity);
                preds[pid].builtin = B_UNDEF;
            }
            code[i].pred = pid;
        }
    }
}

static void add_builtin_pred(const char *name, int arity, Builtin builtin)
{
    int pid = pred_id(atom_id(name), arity);

    preds[pid].builtin = (int)builtin;
}

static void stage_compile(void)
{
    bool is_label[MAX_CODE];
    int i;
    int pc;

    fputs("== stage_compile ==\n", stderr);
    memset(is_label, 0, sizeof(is_label));
    add_builtin_pred("is", 2, B_IS);
    add_builtin_pred("<", 2, B_LT);
    add_builtin_pred("write", 1, B_WRITE);
    add_builtin_pred("nl", 0, B_NL);
    for (pc = 0; pc < npreds; pc++) {
        compile_pred(pc);
    }
    for (i = 0; i < nqueries; i++) {
        compile_query(i);
    }
    resolve_calls();
    for (pc = 0; pc < npreds; pc++) {
        if (preds[pc].entry < 0) {
            compile_pred(pc);
        }
    }
    for (i = 0; i < ncode; i++) {
        if (code[i].op == OP_TRY_ME_ELSE || code[i].op == OP_RETRY_ME_ELSE) {
            is_label[code[i].label] = true;
        }
    }
    fputs("predicate table:\n", stderr);
    for (pc = 0; pc < npreds; pc++) {
        fprintf(stderr, "  %s/%d: %d clause(s), entry %d, end %d",
                atoms[preds[pc].atom], preds[pc].arity, preds[pc].nclauses,
                preds[pc].entry, pred_end[pc]);
        if (preds[pc].builtin >= 0) {
            fputs(" (builtin)", stderr);
        }
        fputc('\n', stderr);
    }
    for (pc = 0; pc < npreds; pc++) {
        fprintf(stderr, "predicate %s/%d:\n", atoms[preds[pc].atom], preds[pc].arity);
        for (i = preds[pc].entry; i < pred_end[pc]; i++) {
            if (is_label[i]) {
                fprintf(stderr, "L%d:\n", i);
            }
            fprintf(stderr, "  %3d: %s\n", i, code[i].text);
        }
    }
    for (i = 0; i < nqueries; i++) {
        int end = (i + 1 < nqueries) ? query_entry[i + 1] : ncode;

        fprintf(stderr, "query %d:\n", i + 1);
        fprintf(stderr, "  %3d: %s\n", query_entry[i], code[query_entry[i]].text);
        for (int j = query_entry[i] + 1; j < end; j++) {
            fprintf(stderr, "  %3d: %s\n", j, code[j].text);
        }
    }
}

/*****************************************************************************
 * The machine: heap, environment and choice-point stack, trail, registers.
 *****************************************************************************/

static Cell heap[MAX_HEAP];
static int htop;
static int hmark;
static Cell stack[MAX_STACK];
static int env;
static int chp;
static int cut_barrier;
static int cont;
static int pc;
static int num_args;
static Cell areg[MAX_ARGS];
static Cell xreg[MAX_VARS];
static int trail[MAX_TRAIL];
static int tptr;

static bool read_mode;
static int sreg;

static int trace_steps;
static int query_frame;

#define TRACE_LIMIT 60

static void addr_name(int addr, char *buf, size_t size)
{
    snprintf(buf, size, "h%d", addr);
}

static Cell *cell_ptr(int addr)
{
    return &heap[addr];
}

static Cell cell_make(CellTag tag, int value)
{
    Cell c;

    c.tag = (unsigned char)tag;
    c.val = value;
    return c;
}

static Cell deref(Cell c)
{
    for (;;) {
        Cell *home;

        if (c.tag != TAG_REF) {
            return c;
        }
        home = cell_ptr(c.val);
        if (home->tag == TAG_REF && home->val == c.val) {
            return c;
        }
        c = *home;
    }
}

static bool conditional(int addr)
{
    return addr < hmark;
}

static void trail_push(int addr)
{
    trail[tptr] = addr;
    tptr++;
}

static void bind(Cell ref, Cell value)
{
    Cell *home = cell_ptr(ref.val);

    *home = value;
    if (conditional(ref.val)) {
        trail_push(ref.val);
    }
}

static bool unify(Cell left, Cell right)
{
    Cell pdl[MAX_PDL];
    int sp = 0;

    pdl[sp] = left;
    sp++;
    pdl[sp] = right;
    sp++;
    while (sp > 0) {
        Cell x;
        Cell y;
        int i;

        sp--;
        y = deref(pdl[sp]);
        sp--;
        x = deref(pdl[sp]);
        if (x.tag == TAG_REF && y.tag == TAG_REF && x.val == y.val) {
            continue;
        }
        if (x.tag == TAG_REF) {
            bind(x, y);
            continue;
        }
        if (y.tag == TAG_REF) {
            bind(y, x);
            continue;
        }
        if (x.tag == TAG_STR && y.tag == TAG_STR) {
            int fx = heap[x.val].val;
            int fy = heap[y.val].val;
            int n;

            if (fx != fy) {
                return false;
            }
            n = functor_arity[fx];
            for (i = n - 1; i >= 0; i--) {
                pdl[sp] = heap[x.val + 1 + i];
                sp++;
                pdl[sp] = heap[y.val + 1 + i];
                sp++;
            }
            continue;
        }
        if (x.tag != y.tag) {
            return false;
        }
        if (x.val != y.val) {
            return false;
        }
    }
    return true;
}

static void unwind_trail(int to)
{
    while (tptr > to) {
        int addr;
        char name[16];
        Cell ref;

        tptr--;
        addr = trail[tptr];
        addr_name(addr, name, sizeof(name));
        fprintf(stderr, "  undo trail[%d] = %s, reset to REF %s\n", tptr, name, name);
        ref = cell_make(TAG_REF, addr);
        *cell_ptr(addr) = ref;
    }
}

static int stack_top_after(void)
{
    int top_e = 0;
    int top_b = 0;

    if (env >= 0) {
        top_e = env + 3 + stack[env + 2].val;
    }
    if (chp >= 0) {
        top_b = chp + 7 + stack[chp].val;
    }
    if (top_e > top_b) {
        return top_e;
    }
    return top_b;
}

static Cell reg_get(int reg)
{
    int kind = reg / 32;
    int index = reg % 32;

    if (kind == REG_A) {
        return areg[index];
    }
    if (kind == REG_X) {
        return xreg[index];
    }
    return stack[env + 3 + index];
}

static void reg_set(int reg, Cell c)
{
    int kind = reg / 32;
    int index = reg % 32;

    if (kind == REG_A) {
        areg[index] = c;
    } else if (kind == REG_X) {
        xreg[index] = c;
    } else {
        stack[env + 3 + index] = c;
    }
}

static Cell heap_ref(void)
{
    Cell c = cell_make(TAG_REF, htop);

    heap[htop] = c;
    htop++;
    return c;
}

static Cell heap_cell(Cell c)
{
    heap[htop] = c;
    htop++;
    return c;
}

/*****************************************************************************
 * Builtins and term rendering.
 *****************************************************************************/

static int F_PLUS;
static int F_MINUS;
static int F_STAR;

static void init_names(void)
{
    A_CUT = atom_id("!");
    F_PLUS = functor_id("+", 2);
    F_MINUS = functor_id("-", 2);
    F_STAR = functor_id("*", 2);
}

static bool eval(Cell c, int *out)
{
    Cell d = deref(c);
    int f;
    int a = 0;
    int second = 0;
    bool oka;
    bool okb;

    if (d.tag == TAG_INT) {
        *out = d.val;
        return true;
    }
    if (d.tag != TAG_STR) {
        return false;
    }
    if (functor_arity[heap[d.val].val] != 2) {
        return false;
    }
    f = heap[d.val].val;
    oka = eval(heap[d.val + 1], &a);
    okb = eval(heap[d.val + 2], &second);
    if (!oka || !okb) {
        return false;
    }
    if (f == F_PLUS) {
        *out = a + second;
    } else if (f == F_MINUS) {
        *out = a - second;
    } else if (f == F_STAR) {
        *out = a * second;
    } else {
        return false;
    }
    return true;
}

static void render_term(Cell c, char *buf, size_t size)
{
    Cell d = deref(c);
    size_t used;

    switch (d.tag) {
    case TAG_INT:
        snprintf(buf, size, "%d", d.val);
        break;
    case TAG_CON:
        snprintf(buf, size, "%s", atoms[d.val]);
        break;
    case TAG_STR:
    {
        int f = heap[d.val].val;
        int n = functor_arity[f];
        int i;

        snprintf(buf, size, "%s(", functor_names[f]);
        for (i = 0; i < n; i++) {
            char part[MAX_RENDER];

            render_term(heap[d.val + 1 + i], part, sizeof(part));
            used = strlen(buf);
            snprintf(buf + used, size - used, "%s%s", i > 0 ? "," : "", part);
        }
        used = strlen(buf);
        snprintf(buf + used, size - used, ")");
        break;
    }
    default:
        snprintf(buf, size, "_");
        break;
    }
}

static void write_term(Cell c)
{
    char buf[MAX_RENDER];

    render_term(c, buf, sizeof(buf));
    fputs(buf, stdout);
}

static void cell_short(Cell c, char *buf, size_t size)
{
    char name[16];

    if (c.tag == TAG_REF) {
        addr_name(c.val, name, sizeof(name));
        snprintf(buf, size, "REF %s", name);
    } else if (c.tag == TAG_STR) {
        addr_name(c.val, name, sizeof(name));
        snprintf(buf, size, "STR %s", name);
    } else if (c.tag == TAG_FUN) {
        snprintf(buf, size, "FUN %s/%d", functor_names[c.val], functor_arity[c.val]);
    } else if (c.tag == TAG_CON) {
        snprintf(buf, size, "CON %s", atoms[c.val]);
    } else {
        snprintf(buf, size, "INT %d", c.val);
    }
}

static void print_cell(Cell c)
{
    char buf[MAX_RENDER];

    cell_short(c, buf, sizeof(buf));
    fprintf(stderr, "    %s\n", buf);
}

/*****************************************************************************
 * stage_execute: the instruction loop.
 *****************************************************************************/

static int query_nsolutions[MAX_QUERIES];
static char solution_text[MAX_QUERIES][MAX_SOLUTIONS][MAX_VARS][MAX_RENDER];

static void machine_reset(void)
{
    memset(heap, 0, sizeof(heap));
    memset(stack, 0, sizeof(stack));
    memset(areg, 0, sizeof(areg));
    memset(xreg, 0, sizeof(xreg));
    htop = 0;
    hmark = 0;
    env = -1;
    chp = -1;
    cut_barrier = -1;
    cont = -1;
    pc = 0;
    num_args = 0;
    tptr = 0;
    read_mode = false;
    sreg = 0;
    trace_steps = 0;
    query_frame = -1;
}

static void record_solution(int qi)
{
    const Query *q = &queries[qi];
    int s = query_nsolutions[qi];
    int v;

    for (v = 0; v < q->nvars; v++) {
        Cell c = stack[query_frame + 3 + v];

        render_term(c, solution_text[qi][s][v], MAX_RENDER);
    }
    query_nsolutions[qi] = s + 1;
}

static void print_choicepoint(int c)
{
    int n = stack[c].val;
    int i;

    fprintf(stderr, "  choicepoint %d: BP L%d, arity %d, CE %d, CP %d, B %d, TR %d, H %d, args [",
            c, stack[c + 4 + n].val, n, stack[c + 1 + n].val, stack[c + 2 + n].val,
            stack[c + 3 + n].val, stack[c + 5 + n].val, stack[c + 6 + n].val);
    for (i = 0; i < n; i++) {
        char buf[32];

        cell_short(stack[c + 1 + i], buf, sizeof(buf));
        fprintf(stderr, "%s%s", i > 0 ? ", " : "", buf);
    }
    fputs("]\n", stderr);
}

static void dump_state(void)
{
    int i;
    int fr;

    fprintf(stderr, "  final registers: H=%d TR=%d E=%d B=%d CP=%d\n", htop, tptr, env, chp, cont);
    fprintf(stderr, "  heap (%d cells):\n", htop);
    for (i = 0; i < htop; i++) {
        char name[16];
        char buf[32];

        addr_name(i, name, sizeof(name));
        cell_short(heap[i], buf, sizeof(buf));
        fprintf(stderr, "    %s: %s\n", name, buf);
    }
    fprintf(stderr, "  trail (%d entries):\n", tptr);
    for (i = 0; i < tptr; i++) {
        char name[16];

        addr_name(trail[i], name, sizeof(name));
        fprintf(stderr, "    trail[%d] = %s\n", i, name);
    }
    fputs("  environments (current first):\n", stderr);
    for (fr = env; fr >= 0; fr = stack[fr].val) {
        int n = stack[fr + 2].val;
        int k;

        fprintf(stderr, "    environment %d: CE %d, CP %d, %d Y slot(s)\n",
                fr, stack[fr].val, stack[fr + 1].val, n);
        for (k = 0; k < n; k++) {
            print_cell(stack[fr + 3 + k]);
        }
    }
}

static void execute_query(int qi)
{
    const Query *q = &queries[qi];

    machine_reset();
    query_nsolutions[qi] = 0;
    pc = query_entry[qi];
    fprintf(stderr, "query %d: entry %d, %d variable(s), %d goal(s)\n",
            qi + 1, pc, q->nvars, q->ngoals);
    while (pc >= 0) {
        const Instr *in = &code[pc];
        bool ok = true;

        if (trace_steps < TRACE_LIMIT) {
            char state[64];

            snprintf(state, sizeof(state), "E=%d B=%d H=%d TR=%d", env, chp, htop, tptr);
            fprintf(stderr, "step %d: %3d: %-30s %s\n", trace_steps, pc, in->text, state);
            trace_steps++;
        } else if (trace_steps == TRACE_LIMIT) {
            fprintf(stderr, "... trace truncated at %d steps\n", TRACE_LIMIT);
            trace_steps++;
        }
        switch (in->op) { // GCOVR_EXCL_BR_LINE: every opcode has a case below
        case OP_ALLOCATE:
        {
            int top = stack_top_after();
            int i;

            stack[top] = cell_make(TAG_INT, env);
            stack[top + 1] = cell_make(TAG_INT, cont);
            stack[top + 2] = cell_make(TAG_INT, in->n);
            for (i = 0; i < in->n; i++) {
                stack[top + 3 + i] = cell_make(TAG_INT, 0);
            }
            if (env < 0) {
                query_frame = top;
            }
            env = top;
            pc++;
            break;
        }
        case OP_DEALLOCATE:
            cont = stack[env + 1].val;
            env = stack[env].val;
            pc++;
            break;
        case OP_GET_STRUCTURE:
        {
            Cell a = deref(reg_get(in->reg1));

            if (a.tag == TAG_REF) {
                Cell s = cell_make(TAG_STR, htop + 1);

                heap[htop] = s;
                htop++;
                heap[htop] = cell_make(TAG_FUN, in->functor);
                htop++;
                bind(a, s);
                read_mode = false;
                sreg = 0;
                pc++;
            } else if (a.tag != TAG_STR || heap[a.val].val != in->functor) {
                ok = false;
            } else {
                read_mode = true;
                sreg = a.val + 1;
                pc++;
            }
            break;
        }
        case OP_GET_VARIABLE:
            reg_set(in->reg1, reg_get(in->reg2));
            pc++;
            break;
        case OP_GET_VALUE:
            ok = unify(reg_get(in->reg1), reg_get(in->reg2));
            if (ok) {
                pc++;
            }
            break;
        case OP_GET_CONSTANT:
        {
            Cell a = deref(reg_get(in->reg1));
            Cell c = cell_make(in->ctag, in->cval);

            if (a.tag == TAG_REF) {
                bind(a, c);
                pc++;
            } else if (a.tag == in->ctag && a.val == in->cval) {
                pc++;
            } else {
                ok = false;
            }
            break;
        }
        case OP_PUT_STRUCTURE:
        {
            Cell s = cell_make(TAG_STR, htop + 1);

            heap[htop] = s;
            htop++;
            heap[htop] = cell_make(TAG_FUN, in->functor);
            htop++;
            reg_set(in->reg1, s);
            read_mode = false;
            sreg = 0;
            pc++;
            break;
        }
        case OP_PUT_VARIABLE:
        {
            Cell c = heap_ref();

            reg_set(in->reg1, c);
            reg_set(in->reg2, c);
            pc++;
            break;
        }
        case OP_PUT_VALUE:
            reg_set(in->reg2, reg_get(in->reg1));
            pc++;
            break;
        case OP_PUT_CONSTANT:
            reg_set(in->reg1, cell_make(in->ctag, in->cval));
            pc++;
            break;
        case OP_UNIFY_VARIABLE:
            if (read_mode) {
                reg_set(in->reg1, heap[sreg]);
            } else {
                reg_set(in->reg1, heap_ref());
            }
            sreg++;
            pc++;
            break;
        case OP_UNIFY_VALUE:
            if (read_mode) {
                ok = unify(reg_get(in->reg1), heap[sreg]);
            } else {
                heap_cell(reg_get(in->reg1));
            }
            sreg++;
            if (ok) {
                pc++;
            }
            break;
        case OP_UNIFY_CONSTANT:
        {
            Cell c = cell_make(in->ctag, in->cval);

            if (read_mode) {
                ok = unify(c, heap[sreg]);
            } else {
                heap_cell(c);
            }
            sreg++;
            if (ok) {
                pc++;
            }
            break;
        }
        case OP_BUILTIN:
            if (in->n == B_IS) {
                int value = 0;

                ok = eval(areg[1], &value);
                if (ok) {
                    ok = unify(areg[0], cell_make(TAG_INT, value));
                }
                if (ok) {
                    pc++;
                }
            } else if (in->n == B_LT) {
                int left = 0;
                int right = 0;
                bool oka = eval(areg[0], &left);
                bool okb = eval(areg[1], &right);

                if ((oka & okb) && left < right) {
                    pc++;
                } else {
                    ok = false;
                }
            } else if (in->n == B_WRITE) {
                write_term(areg[0]);
                pc++;
            } else if (in->n == B_NL) {
                fputc('\n', stdout);
                pc++;
            } else {
                fprintf(stderr, "  undefined procedure %s/%d, fail\n", atoms[in->atom], in->arity);
                ok = false;
            }
            break;
        case OP_CALL:
            cont = pc + 1;
            num_args = in->arity;
            cut_barrier = chp;
            pc = preds[in->pred].entry;
            break;
        case OP_PROCEED:
            if (cont >= 0) {
                pc = cont;
            } else {
                record_solution(qi);
                if (chp >= 0) {
                    pc = stack[chp + 4 + stack[chp].val].val;
                } else {
                    pc = -1;
                }
            }
            break;
        case OP_TRY_ME_ELSE:
        {
            int nb = stack_top_after();
            int n = num_args;
            int i;

            stack[nb] = cell_make(TAG_INT, n);
            for (i = 0; i < n; i++) {
                stack[nb + 1 + i] = areg[i];
            }
            stack[nb + 1 + n] = cell_make(TAG_INT, env);
            stack[nb + 2 + n] = cell_make(TAG_INT, cont);
            stack[nb + 3 + n] = cell_make(TAG_INT, chp);
            stack[nb + 4 + n] = cell_make(TAG_INT, in->label);
            stack[nb + 5 + n] = cell_make(TAG_INT, tptr);
            stack[nb + 6 + n] = cell_make(TAG_INT, htop);
            chp = nb;
            hmark = htop;
            pc++;
            fprintf(stderr, "  create ");
            print_choicepoint(nb);
            break;
        }
        case OP_RETRY_ME_ELSE:
        {
            int n = stack[chp].val;
            int saved_tr = stack[chp + 5 + n].val;
            int saved_h = stack[chp + 6 + n].val;
            int i;

            for (i = 0; i < n; i++) {
                areg[i] = stack[chp + 1 + i];
            }
            env = stack[chp + 1 + n].val;
            cont = stack[chp + 2 + n].val;
            stack[chp + 4 + n] = cell_make(TAG_INT, in->label);
            unwind_trail(saved_tr);
            htop = saved_h;
            hmark = htop;
            pc++;
            fprintf(stderr, "  retry ");
            print_choicepoint(chp);
            break;
        }
        case OP_TRUST_ME:
        {
            int n = stack[chp].val;
            int previous = stack[chp + 3 + n].val;
            int saved_tr = stack[chp + 5 + n].val;
            int saved_h = stack[chp + 6 + n].val;
            int old = chp;
            int i;

            for (i = 0; i < n; i++) {
                areg[i] = stack[old + 1 + i];
            }
            env = stack[old + 1 + n].val;
            cont = stack[old + 2 + n].val;
            unwind_trail(saved_tr);
            htop = saved_h;
            chp = previous;
            hmark = 0;
            if (chp >= 0) {
                hmark = stack[chp + 6 + stack[chp].val].val;
            }
            pc++;
            fprintf(stderr, "  pop choicepoint %d, B=%d (trust_me)\n", old, chp);
            break;
        }
        case OP_NECK_CUT:
            if (chp > cut_barrier) {
                int dropped = 0;
                int i;
                int w = 0;
                int old = chp;

                chp = cut_barrier;
                hmark = htop;
                if (cut_barrier >= 0) {
                    hmark = stack[cut_barrier + 6 + stack[cut_barrier].val].val;
                }
                for (i = 0; i < tptr; i++) {
                    if (conditional(trail[i])) {
                        trail[w] = trail[i];
                        w++;
                    } else {
                        dropped++;
                    }
                }
                tptr = w;
                fprintf(stderr, "  neck_cut: discarded choicepoint %d, B=%d, dropped %d trail entr%s\n",
                        old, chp, dropped, dropped == 1 ? "y" : "ies");
            } else {
                fputs("  neck_cut: no choicepoint newer than B0, nothing to do\n", stderr);
            }
            pc++;
            break;
        }
        if (!ok) {
            fprintf(stderr, "  fail at %d: %s\n", pc, in->text);
            if (chp < 0) {
                fprintf(stderr, "  no choicepoint: the query fails\n");
                pc = -1;
            } else {
                pc = stack[chp + 4 + stack[chp].val].val;
                fprintf(stderr, "  backtrack to L%d\n", pc);
            }
        }
    }
    fprintf(stderr, "query %d: %d solution(s)\n", qi + 1, query_nsolutions[qi]);
    dump_state();
}

static void stage_execute(void)
{
    int q;

    fputs("== stage_execute ==\n", stderr);
    for (q = 0; q < nqueries; q++) {
        execute_query(q);
    }
}

/*****************************************************************************
 * stage_run: the solutions of every query.
 *****************************************************************************/

static void stage_run(void)
{
    int q;
    int s;
    int v;

    fputs("== stage_run ==\n", stderr);
    for (q = 0; q < nqueries; q++) {
        fprintf(stderr, "query %d: %d solution(s)\n", q + 1, query_nsolutions[q]);
        for (s = 0; s < query_nsolutions[q]; s++) {
            fprintf(stderr, "solution %d:", s + 1);
            if (queries[q].nvars == 0) {
                fputs(" (no variables)", stderr);
            }
            for (v = 0; v < queries[q].nvars; v++) {
                fprintf(stderr, "%s X%d = %s", v > 0 ? "," : "", v + 1,
                        solution_text[q][s][v]);
            }
            fputc('\n', stderr);
        }
    }
}

/*****************************************************************************
 * The example clause sets.  Each is a query (or a few) over a small program.
 *****************************************************************************/

static void prog_hello(void)
{
    clause_begin("message", 1);
    head_arg(t_atom("Hello, world!"));
    clause_end();

    clause_begin("ready", 0);
    clause_end();

    query_begin();
    goal1("message", t_var("X"));
    goal1("write", t_var("X"));
    goal0("nl");
    query_end();
}

static void prog_arithmetic(void)
{
    Term *x;
    Term *a;
    Term *b;
    Term *expr;

    query_begin();
    x = t_var("X");
    a = t_int(3);
    b = t_int(4);
    expr = t_str2("*", a, b);
    a = t_int(2);
    expr = t_str2("+", a, expr);
    goal2("is", x, expr);
    goal1("write", x);
    goal0("nl");
    query_end();

    query_begin();
    x = t_var("X");
    a = t_int(3);
    b = t_int(10);
    expr = t_str2("-", b, a);
    b = t_int(2);
    expr = t_str2("-", expr, b);
    goal2("is", x, expr);
    goal1("write", x);
    goal0("nl");
    query_end();

    query_begin();
    x = t_var("X");
    a = t_int(2);
    b = t_int(3);
    expr = t_str2("*", a, b);
    a = t_int(4);
    b = t_int(5);
    b = t_str2("*", a, b);
    expr = t_str2("+", expr, b);
    goal2("is", x, expr);
    goal1("write", x);
    goal0("nl");
    query_end();

    query_begin();
    x = t_var("X");
    a = t_atom("apple");
    b = t_int(1);
    expr = t_str2("+", a, b);
    goal2("is", x, expr);
    goal1("write", x);
    goal0("nl");
    query_end();

    query_begin();
    x = t_var("X");
    a = t_int(1);
    b = t_atom("apple");
    expr = t_str2("+", a, b);
    goal2("is", x, expr);
    goal1("write", x);
    goal0("nl");
    query_end();

    query_begin();
    x = t_var("X");
    b = t_atom("broken");
    goal2("is", x, b);
    goal1("write", x);
    goal0("nl");
    query_end();

    query_begin();
    x = t_var("X");
    a = t_int(1);
    b = t_str1("f", a);
    goal2("is", x, b);
    goal1("write", x);
    goal0("nl");
    query_end();

    query_begin();
    x = t_var("X");
    a = t_int(1);
    b = t_int(2);
    b = t_str2("foo", a, b);
    goal2("is", x, b);
    goal1("write", x);
    goal0("nl");
    query_end();
}

static void prog_branch(void)
{
    Term *x;
    Term *a;
    Term *b;

    clause_begin("size", 1);
    head_arg(t_int(5));
    clause_end();

    clause_begin("size", 1);
    head_arg(t_int(9));
    clause_end();

    clause_begin("small", 1);
    x = t_var("X");
    head_arg(x);
    goal1("size", x);
    a = t_int(6);
    goal2("<", x, a);
    clause_end();

    query_begin();
    x = t_var("X");
    goal1("small", x);
    goal1("write", x);
    goal0("nl");
    query_end();

    a = t_int(0);
    b = t_atom("apple");
    query_begin();
    goal2("<", a, b);
    query_end();
}

static void prog_call(void)
{
    Term *n;
    Term *f;
    Term *n1;
    Term *f1;
    Term *a;
    Term *b;

    clause_begin("fact", 2);
    head_arg(t_int(0));
    head_arg(t_int(1));
    clause_end();

    clause_begin("fact", 2);
    n = t_var("N");
    f = t_var("F");
    n1 = t_var("N1");
    f1 = t_var("F1");
    head_arg(n);
    head_arg(f);
    a = t_int(0);
    goal2("<", a, n);
    a = t_int(1);
    b = t_str2("-", n, a);
    goal2("is", n1, b);
    goal2("fact", n1, f1);
    a = t_str2("*", n, f1);
    goal2("is", f, a);
    clause_end();

    query_begin();
    a = t_int(5);
    f = t_var("F");
    goal2("fact", a, f);
    goal1("write", f);
    goal0("nl");
    query_end();

    query_begin();
    a = t_int(0);
    f = t_var("F");
    goal2("fact", a, f);
    goal1("write", f);
    goal0("nl");
    query_end();
}

static void prog_loop(void)
{
    Term *n;
    Term *s;
    Term *n1;
    Term *s1;
    Term *a;
    Term *b;

    clause_begin("sum", 2);
    head_arg(t_int(0));
    head_arg(t_int(0));
    clause_end();

    clause_begin("sum", 2);
    n = t_var("N");
    s = t_var("S");
    n1 = t_var("N1");
    s1 = t_var("S1");
    head_arg(n);
    head_arg(s);
    a = t_int(0);
    goal2("<", a, n);
    a = t_int(1);
    b = t_str2("-", n, a);
    goal2("is", n1, b);
    goal2("sum", n1, s1);
    a = t_str2("+", s1, n);
    goal2("is", s, a);
    clause_end();

    query_begin();
    a = t_int(10);
    s = t_var("S");
    goal2("sum", a, s);
    goal1("write", s);
    goal0("nl");
    query_end();
}

static void prog_backtrack(void)
{
    Term *x;
    Term *k;
    Term *f;
    Term *r;
    Term *one;
    Term *two;

    clause_begin("colour", 1);
    head_arg(t_atom("red"));
    clause_end();

    clause_begin("colour", 1);
    head_arg(t_atom("green"));
    clause_end();

    clause_begin("colour", 1);
    head_arg(t_atom("blue"));
    clause_end();

    clause_begin("same", 2);
    x = t_var("X");
    head_arg(x);
    head_arg(x);
    clause_end();

    clause_begin("match", 1);
    head_arg(t_atom("ok"));
    one = t_atom("a");
    one = t_str1("f", one);
    two = t_atom("a");
    two = t_str1("f", two);
    goal2("same", one, two);
    clause_end();

    clause_begin("match", 1);
    head_arg(t_atom("ok"));
    one = t_atom("a");
    one = t_str1("f", one);
    two = t_atom("b");
    two = t_str1("f", two);
    goal2("same", one, two);
    clause_end();

    clause_begin("match", 1);
    head_arg(t_atom("no"));
    clause_end();

    clause_begin("shape", 2);
    head_arg(t_atom("one"));
    one = t_atom("a");
    one = t_str1("f", one);
    head_arg(one);
    clause_end();

    clause_begin("shape", 2);
    head_arg(t_atom("two"));
    one = t_atom("b");
    one = t_str1("f", one);
    head_arg(one);
    clause_end();

    clause_begin("shape", 2);
    head_arg(t_atom("three"));
    one = t_atom("c");
    one = t_str1("g", one);
    head_arg(one);
    clause_end();

    clause_begin("kind", 1);
    k = t_var("K");
    head_arg(k);
    two = t_atom("plain");
    goal2("shape", k, two);
    clause_end();

    clause_begin("kind", 1);
    head_arg(t_atom("none"));
    clause_end();

    clause_begin("wrapped", 1);
    x = t_var("X");
    one = t_str2("f", x, x);
    head_arg(one);
    clause_end();

    clause_begin("paint", 1);
    one = t_atom("red");
    one = t_str1("f", one);
    head_arg(one);
    clause_end();

    clause_begin("broken", 1);
    x = t_var("X");
    head_arg(x);
    goal1("missing", x);
    clause_end();

    query_begin();
    one = t_atom("a");
    one = t_str1("f", one);
    two = t_atom("a");
    two = t_str1("f", two);
    goal2("same", one, two);
    goal1("write", t_atom("same"));
    goal0("nl");
    query_end();

    query_begin();
    one = t_atom("a");
    one = t_str1("f", one);
    two = t_atom("b");
    two = t_str1("f", two);
    goal2("same", one, two);
    goal1("write", t_atom("different"));
    goal0("nl");
    query_end();

    query_begin();
    r = t_var("R");
    goal1("match", r);
    goal1("write", r);
    goal0("nl");
    query_end();

    query_begin();
    x = t_var("X");
    goal1("colour", x);
    goal1("write", x);
    goal0("nl");
    query_end();

    query_begin();
    k = t_var("K");
    f = t_var("F");
    goal2("shape", k, f);
    goal1("write", k);
    goal0("nl");
    query_end();

    query_begin();
    k = t_var("K");
    goal1("kind", k);
    goal1("write", k);
    goal0("nl");
    query_end();

    query_begin();
    one = t_atom("a");
    two = t_str2("f", one, one);
    goal1("wrapped", two);
    goal1("write", t_atom("wrapped"));
    goal0("nl");
    query_end();

    query_begin();
    one = t_atom("a");
    two = t_atom("b");
    two = t_str2("f", one, two);
    goal1("wrapped", two);
    goal0("nl");
    query_end();

    query_begin();
    x = t_var("X");
    two = t_str1("f", x);
    goal1("paint", two);
    goal1("write", x);
    goal0("nl");
    query_end();

    query_begin();
    x = t_var("X");
    two = t_str2("f", x, x);
    goal1("wrapped", two);
    goal1("write", x);
    goal0("nl");
    query_end();

    query_begin();
    one = t_atom("red");
    two = t_int(1);
    goal2("same", one, two);
    query_end();

    query_begin();
    one = t_atom("test");
    goal1("broken", one);
    goal1("write", t_atom("no"));
    goal0("nl");
    query_end();

    query_begin();
    x = t_var("A");
    k = t_var("B");
    goal2("same", x, k);
    goal1("write", x);
    goal0("nl");
    query_end();

    query_begin();
    one = t_atom("a");
    one = t_str1("f", one);
    two = t_atom("red");
    goal2("same", one, two);
    query_end();

    query_begin();
    one = t_atom("a");
    one = t_str1("f", one);
    two = t_atom("a");
    two = t_str1("g", two);
    goal2("same", one, two);
    query_end();

    query_begin();
    one = t_atom("a");
    goal1("wrapped", one);
    query_end();

    query_begin();
    one = t_atom("purple");
    goal1("colour", one);
    query_end();

    query_begin();
    one = t_atom("a");
    one = t_str1("g", one);
    one = t_str1("g", one);
    goal1("wrapped", one);
    query_end();

    query_begin();
    one = t_int(1);
    goal1("colour", one);
    query_end();

    query_begin();
    one = t_atom("blue");
    two = t_str1("f", one);
    goal1("paint", two);
    query_end();

    query_begin();
    one = t_atom("a");
    two = t_atom("b");
    two = t_str2("f", one, two);
    goal1("write", two);
    goal0("nl");
    query_end();
}

static void prog_cut(void)
{
    Term *x;
    Term *colour;
    Term *p;
    Term *a;
    Term *b;

    clause_begin("colour", 1);
    head_arg(t_atom("red"));
    clause_end();

    clause_begin("colour", 1);
    head_arg(t_atom("green"));
    clause_end();

    clause_begin("colour", 1);
    head_arg(t_atom("blue"));
    clause_end();

    clause_begin("first", 1);
    x = t_var("X");
    head_arg(x);
    goal1("colour", x);
    goal0("!");
    clause_end();

    clause_begin("pick", 1);
    head_arg(t_atom("a"));
    goal0("!");
    clause_end();

    clause_begin("pick", 1);
    head_arg(t_atom("b"));
    clause_end();

    query_begin();
    x = t_var("X");
    goal1("first", x);
    goal1("write", x);
    goal0("nl");
    query_end();

    query_begin();
    colour = t_var("C");
    x = t_var("X");
    a = t_atom("-");
    goal1("colour", colour);
    goal1("first", x);
    goal1("write", colour);
    goal1("write", a);
    goal1("write", x);
    goal0("nl");
    query_end();

    query_begin();
    p = t_var("P");
    goal1("pick", p);
    goal1("write", p);
    goal0("nl");
    query_end();

    query_begin();
    x = t_var("X");
    goal1("colour", x);
    goal1("write", x);
    goal0("nl");
    query_end();

    query_begin();
    goal0("!");
    goal1("write", t_atom("once"));
    goal0("nl");
    query_end();

    (void)b;
}

/* A fact of the map: edge(from, to, cost, tag).  Eight of them, so a call to
 * edge/4 walks the whole try_me_else, retry_me_else and trust_me chain. */
static void edge_fact(const char *from, const char *to, int cost, const char *tag)
{
    Term *w;

    clause_begin("edge", 4);
    head_arg(t_atom(from));
    head_arg(t_atom(to));
    w = t_int(cost);
    head_arg(w);
    head_arg(t_atom(tag));
    clause_end();
}

/* Search: a trip from a to f over the map.  Every level picks one edge, records
 * it in the route, and adds its cost on the way back.  The first clause commits
 * to the arrival with a cut; the second tries every edge out of the node. */
static void prog_search(void)
{
    Term *x;
    Term *y;
    Term *z;
    Term *w;
    Term *d;
    Term *rest;
    Term *cost;
    Term *c1;
    Term *hop;
    Term *route;
    Term *expr;

    edge_fact("a", "b", 2, "red");
    edge_fact("a", "c", 3, "blue");
    edge_fact("b", "c", 1, "red");
    edge_fact("b", "d", 4, "green");
    edge_fact("c", "d", 2, "blue");
    edge_fact("d", "e", 3, "green");
    edge_fact("d", "f", 5, "red");
    edge_fact("e", "f", 1, "blue");

    clause_begin("trip", 4);
    x = t_var("X");
    route = t_atom("done");
    cost = t_int(0);
    head_arg(x);
    head_arg(x);
    head_arg(route);
    head_arg(cost);
    goal0("!");
    clause_end();

    clause_begin("trip", 4);
    x = t_var("X");
    z = t_var("Z");
    y = t_var("Y");
    d = t_var("D");
    rest = t_var("Rest");
    cost = t_var("Cost");
    hop = t_str2("f", y, d);
    route = t_str2("via", hop, rest);
    head_arg(x);
    head_arg(z);
    head_arg(route);
    head_arg(cost);
    w = t_var("W");
    goal4("edge", x, y, w, d);
    c1 = t_var("C1");
    goal4("trip", y, z, rest, c1);
    expr = t_str2("+", w, c1);
    goal2("is", cost, expr);
    clause_end();

    /* One edge then a cut: the cut keeps the caller's choice point and discards
     * the edge's own, so the caller sees a single continuation out of X. */
    clause_begin("twostep", 2);
    x = t_var("X");
    z = t_var("Z");
    head_arg(x);
    head_arg(z);
    w = t_var("W");
    d = t_var("D");
    goal4("edge", x, z, w, d);
    goal0("!");
    clause_end();

    query_begin();
    route = t_var("R");
    cost = t_var("C");
    goal4("trip", t_atom("a"), t_atom("f"), route, cost);
    goal1("write", route);
    goal1("write", t_atom("="));
    goal1("write", cost);
    goal0("nl");
    query_end();

    query_begin();
    route = t_var("R");
    cost = t_var("C");
    goal4("trip", t_atom("a"), t_atom("f"), route, cost);
    expr = t_int(10);
    goal2("<", cost, expr);
    goal1("write", route);
    goal0("nl");
    query_end();

    query_begin();
    route = t_var("R");
    cost = t_var("C");
    goal4("trip", t_atom("a"), t_atom("f"), route, cost);
    expr = t_int(9);
    goal2("<", cost, expr);
    goal1("write", t_atom("none"));
    goal0("nl");
    query_end();

    query_begin();
    y = t_var("M");
    w = t_var("W");
    d = t_var("D");
    z = t_var("Z");
    goal4("edge", t_atom("a"), y, w, d);
    goal2("twostep", y, z);
    goal1("write", y);
    goal1("write", t_atom("-"));
    goal1("write", z);
    goal0("nl");
    query_end();
}

static int build_program(const char *name)
{
    if (strcmp(name, "hello") == 0) {
        prog_hello();
    } else if (strcmp(name, "arithmetic") == 0) {
        prog_arithmetic();
    } else if (strcmp(name, "branch") == 0) {
        prog_branch();
    } else if (strcmp(name, "call") == 0) {
        prog_call();
    } else if (strcmp(name, "loop") == 0) {
        prog_loop();
    } else if (strcmp(name, "backtrack") == 0) {
        prog_backtrack();
    } else if (strcmp(name, "cut") == 0) {
        prog_cut();
    } else if (strcmp(name, "search") == 0) {
        prog_search();
    } else {
        return 2;
    }
    return 0;
}

int main(int argc, char **argv)
{
    int status;

    init_names();
    if (argc < 2) {
        fputs("usage: ./a.out <example> [code.bin]\n", stderr);
        return 2;
    }
    status = build_program(argv[1]);
    if (status != 0) {
        fprintf(stderr, "unknown example: %s\n", argv[1]);
        return status;
    }
    stage_clauses();
    stage_compile();
    stage_execute();
    stage_run();
    return 0;
}
