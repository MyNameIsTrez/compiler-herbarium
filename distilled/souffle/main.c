/*
 * souffle: a cut-down version of Souffle, the Datalog compiler that lowers a program to a
 * Relational Algebra Machine (RAM) and runs it semi-naively.
 *
 * The other rule engine in this repo, polonius, writes facts into relations and runs a generic
 * join loop. Souffle instead compiles every rule into a nested loop nest over its body atoms,
 * picks an index for every relation access that has a bound column, and rewrites the scans to
 * use it. This entry keeps that pipeline: a hand-built Datalog program, the RAM lowering with
 * one delta version per recursive body atom, the chain-cover index selection of the Index
 * analysis together with the MakeIndex rewrite, and an interpreter that runs the RAM program.
 *
 * Usage: ./a.out <example> [code.bin]
 *   Prints the output relation on stdout and the intermediate form after each stage on stderr.
 *   No machine code is generated, so the code.bin argument is ignored.
 *
 * Stages:
 *   stage_datalog  build the program and print it in Datalog syntax
 *   stage_ram      lower every fact and rule to a RAM query and print the statements
 *   stage_index    collect the searches, pick indexes by a chain cover and rewrite the scans
 *   stage_run      interpret the RAM program, semi-naively, to a fixpoint
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Every stage dump goes to stderr; only the output relation goes to stdout. */
#define emit(...) fprintf(stderr, __VA_ARGS__)

/* Numbers are stored as themselves; symbols carry a tag above any number we use. */
#define SYM_TAG (1LL << 40)
typedef long long Val;

#define MAX_SYM 64
#define MAX_SYM_TEXT 32
#define MAX_REL 32
#define MAX_ATTR 4
#define MAX_VARS 8
#define MAX_FACTS 32
#define MAX_RULES 16
#define MAX_BODY 4
#define MAX_CONDS 8
#define MAX_ROWS 1024
#define MAX_EXPR 2048
#define MAX_RAM 2048
#define MAX_RCOND 2048
#define MAX_SEARCH 12
#define MAX_INDEX 12
#define MAX_NAME 32
#define MAX_SEQ 64

static char sym_text[MAX_SYM][MAX_SYM_TEXT];
static int nsym;

static Val sym_intern(const char *text) {
    for (int i = 0; i < nsym; i++) {
        if (strcmp(sym_text[i], text) == 0) {
            return SYM_TAG | (Val)i;
        }
    }
    strcpy(sym_text[nsym], text);
    nsym++;
    return SYM_TAG | (Val)(nsym - 1);
}

static const char *sym_of(Val v) {
    return sym_text[(int)(v & 0xFFFF)];
}

static int is_sym(Val v) {
    return (v & SYM_TAG) != 0;
}

/* ------------------------------------------------------------------ */
/* The Datalog program: relations, facts, rules and their expressions. */

typedef enum { E_VAR, E_NUM, E_SYM, E_ADD, E_SUB, E_MUL } EKind;

typedef struct {
    EKind kind;
    char name[MAX_NAME];
    Val val;
    int a;
    int b;
} Expr;

static Expr exprs[MAX_EXPR];
static int nexpr;

static int expr_alloc(EKind kind) {
    int e = nexpr;
    exprs[e].kind = kind;
    exprs[e].name[0] = '\0';
    exprs[e].val = 0;
    exprs[e].a = -1;
    exprs[e].b = -1;
    nexpr++;
    return e;
}

static int expr_var(const char *name) {
    int e = expr_alloc(E_VAR);
    strcpy(exprs[e].name, name);
    return e;
}

static int expr_num(Val val) {
    int e = expr_alloc(E_NUM);
    exprs[e].val = val;
    return e;
}

static int expr_sym(const char *text) {
    int e = expr_alloc(E_SYM);
    exprs[e].val = sym_intern(text);
    return e;
}

static int expr_bin(EKind kind, int a, int b) {
    int e = expr_alloc(kind);
    exprs[e].a = a;
    exprs[e].b = b;
    return e;
}

typedef struct {
    char name[MAX_NAME];
    int arity;
} Rel;

static Rel rels[MAX_REL];
static int nrels;

typedef struct {
    int rel;
    Val val[MAX_ATTR];
} Fact;

static Fact facts[MAX_FACTS];
static int nfacts;

typedef enum { OP_EQ, OP_NE, OP_LT, OP_LE, OP_GE } Op;

typedef struct {
    int rel;
    int neg;
    int arg[MAX_ATTR];
} Atom;

typedef struct {
    int lhs;
    Op op;
    int rhs;
} Cons;

typedef struct {
    int head_rel;
    int head[MAX_ATTR];
    int nbody;
    Atom body[MAX_BODY];
    int ncons;
    Cons cons[MAX_CONDS];
} Rule;

static Rule rules[MAX_RULES];
static int nrules;
static int output_rel = -1;

static int rel_add(const char *name, int arity) {
    Rel *r = &rels[nrels];
    strcpy(r->name, name);
    r->arity = arity;
    nrels++;
    return nrels - 1;
}

static void fact_add(int rel, const Val *vals) {
    Fact *f = &facts[nfacts];
    f->rel = rel;
    for (int i = 0; i < rels[rel].arity; i++) {
        f->val[i] = vals[i];
    }
    nfacts++;
}

static int rule_add(int head_rel) {
    Rule *r = &rules[nrules];
    r->head_rel = head_rel;
    r->nbody = 0;
    r->ncons = 0;
    nrules++;
    return nrules - 1;
}

static void rule_head(int ri, int pos, int expr) {
    rules[ri].head[pos] = expr;
}

static Atom *rule_body(int ri, int rel, int neg) {
    Rule *r = &rules[ri];
    Atom *a = &r->body[r->nbody];
    a->rel = rel;
    a->neg = neg;
    r->nbody++;
    return a;
}

static void atom_arg(Atom *a, int pos, int expr) {
    a->arg[pos] = expr;
}

static void rule_cons(int ri, int lhs, Op op, int rhs) {
    Rule *r = &rules[ri];
    Cons *c = &r->cons[r->ncons];
    c->lhs = lhs;
    c->op = op;
    c->rhs = rhs;
    r->ncons++;
}

/* ------------------------------------------------------------------ */
/* The examples. Every branch below is one small Datalog program.      */

static void example_hello(void) {
    int message = rel_add("message", 1);
    Val row[1];
    row[0] = sym_intern("Hello, world!");
    fact_add(message, row);
    output_rel = message;
}

static void example_arithmetic(void) {
    int unit = rel_add("unit", 1);
    int result = rel_add("result", 1);
    Val zero[1];
    zero[0] = 0;
    fact_add(unit, zero);

    int r = rule_add(result);
    int e1 = expr_num(2);
    int e2 = expr_num(3);
    int e3 = expr_bin(E_ADD, e1, e2);
    int e4 = expr_num(4);
    int e5 = expr_bin(E_MUL, e3, e4);
    int e6 = expr_num(6);
    int e7 = expr_bin(E_SUB, e5, e6);
    rule_head(r, 0, e7);

    Atom *a = rule_body(r, unit, 0);
    int vk = expr_var("k");
    atom_arg(a, 0, vk);
    int lhs = expr_var("k");
    int rhs = expr_num(0);
    rule_cons(r, lhs, OP_EQ, rhs);
    output_rel = result;
}

static void example_branch(void) {
    int rel_a = rel_add("a", 1);
    int rel_b = rel_add("b", 1);
    int result = rel_add("result", 1);
    Val va[1];
    va[0] = 3;
    fact_add(rel_a, va);
    Val vb[1];
    vb[0] = 5;
    fact_add(rel_b, vb);

    int r1 = rule_add(result);
    rule_head(r1, 0, expr_var("y"));
    Atom *a1 = rule_body(r1, rel_a, 0);
    atom_arg(a1, 0, expr_var("x"));
    Atom *b1 = rule_body(r1, rel_b, 0);
    atom_arg(b1, 0, expr_var("y"));
    int l1 = expr_var("x");
    int r1v = expr_var("y");
    rule_cons(r1, l1, OP_LT, r1v);

    int r2 = rule_add(result);
    rule_head(r2, 0, expr_var("x"));
    Atom *a2 = rule_body(r2, rel_a, 0);
    atom_arg(a2, 0, expr_var("x"));
    Atom *b2 = rule_body(r2, rel_b, 0);
    atom_arg(b2, 0, expr_var("y"));
    int l2 = expr_var("x");
    int r2v = expr_var("y");
    rule_cons(r2, l2, OP_GE, r2v);
    output_rel = result;
}

static void example_call(void) {
    int fact = rel_add("fact", 2);
    int result = rel_add("result", 1);
    Val seed[2];
    seed[0] = 0;
    seed[1] = 1;
    fact_add(fact, seed);

    int r = rule_add(fact);
    int m1 = expr_var("m");
    int one1 = expr_num(1);
    rule_head(r, 0, expr_bin(E_ADD, m1, one1));
    int m2 = expr_var("m");
    int one2 = expr_num(1);
    int next = expr_bin(E_ADD, m2, one2);
    int f1 = expr_var("f");
    rule_head(r, 1, expr_bin(E_MUL, f1, next));
    Atom *a = rule_body(r, fact, 0);
    atom_arg(a, 0, expr_var("m"));
    atom_arg(a, 1, expr_var("f"));
    int m3 = expr_var("m");
    int four = expr_num(4);
    rule_cons(r, m3, OP_LE, four);

    int r2 = rule_add(result);
    rule_head(r2, 0, expr_var("f"));
    Atom *a2 = rule_body(r2, fact, 0);
    atom_arg(a2, 0, expr_num(5));
    atom_arg(a2, 1, expr_var("f"));
    output_rel = result;
}

static void example_loop(void) {
    int counter = rel_add("counter", 2);
    int result = rel_add("result", 1);
    Val seed[2];
    seed[0] = 0;
    seed[1] = 0;
    fact_add(counter, seed);

    int r = rule_add(counter);
    int i1 = expr_var("i");
    int one1 = expr_num(1);
    rule_head(r, 0, expr_bin(E_ADD, i1, one1));
    int s1 = expr_var("s");
    int i2 = expr_var("i");
    int one2 = expr_num(1);
    int step = expr_bin(E_ADD, i2, one2);
    rule_head(r, 1, expr_bin(E_ADD, s1, step));
    Atom *a = rule_body(r, counter, 0);
    atom_arg(a, 0, expr_var("i"));
    atom_arg(a, 1, expr_var("s"));
    int i3 = expr_var("i");
    int ten1 = expr_num(10);
    rule_cons(r, i3, OP_LT, ten1);

    int r2 = rule_add(result);
    rule_head(r2, 0, expr_var("s"));
    Atom *a2 = rule_body(r2, counter, 0);
    atom_arg(a2, 0, expr_num(10));
    atom_arg(a2, 1, expr_var("s"));
    output_rel = result;
}

static void example_index(void) {
    int edge = rel_add("edge", 2);
    int path = rel_add("path", 2);
    int step = rel_add("step", 2);
    int pair = rel_add("pair", 2);
    int direct = rel_add("direct", 2);
    int back = rel_add("back", 2);
    int hop = rel_add("hop", 1);

    Val e01[2];
    e01[0] = 0;
    e01[1] = 1;
    fact_add(edge, e01);
    Val e12[2];
    e12[0] = 1;
    e12[1] = 2;
    fact_add(edge, e12);
    Val e02[2];
    e02[0] = 0;
    e02[1] = 2;
    fact_add(edge, e02);
    Val e23[2];
    e23[0] = 2;
    e23[1] = 3;
    fact_add(edge, e23);
    Val p12[2];
    p12[0] = 1;
    p12[1] = 2;
    fact_add(pair, p12);

    int r1 = rule_add(path);
    rule_head(r1, 0, expr_var("x"));
    rule_head(r1, 1, expr_var("y"));
    Atom *a1 = rule_body(r1, edge, 0);
    atom_arg(a1, 0, expr_var("x"));
    atom_arg(a1, 1, expr_var("y"));

    int r2 = rule_add(path);
    rule_head(r2, 0, expr_var("x"));
    rule_head(r2, 1, expr_var("z"));
    Atom *a2 = rule_body(r2, path, 0);
    atom_arg(a2, 0, expr_var("x"));
    atom_arg(a2, 1, expr_var("y"));
    Atom *b2 = rule_body(r2, path, 0);
    atom_arg(b2, 0, expr_var("y"));
    atom_arg(b2, 1, expr_var("z"));

    int r3 = rule_add(path);
    rule_head(r3, 0, expr_var("x"));
    rule_head(r3, 1, expr_var("y"));
    Atom *a3 = rule_body(r3, step, 0);
    atom_arg(a3, 0, expr_var("x"));
    atom_arg(a3, 1, expr_var("y"));

    int r4 = rule_add(step);
    rule_head(r4, 0, expr_var("x"));
    rule_head(r4, 1, expr_var("y"));
    Atom *a4 = rule_body(r4, path, 0);
    atom_arg(a4, 0, expr_var("x"));
    atom_arg(a4, 1, expr_var("z"));
    Atom *b4 = rule_body(r4, edge, 0);
    atom_arg(b4, 0, expr_var("z"));
    atom_arg(b4, 1, expr_var("y"));
    int l4 = expr_var("z");
    int r4v = expr_var("y");
    rule_cons(r4, l4, OP_NE, r4v);

    int r5 = rule_add(direct);
    rule_head(r5, 0, expr_var("x"));
    rule_head(r5, 1, expr_var("y"));
    Atom *a5 = rule_body(r5, pair, 0);
    atom_arg(a5, 0, expr_var("x"));
    atom_arg(a5, 1, expr_var("y"));
    Atom *b5 = rule_body(r5, edge, 0);
    atom_arg(b5, 0, expr_var("x"));
    atom_arg(b5, 1, expr_var("y"));

    int r6 = rule_add(back);
    rule_head(r6, 0, expr_var("x"));
    rule_head(r6, 1, expr_var("z"));
    Atom *a6 = rule_body(r6, path, 0);
    atom_arg(a6, 0, expr_var("x"));
    atom_arg(a6, 1, expr_var("y"));
    Atom *b6 = rule_body(r6, edge, 0);
    atom_arg(b6, 0, expr_var("z"));
    atom_arg(b6, 1, expr_var("w"));
    int l6 = expr_var("x");
    int r6v = expr_var("w");
    rule_cons(r6, l6, OP_EQ, r6v);

    int r7 = rule_add(hop);
    rule_head(r7, 0, expr_var("y"));
    Atom *a7 = rule_body(r7, pair, 0);
    atom_arg(a7, 0, expr_var("x"));
    atom_arg(a7, 1, expr_var("y"));
    Atom *b7 = rule_body(r7, edge, 0);
    atom_arg(b7, 0, expr_var("x"));
    atom_arg(b7, 1, expr_var("z"));
    Atom *c7 = rule_body(r7, edge, 0);
    atom_arg(c7, 0, expr_var("z"));
    atom_arg(c7, 1, expr_var("y"));

    int self = rel_add("self", 1);
    int r8 = rule_add(self);
    rule_head(r8, 0, expr_var("x"));
    Atom *a8 = rule_body(r8, pair, 0);
    atom_arg(a8, 0, expr_var("x"));
    atom_arg(a8, 1, expr_var("y"));
    int l8 = expr_var("x");
    int r8v = expr_var("y");
    rule_cons(r8, l8, OP_EQ, r8v);

    int pick = rel_add("pick", 1);
    int r9 = rule_add(pick);
    rule_head(r9, 0, expr_var("x"));
    Atom *a9 = rule_body(r9, edge, 0);
    atom_arg(a9, 0, expr_var("x"));
    atom_arg(a9, 1, expr_var("y"));
    int l9 = expr_var("x");
    int r9a = expr_num(1);
    rule_cons(r9, l9, OP_EQ, r9a);
    int l9b = expr_var("x");
    int r9b = expr_num(2);
    rule_cons(r9, l9b, OP_EQ, r9b);
    int l9c = expr_var("y");
    int r9c = expr_num(0);
    rule_cons(r9, l9c, OP_EQ, r9c);
    /* The tuple on the right of an equality, and an equality no index can
     * use because both sides are constants. */
    int l9d = expr_var("x");
    int r9d = expr_num(1);
    int l9e = expr_bin(E_ADD, l9d, r9d);
    int r9e = expr_var("y");
    rule_cons(r9, l9e, OP_EQ, r9e);
    int l9f = expr_num(1);
    int r9f = expr_num(2);
    rule_cons(r9, l9f, OP_EQ, r9f);
    output_rel = path;
}

static void example_negation(void) {
    int node = rel_add("node", 1);
    int edge = rel_add("edge", 2);
    int reach = rel_add("reach", 1);
    int unreachable = rel_add("unreachable", 1);

    const char *names[] = {"e", "d", "f", "a", "b", "c"};
    for (int i = 0; i < 6; i++) {
        Val row[1];
        row[0] = sym_intern(names[i]);
        fact_add(node, row);
    }
    Val ab[2];
    ab[0] = sym_intern("a");
    ab[1] = sym_intern("b");
    fact_add(edge, ab);
    Val bc[2];
    bc[0] = sym_intern("b");
    bc[1] = sym_intern("c");
    fact_add(edge, bc);
    Val de[2];
    de[0] = sym_intern("d");
    de[1] = sym_intern("e");
    fact_add(edge, de);

    int r0 = rule_add(reach);
    int start = expr_sym("a");
    rule_head(r0, 0, start);

    int r1 = rule_add(reach);
    rule_head(r1, 0, expr_var("y"));
    Atom *a1 = rule_body(r1, reach, 0);
    atom_arg(a1, 0, expr_var("x"));
    Atom *b1 = rule_body(r1, edge, 0);
    atom_arg(b1, 0, expr_var("x"));
    atom_arg(b1, 1, expr_var("y"));

    int r2 = rule_add(unreachable);
    rule_head(r2, 0, expr_var("x"));
    Atom *a2 = rule_body(r2, node, 0);
    atom_arg(a2, 0, expr_var("x"));
    Atom *b2 = rule_body(r2, reach, 1);
    atom_arg(b2, 0, expr_var("x"));
    output_rel = unreachable;
}

/* A chain of 31 edges. The closure advances by one edge per semi-naive round,
 * so the delta feeds 30 productive rounds, and the last rule joins the closure
 * with itself, once with the second column bound and once with the first,
 * which needs two indexes on the same relation. 31 edges and one node fact
 * fill the fixed fact table exactly, and the closure is 496 rows, under
 * MAX_ROWS. */
static void example_chain(void) {
    int edge = rel_add("edge", 2);
    int last = rel_add("last", 1);
    int reach = rel_add("reach", 2);
    int meet = rel_add("meet", 2);

    for (int i = 0; i < 31; i++) {
        Val row[2];
        row[0] = i;
        row[1] = i + 1;
        fact_add(edge, row);
    }
    Val end[1];
    end[0] = 31;
    fact_add(last, end);

    int r1 = rule_add(reach);
    rule_head(r1, 0, expr_var("x"));
    rule_head(r1, 1, expr_var("y"));
    Atom *a1 = rule_body(r1, edge, 0);
    atom_arg(a1, 0, expr_var("x"));
    atom_arg(a1, 1, expr_var("y"));

    int r2 = rule_add(reach);
    rule_head(r2, 0, expr_var("x"));
    rule_head(r2, 1, expr_var("z"));
    Atom *a2 = rule_body(r2, reach, 0);
    atom_arg(a2, 0, expr_var("x"));
    atom_arg(a2, 1, expr_var("y"));
    Atom *b2 = rule_body(r2, edge, 0);
    atom_arg(b2, 0, expr_var("y"));
    atom_arg(b2, 1, expr_var("z"));

    int r3 = rule_add(reach);
    rule_head(r3, 0, expr_var("x"));
    rule_head(r3, 1, expr_var("z"));
    Atom *a3 = rule_body(r3, edge, 0);
    atom_arg(a3, 0, expr_var("x"));
    atom_arg(a3, 1, expr_var("y"));
    Atom *b3 = rule_body(r3, reach, 0);
    atom_arg(b3, 0, expr_var("y"));
    atom_arg(b3, 1, expr_var("z"));

    int r4 = rule_add(meet);
    rule_head(r4, 0, expr_var("z"));
    rule_head(r4, 1, expr_var("y"));
    Atom *a4 = rule_body(r4, last, 0);
    atom_arg(a4, 0, expr_var("l"));
    Atom *b4 = rule_body(r4, reach, 0);
    atom_arg(b4, 0, expr_var("z"));
    atom_arg(b4, 1, expr_var("l"));
    Atom *c4 = rule_body(r4, reach, 0);
    atom_arg(c4, 0, expr_var("z"));
    atom_arg(c4, 1, expr_var("y"));
    output_rel = reach;
}

/* ------------------------------------------------------------------ */
/* Expressions and conditions in RAM. A variable has become a         */
/* TupleElement by the time a rule reaches this form.                  */

typedef enum { R_NUM, R_SYM, R_TUPLE, R_ADD, R_SUB, R_MUL } RKind;

typedef struct {
    RKind kind;
    Val val;
    int level;
    int col;
    int a;
    int b;
} RExpr;

static RExpr rexprs[MAX_EXPR];
static int nrexpr;

static int re_alloc(RKind kind) {
    RExpr *e = &rexprs[nrexpr];
    e->kind = kind;
    e->val = 0;
    e->level = 0;
    e->col = 0;
    e->a = -1;
    e->b = -1;
    nrexpr++;
    return nrexpr - 1;
}

static int re_num(Val val) {
    int e = re_alloc(R_NUM);
    rexprs[e].val = val;
    return e;
}

static int re_sym(Val val) {
    int e = re_alloc(R_SYM);
    rexprs[e].val = val;
    return e;
}

static int re_tuple(int level, int col) {
    int e = re_alloc(R_TUPLE);
    rexprs[e].level = level;
    rexprs[e].col = col;
    return e;
}

static int re_bin(RKind kind, int a, int b) {
    int e = re_alloc(kind);
    rexprs[e].a = a;
    rexprs[e].b = b;
    return e;
}

typedef enum { C_CONS, C_NOT, C_EXISTS, C_AND } CKind;

typedef struct {
    CKind kind;
    Op op;
    int a;
    int b;
    int rel;
    int nargs;
    int args[MAX_ATTR];
} Cond;

static Cond conds[MAX_RCOND];
static int ncond;

static int cond_add(CKind kind) {
    Cond *c = &conds[ncond];
    c->kind = kind;
    c->op = OP_EQ;
    c->a = 0;
    c->b = 0;
    c->rel = -1;
    c->nargs = 0;
    ncond++;
    return ncond - 1;
}

static int cond_cons(Op op, int a, int b) {
    int c = cond_add(C_CONS);
    conds[c].op = op;
    conds[c].a = a;
    conds[c].b = b;
    return c;
}

static int cond_not(int operand) {
    int c = cond_add(C_NOT);
    conds[c].a = operand;
    return c;
}

static int cond_exists(int rel, const int *args, int nargs) {
    int c = cond_add(C_EXISTS);
    conds[c].rel = rel;
    conds[c].nargs = nargs;
    for (int i = 0; i < nargs; i++) {
        conds[c].args[i] = args[i];
    }
    return c;
}

static int cond_and(int a, int b) {
    int c = cond_add(C_AND);
    conds[c].a = a;
    conds[c].b = b;
    return c;
}

/* ------------------------------------------------------------------ */
/* RAM operations and statements.                                      */

typedef enum { O_SCAN, O_ISCAN, O_FILTER, O_INSERT } OKind;

typedef struct {
    OKind kind;
    int rel;
    int level;
    int child;
    int cond;
    int ncols;
    int col[MAX_ATTR];
    int bounds[MAX_ATTR];
    int nvals;
    int vals[MAX_ATTR];
} RamOp;

static RamOp ops[MAX_RAM];
static int nops;

typedef enum { S_QUERY, S_SEQ, S_LOOP, S_EXIT, S_CLEAR, S_SWAP } SKind;

typedef struct {
    SKind kind;
    int op;
    int cond;
    int rel_a;
    int rel_b;
    int nkids;
    int kids[MAX_SEQ];
    int nrel_list;
    int rel_list[MAX_REL];
    char name[MAX_NAME];
} Stmt;

static Stmt stmts[MAX_RAM];
static int nstmt;

static int op_add(OKind kind) {
    RamOp *o = &ops[nops];
    o->kind = kind;
    o->rel = -1;
    o->level = 0;
    o->child = -1;
    o->cond = -1;
    o->ncols = 0;
    o->nvals = 0;
    for (int i = 0; i < MAX_ATTR; i++) {
        o->col[i] = 0;
        o->bounds[i] = -1;
        o->vals[i] = 0;
    }
    nops++;
    return nops - 1;
}

static int op_insert(int rel, const int *vals, int nvals) {
    int o = op_add(O_INSERT);
    ops[o].rel = rel;
    ops[o].nvals = nvals;
    for (int i = 0; i < nvals; i++) {
        ops[o].vals[i] = vals[i];
    }
    return o;
}

static int op_filter(int cond, int child) {
    int o = op_add(O_FILTER);
    ops[o].cond = cond;
    ops[o].child = child;
    return o;
}

static int op_scan(int rel, int level, int child) {
    int o = op_add(O_SCAN);
    ops[o].rel = rel;
    ops[o].level = level;
    ops[o].child = child;
    return o;
}

static int stmt_add(SKind kind) {
    Stmt *s = &stmts[nstmt];
    s->kind = kind;
    s->op = -1;
    s->cond = -1;
    s->rel_a = -1;
    s->rel_b = -1;
    s->nkids = 0;
    s->nrel_list = 0;
    s->name[0] = '\0';
    nstmt++;
    return nstmt - 1;
}

static int stmt_query(int op) {
    int s = stmt_add(S_QUERY);
    stmts[s].op = op;
    return s;
}

static int stmt_seq(void) {
    return stmt_add(S_SEQ);
}

static void stmt_push(int seq, int kid) {
    stmts[seq].kids[stmts[seq].nkids] = kid;
    stmts[seq].nkids++;
}

static int stmt_loop(int body) {
    int s = stmt_add(S_LOOP);
    stmts[s].op = body;
    return s;
}

static int stmt_exit(void) {
    return stmt_add(S_EXIT);
}

static void stmt_rel_add(int s, int rel) {
    stmts[s].rel_list[stmts[s].nrel_list] = rel;
    stmts[s].nrel_list++;
}

static int stmt_clear(int rel) {
    int s = stmt_add(S_CLEAR);
    stmts[s].rel_a = rel;
    return s;
}

static int stmt_swap(int a, int b) {
    int s = stmt_add(S_SWAP);
    stmts[s].rel_a = a;
    stmts[s].rel_b = b;
    return s;
}

/* ------------------------------------------------------------------ */
/* Dependency graph, strongly connected components and their order.    */

static int dep[MAX_REL][MAX_REL];
static int comp_of[MAX_REL];
static int comp_size[MAX_REL];
static int comp_members[MAX_REL][MAX_REL];
static int ncomp;

static int comp_dep[MAX_REL][MAX_REL];
static int comp_seen[MAX_REL];
static int comp_order[MAX_REL];
static int norder;

static void comp_visit(int c) {
    if (comp_seen[c]) {
        return;
    }
    comp_seen[c] = 1;
    for (int d = 0; d < ncomp; d++) {
        if (comp_dep[c][d]) {
            comp_visit(d);
        }
    }
    comp_order[norder] = c;
    norder++;
}

static void build_dependencies(void) {
    for (int i = 0; i < nrels; i++) {
        for (int j = 0; j < nrels; j++) {
            dep[i][j] = 0;
        }
    }
    for (int r = 0; r < nrules; r++) {
        Rule *rule = &rules[r];
        for (int b = 0; b < rule->nbody; b++) {
            dep[rule->head_rel][rule->body[b].rel] = 1;
        }
    }
}

static void build_components(void) {
    static int reach[MAX_REL][MAX_REL];
    for (int i = 0; i < nrels; i++) {
        for (int j = 0; j < nrels; j++) {
            reach[i][j] = dep[i][j];
        }
    }
    for (int k = 0; k < nrels; k++) {
        for (int i = 0; i < nrels; i++) {
            for (int j = 0; j < nrels; j++) {
                if (reach[i][k] && reach[k][j]) {
                    reach[i][j] = 1;
                }
            }
        }
    }
    for (int i = 0; i < nrels; i++) {
        comp_of[i] = -1;
    }
    for (int i = 0; i < nrels; i++) {
        reach[i][i] = 1;
    }
    ncomp = 0;
    for (int i = 0; i < nrels; i++) {
        if (comp_of[i] >= 0) {
            continue;
        }
        int c = ncomp;
        ncomp++;
        comp_size[c] = 0;
        for (int j = 0; j < nrels; j++) {
            if (reach[i][j] && reach[j][i]) {
                comp_of[j] = c;
                comp_members[c][comp_size[c]] = j;
                comp_size[c]++;
            }
        }
    }
    for (int c = 0; c < ncomp; c++) {
        for (int d = 0; d < ncomp; d++) {
            comp_dep[c][d] = 0;
        }
        comp_seen[c] = 0;
    }
    for (int i = 0; i < nrels; i++) {
        for (int j = 0; j < nrels; j++) {
            if (dep[i][j] && comp_of[i] != comp_of[j]) {
                comp_dep[comp_of[i]][comp_of[j]] = 1;
            }
        }
    }
    norder = 0;
    for (int c = 0; c < ncomp; c++) {
        comp_visit(c);
    }
}

/* ------------------------------------------------------------------ */
/* Lowering one rule to a nested loop nest.                            */

typedef struct {
    char name[MAX_NAME];
    int level;
    int col;
} Bind;

static Bind binds[MAX_VARS];
static int nbinds;

static int bind_find(const char *name) {
    for (int i = 0; i < nbinds; i++) {
        if (strcmp(binds[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

static void bind_set(const char *name, int level, int col) {
    Bind *b = &binds[nbinds];
    strcpy(b->name, name);
    b->level = level;
    b->col = col;
    nbinds++;
}

/* Deepest tuple level an expression reads, or lvl when it reads none. */
static int re_max_level(int e, int lvl) {
    if (e < 0) {
        return lvl;
    }
    RExpr *p = &rexprs[e];
    if (p->kind == R_TUPLE) {
        if (p->level > lvl) {
            lvl = p->level;
        }
        return lvl;
    }
    lvl = re_max_level(p->a, lvl);
    lvl = re_max_level(p->b, lvl);
    return lvl;
}

/* 1 when the expression reads a tuple at level or deeper. */
static int re_reads_level(int e, int level) {
    return re_max_level(e, -1) >= level;
}

static int re_of(int e) {
    EKind kind = exprs[e].kind;
    if (kind == E_VAR) {
        int b = bind_find(exprs[e].name);
        return re_tuple(binds[b].level, binds[b].col);
    }
    if (kind == E_NUM) {
        return re_num(exprs[e].val);
    }
    if (kind == E_SYM) {
        return re_sym(exprs[e].val);
    }
    if (kind == E_ADD) {
        return re_bin(R_ADD, re_of(exprs[e].a), re_of(exprs[e].b));
    }
    if (kind == E_SUB) {
        return re_bin(R_SUB, re_of(exprs[e].a), re_of(exprs[e].b));
    }
    return re_bin(R_MUL, re_of(exprs[e].a), re_of(exprs[e].b));
}

static int cond_level(int c, int lvl) {
    Cond *p = &conds[c];
    if (p->kind == C_CONS) {
        lvl = re_max_level(p->a, lvl);
        lvl = re_max_level(p->b, lvl);
    } else if (p->kind == C_NOT) {
        lvl = cond_level(p->a, lvl);
    } else {
        for (int i = 0; i < p->nargs; i++) {
            lvl = re_max_level(p->args[i], lvl);
        }
    }
    return lvl;
}

static int delta_rel[MAX_REL];
static int new_rel[MAX_REL];

static int rule_scc_body[MAX_BODY];
static int nrule_scc;

static void find_scc_body(int ri) {
    nrule_scc = 0;
    Rule *r = &rules[ri];
    int c = comp_of[r->head_rel];
    for (int i = 0; i < r->nbody; i++) {
        Atom *a = &r->body[i];
        if (!a->neg && comp_of[a->rel] == c) {
            rule_scc_body[nrule_scc] = i;
            nrule_scc++;
        }
    }
}

static int lower_rule(int ri, int version, int target) {
    Rule *r = &rules[ri];
    int arity = rels[r->head_rel].arity;
    int level_of[MAX_BODY];
    int scan_rel[MAX_BODY];
    int atom_of_level[MAX_BODY];
    int nlevels = 0;

    find_scc_body(ri);
    nbinds = 0;
    for (int i = 0; i < r->nbody; i++) {
        Atom *a = &r->body[i];
        if (a->neg) {
            level_of[i] = -1;
        } else {
            level_of[i] = nlevels;
            atom_of_level[nlevels] = i;
            scan_rel[i] = a->rel;
            if (version >= 0 && rule_scc_body[version] == i) {
                scan_rel[i] = delta_rel[a->rel];
            }
            nlevels++;
        }
    }

    /* First pass: bind variables, and equate every repeated or constant argument. */
    static int bind_conds[MAX_CONDS];
    int nbind_conds = 0;
    for (int i = 0; i < r->nbody; i++) {
        Atom *a = &r->body[i];
        if (a->neg) {
            continue;
        }
        int level = level_of[i];
        int nargs = rels[a->rel].arity;
        for (int pos = 0; pos < nargs; pos++) {
            int ex = a->arg[pos];
            int tuple = re_tuple(level, pos);
            if (exprs[ex].kind == E_VAR) {
                int b = bind_find(exprs[ex].name);
                if (b < 0) {
                    bind_set(exprs[ex].name, level, pos);
                } else {
                    int other = re_tuple(binds[b].level, binds[b].col);
                    bind_conds[nbind_conds] = cond_cons(OP_EQ, tuple, other);
                    nbind_conds++;
                }
            } else {
                int value = re_of(ex);
                bind_conds[nbind_conds] = cond_cons(OP_EQ, tuple, value);
                nbind_conds++;
            }
        }
    }

    /* Second pass: the rule's own constraints, negations and, for a delta
     * version, the checks that keep derivations out of the later versions. */
    static int terms[MAX_CONDS];
    int nterms = 0;
    for (int i = 0; i < r->ncons; i++) {
        Cons *c = &r->cons[i];
        int lhs = re_of(c->lhs);
        int rhs = re_of(c->rhs);
        terms[nterms] = cond_cons(c->op, lhs, rhs);
        nterms++;
    }
    for (int i = 0; i < r->nbody; i++) {
        Atom *a = &r->body[i];
        if (!a->neg) {
            continue;
        }
        int args[MAX_ATTR];
        int nargs = rels[a->rel].arity;
        for (int pos = 0; pos < nargs; pos++) {
            args[pos] = re_of(a->arg[pos]);
        }
        int exists = cond_exists(a->rel, args, nargs);
        terms[nterms] = cond_not(exists);
        nterms++;
    }
    if (version >= 0) {
        int args[MAX_ATTR];
        int head_rel = r->head_rel;
        for (int pos = 0; pos < arity; pos++) {
            args[pos] = re_of(r->head[pos]);
        }
        int exists = cond_exists(head_rel, args, arity);
        terms[nterms] = cond_not(exists);
        nterms++;
        for (int j = version + 1; j < nrule_scc; j++) {
            Atom *a = &r->body[rule_scc_body[j]];
            int nargs = rels[a->rel].arity;
            for (int pos = 0; pos < nargs; pos++) {
                args[pos] = re_of(a->arg[pos]);
            }
            int from_delta = delta_rel[a->rel];
            int old = cond_exists(from_delta, args, nargs);
            terms[nterms] = cond_not(old);
            nterms++;
        }
    }
    for (int i = 0; i < nbind_conds; i++) {
        terms[nterms] = bind_conds[i];
        nterms++;
    }

    static int per_level[MAX_BODY][MAX_CONDS];
    static int nper[MAX_BODY];
    for (int lev = 0; lev < nlevels; lev++) {
        nper[lev] = 0;
    }
    for (int i = 0; i < nterms; i++) {
        int lev = cond_level(terms[i], 0);
        per_level[lev][nper[lev]] = terms[i];
        nper[lev]++;
    }

    int head_vals[MAX_ATTR];
    for (int pos = 0; pos < arity; pos++) {
        head_vals[pos] = re_of(r->head[pos]);
    }
    int op = op_insert(target, head_vals, arity);
    for (int lev = nlevels - 1; lev >= 0; lev--) {
        int cond = -1;
        for (int i = 0; i < nper[lev]; i++) {
            if (cond < 0) {
                cond = per_level[lev][i];
            } else {
                cond = cond_and(cond, per_level[lev][i]);
            }
        }
        if (cond >= 0) {
            op = op_filter(cond, op);
        }
        int atom = atom_of_level[lev];
        op = op_scan(scan_rel[atom], lev, op);
    }
    return stmt_query(op);
}

/* ------------------------------------------------------------------ */
/* Printing the Datalog program.                                       */

static void print_dat_expr(int e) {
    Expr *p = &exprs[e];
    if (p->kind == E_VAR) {
        emit("%s", p->name);
    } else if (p->kind == E_NUM) {
        emit("%lld", p->val);
    } else if (p->kind == E_SYM) {
        emit("\"%s\"", sym_of(p->val));
    } else {
        const char *op = p->kind == E_ADD ? "+" : p->kind == E_SUB ? "-" : "*";
        emit("(");
        print_dat_expr(p->a);
        emit(" %s ", op);
        print_dat_expr(p->b);
        emit(")");
    }
}

static const char *op_text(Op op) {
    if (op == OP_EQ) {
        return "=";
    }
    if (op == OP_NE) {
        return "!=";
    }
    if (op == OP_LT) {
        return "<";
    }
    if (op == OP_LE) {
        return "<=";
    }
    return ">=";
}

static void print_dat_atom(int rel, const int *args) {
    emit("%s(", rels[rel].name);
    for (int i = 0; i < rels[rel].arity; i++) {
        if (i > 0) {
            emit(", ");
        }
        print_dat_expr(args[i]);
    }
    emit(")");
}

static void stage_datalog(const char *example) {
    emit("== stage_datalog: the program of %s ==\n", example);
    for (int r = 0; r < nrels; r++) {
        emit(".decl %s(", rels[r].name);
        for (int i = 0; i < rels[r].arity; i++) {
            char col = (char)('x' + i);
            emit("%s%c: symbol/number", i > 0 ? ", " : "", col);
        }
        emit(")\n");
    }
    for (int i = 0; i < nfacts; i++) {
        Fact *f = &facts[i];
        emit("%s(", rels[f->rel].name);
        for (int pos = 0; pos < rels[f->rel].arity; pos++) {
            if (pos > 0) {
                emit(", ");
            }
            if (is_sym(f->val[pos])) {
                emit("\"%s\"", sym_of(f->val[pos]));
            } else {
                emit("%lld", f->val[pos]);
            }
        }
        emit(").\n");
    }
    for (int i = 0; i < nrules; i++) {
        Rule *r = &rules[i];
        print_dat_atom(r->head_rel, r->head);
        emit(" :- ");
        int terms = r->nbody + r->ncons;
        for (int t = 0; t < terms; t++) {
            if (t > 0) {
                emit(", ");
            }
            if (t < r->nbody) {
                if (r->body[t].neg) {
                    emit("!");
                }
                print_dat_atom(r->body[t].rel, r->body[t].arg);
            } else {
                int c = t - r->nbody;
                print_dat_expr(r->cons[c].lhs);
                emit(" %s ", op_text(r->cons[c].op));
                print_dat_expr(r->cons[c].rhs);
            }
        }
        emit(".\n");
    }
    emit(".output %s\n", rels[output_rel].name);
}

/* ------------------------------------------------------------------ */
/* Printing the RAM form.                                              */

static void print_re(int e) {
    RExpr *p = &rexprs[e];
    if (p->kind == R_NUM) {
        emit("NUMBER(%lld)", p->val);
    } else if (p->kind == R_SYM) {
        emit("STRING(\"%s\")", sym_of(p->val));
    } else if (p->kind == R_TUPLE) {
        emit("t%d.%d", p->level, p->col);
    } else {
        const char *op = p->kind == R_ADD ? "+" : p->kind == R_SUB ? "-" : "*";
        emit("(");
        print_re(p->a);
        emit(" %s ", op);
        print_re(p->b);
        emit(")");
    }
}

static void print_cond(int c) {
    Cond *p = &conds[c];
    if (p->kind == C_CONS) {
        emit("(");
        print_re(p->a);
        emit(" %s ", op_text(p->op));
        print_re(p->b);
        emit(")");
    } else if (p->kind == C_NOT) {
        emit("(NOT ");
        print_cond(p->a);
        emit(")");
    } else if (p->kind == C_AND) {
        emit("(");
        print_cond(p->a);
        emit(" AND ");
        print_cond(p->b);
        emit(")");
    } else {
        emit("(");
        for (int i = 0; i < p->nargs; i++) {
            if (i > 0) {
                emit(",");
            }
            print_re(p->args[i]);
        }
        emit(") IN %s", rels[p->rel].name);
    }
}

static void print_op(int o, int depth) {
    RamOp *p = &ops[o];
    for (int i = 0; i < depth; i++) {
        emit("  ");
    }
    if (p->kind == O_INSERT) {
        emit("INSERT (");
        for (int i = 0; i < p->nvals; i++) {
            if (i > 0) {
                emit(", ");
            }
            print_re(p->vals[i]);
        }
        emit(") INTO %s\n", rels[p->rel].name);
        return;
    }
    if (p->kind == O_FILTER) {
        emit("IF ");
        print_cond(p->cond);
        emit("\n");
        print_op(p->child, depth + 1);
        return;
    }
    emit("FOR t%d IN %s", p->level, rels[p->rel].name);
    if (p->kind == O_ISCAN) {
        int first = 1;
        for (int i = 0; i < p->ncols; i++) {
            emit("%s", first ? " ON INDEX " : " AND ");
            first = 0;
            emit("t%d.%d = ", p->level, p->col[i]);
            print_re(p->bounds[i]);
        }
    }
    emit("\n");
    print_op(p->child, depth + 1);
}

static void print_stmt(int s, int depth) {
    Stmt *p = &stmts[s];
    for (int i = 0; i < depth; i++) {
        emit("  ");
    }
    if (p->kind == S_QUERY) {
        emit("QUERY\n");
        print_op(p->op, depth + 1);
        for (int i = 0; i < depth; i++) {
            emit("  ");
        }
        emit("END QUERY\n");
    } else if (p->kind == S_SEQ) {
        if (p->name[0] != '\0') {
            emit("; stratum %s\n", p->name);
        } else {
            emit("SEQUENCE\n");
        }
        for (int i = 0; i < p->nkids; i++) {
            print_stmt(p->kids[i], depth + 1);
        }
        if (p->name[0] == '\0') {
            for (int i = 0; i < depth; i++) {
                emit("  ");
            }
            emit("END SEQUENCE\n");
        }
    } else if (p->kind == S_LOOP) {
        emit("LOOP\n");
        print_stmt(p->op, depth + 1);
        for (int i = 0; i < depth; i++) {
            emit("  ");
        }
        emit("END LOOP\n");
    } else if (p->kind == S_EXIT) {
        emit("EXIT ");
        for (int i = 0; i < p->nrel_list; i++) {
            emit("%sISEMPTY(%s)", i > 0 ? " AND " : "", rels[p->rel_list[i]].name);
        }
        emit("\n");
    } else if (p->kind == S_CLEAR) {
        emit("CLEAR %s\n", rels[p->rel_a].name);
    } else {
        emit("SWAP %s WITH %s\n", rels[p->rel_a].name, rels[p->rel_b].name);
    }
}

static void print_relations(void) {
    for (int r = 0; r < nrels; r++) {
        emit("relation %s\n", rels[r].name);
    }
}

/* ------------------------------------------------------------------ */
/* Building the RAM program: one stratum per SCC, semi-naive for a     */
/* recursive one.                                                      */

static int program_root;

static int re_const(Val v) {
    if (is_sym(v)) {
        return re_sym(v);
    }
    return re_num(v);
}

static void add_fact_query(int seq, Fact *f) {
    int arity = rels[f->rel].arity;
    int vals[MAX_ATTR];
    for (int pos = 0; pos < arity; pos++) {
        vals[pos] = re_const(f->val[pos]);
    }
    int ins = op_insert(f->rel, vals, arity);
    int q = stmt_query(ins);
    stmt_push(seq, q);
}

static void add_copy_query(int seq, int from, int to) {
    int arity = rels[from].arity;
    int vals[MAX_ATTR];
    for (int pos = 0; pos < arity; pos++) {
        vals[pos] = re_tuple(0, pos);
    }
    int ins = op_insert(to, vals, arity);
    int scan = op_scan(from, 0, ins);
    int q = stmt_query(scan);
    stmt_push(seq, q);
}

static int comp_is_recursive(int c) {
    int recursive = 0;
    for (int a = 0; a < comp_size[c]; a++) {
        for (int b = 0; b < comp_size[c]; b++) {
            if (dep[comp_members[c][a]][comp_members[c][b]]) {
                recursive = 1;
            }
        }
    }
    return recursive;
}

static void make_recursive_relations(int c) {
    for (int m = 0; m < comp_size[c]; m++) {
        int rel = comp_members[c][m];
        char name[MAX_NAME];
        strcpy(name, "@delta_");
        strcat(name, rels[rel].name);
        int d = rel_add(name, rels[rel].arity);
        delta_rel[rel] = d;
        strcpy(name, "@new_");
        strcat(name, rels[rel].name);
        int n = rel_add(name, rels[rel].arity);
        new_rel[rel] = n;
    }
}

static void build_ram(void) {
    for (int i = 0; i < nrels; i++) {
        delta_rel[i] = -1;
        new_rel[i] = -1;
    }
    for (int c = 0; c < ncomp; c++) {
        if (comp_is_recursive(c)) {
            make_recursive_relations(c);
        }
    }

    int root = stmt_seq();
    for (int oi = 0; oi < norder; oi++) {
        int c = comp_order[oi];
        int seq = stmt_seq();
        strcpy(stmts[seq].name, rels[comp_members[c][0]].name);
        int recursive = comp_is_recursive(c);
        for (int m = 0; m < comp_size[c]; m++) {
            stmt_rel_add(seq, comp_members[c][m]);
        }

        for (int m = 0; m < comp_size[c]; m++) {
            int rel = comp_members[c][m];
            for (int fi = 0; fi < nfacts; fi++) {
                if (facts[fi].rel == rel) {
                    add_fact_query(seq, &facts[fi]);
                }
            }
        }
        for (int m = 0; m < comp_size[c]; m++) {
            int rel = comp_members[c][m];
            for (int ri = 0; ri < nrules; ri++) {
                if (rules[ri].head_rel != rel) {
                    continue;
                }
                find_scc_body(ri);
                if (nrule_scc == 0) {
                    int q = lower_rule(ri, -1, rel);
                    stmt_push(seq, q);
                }
            }
        }

        if (recursive) {
            for (int m = 0; m < comp_size[c]; m++) {
                int rel = comp_members[c][m];
                add_copy_query(seq, rel, delta_rel[rel]);
            }
            int body = stmt_seq();
            for (int m = 0; m < comp_size[c]; m++) {
                int rel = comp_members[c][m];
                for (int ri = 0; ri < nrules; ri++) {
                    if (rules[ri].head_rel != rel) {
                        continue;
                    }
                    find_scc_body(ri);
                    for (int v = 0; v < nrule_scc; v++) {
                        int q = lower_rule(ri, v, new_rel[rel]);
                        stmt_push(body, q);
                    }
                }
            }
            int ex = stmt_exit();
            for (int m = 0; m < comp_size[c]; m++) {
                int rel = comp_members[c][m];
                stmt_rel_add(ex, new_rel[rel]);
            }
            stmt_push(body, ex);
            for (int m = 0; m < comp_size[c]; m++) {
                int rel = comp_members[c][m];
                add_copy_query(body, new_rel[rel], rel);
                int sw = stmt_swap(delta_rel[rel], new_rel[rel]);
                stmt_push(body, sw);
                int cl = stmt_clear(new_rel[rel]);
                stmt_push(body, cl);
            }
            int lp = stmt_loop(body);
            stmt_push(seq, lp);
            for (int m = 0; m < comp_size[c]; m++) {
                int rel = comp_members[c][m];
                int cl = stmt_clear(delta_rel[rel]);
                stmt_push(seq, cl);
            }
        }
        stmt_push(root, seq);
    }
    program_root = root;
}

/* ------------------------------------------------------------------ */
/* Index analysis: collect the searches, cover them with chains, and   */
/* rewrite every indexable scan.                                       */

static int search_mask[MAX_REL][MAX_SEARCH];
static int nsearch[MAX_REL];
static int idx_order[MAX_REL][MAX_INDEX][MAX_ATTR];
static int idx_len[MAX_REL][MAX_INDEX];
static int nindex[MAX_REL];

static void add_search(int rel, int mask) {
    for (int i = 0; i < nsearch[rel]; i++) {
        if (search_mask[rel][i] == mask) {
            return;
        }
    }
    search_mask[rel][nsearch[rel]] = mask;
    nsearch[rel]++;
}

/* The column an equality binds through a tuple at level, or -1. */
static int bound_col(Cond *p, int level, int *value) {
    int sides[2];
    sides[0] = p->a;
    sides[1] = p->b;
    for (int i = 0; i < 2; i++) {
        if (rexprs[sides[i]].kind == R_TUPLE && rexprs[sides[i]].level == level) {
            *value = sides[1 - i];
            return rexprs[sides[i]].col;
        }
    }
    return -1;
}

static int cond_mask_scan(int c, int level) {
    Cond *p = &conds[c];
    int mask = 0;
    if (p->kind == C_AND) {
        mask |= cond_mask_scan(p->a, level);
        mask |= cond_mask_scan(p->b, level);
    } else if (p->kind == C_CONS && p->op == OP_EQ) {
        int value = -1;
        int col = bound_col(p, level, &value);
        if (col >= 0 && !re_reads_level(value, level)) {
            mask |= 1 << col;
        }
    }
    return mask;
}

static void collect_exists(int c) {
    Cond *p = &conds[c];
    if (p->kind == C_AND) {
        collect_exists(p->a);
        collect_exists(p->b);
    } else if (p->kind == C_NOT) {
        collect_exists(p->a);
    } else if (p->kind == C_EXISTS) {
        int mask = 0;
        for (int i = 0; i < p->nargs; i++) {
            mask |= 1 << i;
        }
        add_search(p->rel, mask);
    }
}

static void collect_ops(int o) {
    RamOp *p = &ops[o];
    if (p->kind == O_FILTER) {
        collect_exists(p->cond);
        collect_ops(p->child);
    } else if (p->kind == O_SCAN) {
        if (ops[p->child].kind == O_FILTER) {
            int mask = cond_mask_scan(ops[p->child].cond, p->level);
            if (mask != 0) {
                add_search(p->rel, mask);
            }
        }
        collect_ops(p->child);
    }
}

static void collect_stmt(int s) {
    Stmt *p = &stmts[s];
    if (p->kind == S_QUERY) {
        collect_ops(p->op);
    } else if (p->kind == S_SEQ) {
        for (int i = 0; i < p->nkids; i++) {
            collect_stmt(p->kids[i]);
        }
    } else if (p->kind == S_LOOP) {
        collect_stmt(p->op);
    }
}

static int precedes(int a, int b) {
    return a != b && (a & ~b) == 0;
}

/* The index order chosen for each collected search mask. MakeIndex looks up
 * the mask that collect_stmt already recorded for the same scan, so the
 * entry is always present. */
static int mask_index[MAX_REL][1 << MAX_ATTR];

static void sort_searches(int rel) {
    for (int i = 1; i < nsearch[rel]; i++) {
        int mask = search_mask[rel][i];
        int j = i - 1;
        while (j >= 0 && search_mask[rel][j] > mask) {
            search_mask[rel][j + 1] = search_mask[rel][j];
            j--;
        }
        search_mask[rel][j + 1] = mask;
    }
}

/* Greedy chain cover: a chain starts at an unused search and extends by the
 * smallest unused search that adds columns, and every chain becomes one
 * index. Souffle gets the same shape from a maximum matching, which keeps
 * the number of indexes minimal; the greedy cover can use one more. */
static void build_indexes(int rel) {
    int n = nsearch[rel];
    nindex[rel] = 0;
    if (n == 0) {
        return;
    }
    int used[MAX_SEARCH];
    for (int i = 0; i < n; i++) {
        used[i] = 0;
    }
    for (int u = 0; u < n; u++) {
        if (used[u]) {
            continue;
        }
        int idx = nindex[rel];
        nindex[rel]++;
        int cols = 0;
        int len = 0;
        int cur = u;
        for (;;) {
            used[cur] = 1;
            mask_index[rel][search_mask[rel][cur]] = idx;
            int mask = search_mask[rel][cur];
            for (int col = 0; col < MAX_ATTR; col++) {
                if ((mask & (1 << col)) && !(cols & (1 << col))) {
                    idx_order[rel][idx][len] = col;
                    len++;
                    cols |= 1 << col;
                }
            }
            int next = -1;
            for (int v = 0; v < n; v++) {
                if (precedes(mask, search_mask[rel][v]) && !used[v]) {
                    next = v;
                    break;
                }
            }
            if (next < 0) {
                break;
            }
            cur = next;
        }
        idx_len[rel][idx] = len;
    }
}

static int pick_index(int rel, int mask) {
    return mask_index[rel][mask];
}

static int rewrite_cond(int c, int level, int *bound, int *nbound) {
    Cond *p = &conds[c];
    if (p->kind == C_AND) {
        int a = rewrite_cond(p->a, level, bound, nbound);
        int b = rewrite_cond(p->b, level, bound, nbound);
        if (a < 0) {
            return b;
        }
        if (b < 0) {
            return a;
        }
        return cond_and(a, b);
    }
    if (p->kind == C_CONS && p->op == OP_EQ) {
        int value = -1;
        int col = bound_col(p, level, &value);
        if (col >= 0 && !re_reads_level(value, level) && bound[col] < 0) {
            bound[col] = value;
            nbound[0]++;
            return -1;
        }
    }
    return c;
}

static void rewrite_ops(int o) {
    RamOp *p = &ops[o];
    if (p->kind == O_INSERT) {
        return;
    }
    rewrite_ops(p->child);
    if (p->kind != O_SCAN) {
        return;
    }
    if (ops[p->child].kind != O_FILTER) {
        return;
    }
    int arity = rels[p->rel].arity;
    int mask = cond_mask_scan(ops[p->child].cond, p->level);
    if (mask == 0) {
        return;
    }
    int idx = pick_index(p->rel, mask);
    int bound[MAX_ATTR];
    for (int col = 0; col < arity; col++) {
        bound[col] = -1;
    }
    int nbound = 0;
    int remaining = rewrite_cond(ops[p->child].cond, p->level, bound, &nbound);
    int child = ops[p->child].child;
    if (remaining >= 0) {
        child = op_filter(remaining, child);
    }
    p->kind = O_ISCAN;
    /* The search is a prefix of the chosen index, and every column of it has
     * a bound; later columns of the index are still scanned, not bounded. */
    p->ncols = 0;
    for (int i = 0; i < idx_len[p->rel][idx]; i++) {
        int col = idx_order[p->rel][idx][i];
        if (bound[col] < 0) {
            break;
        }
        p->col[p->ncols] = col;
        p->bounds[p->ncols] = bound[col];
        p->ncols++;
    }
    p->child = child;
}

static void rewrite_stmt(int s) {
    Stmt *p = &stmts[s];
    if (p->kind == S_QUERY) {
        rewrite_ops(p->op);
    } else if (p->kind == S_SEQ) {
        for (int i = 0; i < p->nkids; i++) {
            rewrite_stmt(p->kids[i]);
        }
    } else if (p->kind == S_LOOP) {
        rewrite_stmt(p->op);
    }
}

static void stage_index(const char *example) {
    for (int r = 0; r < nrels; r++) {
        nsearch[r] = 0;
        nindex[r] = 0;
    }
    collect_stmt(program_root);
    for (int r = 0; r < nrels; r++) {
        sort_searches(r);
        build_indexes(r);
    }
    emit("== stage_index: index selection for %s ==\n", example);
    for (int r = 0; r < nrels; r++) {
        if (nsearch[r] == 0) {
            continue;
        }
        emit("%s searches:", rels[r].name);
        for (int i = 0; i < nsearch[r]; i++) {
            emit(" {");
            int first = 1;
            for (int col = 0; col < MAX_ATTR; col++) {
                if (search_mask[r][i] & (1 << col)) {
                    emit("%s%d", first ? "" : ",", col);
                    first = 0;
                }
            }
            emit("}");
        }
        emit("\n");
        emit("%s indexes:", rels[r].name);
        for (int i = 0; i < nindex[r]; i++) {
            emit(" [");
            for (int c = 0; c < idx_len[r][i]; c++) {
                emit("%s%d", c > 0 ? "," : "", idx_order[r][i][c]);
            }
            emit("]");
        }
        emit("\n");
    }
    rewrite_stmt(program_root);
    print_relations();
    print_stmt(program_root, 0);
}

/* ------------------------------------------------------------------ */
/* Interpreting the RAM program.                                       */

static Val rows[MAX_REL][MAX_ROWS][MAX_ATTR];
static int nrows[MAX_REL];

static int g_round_inserts;
static int round_count[MAX_RAM];
static int nround_count;

static int is_new_rel(int rel) {
    return strncmp(rels[rel].name, "@new_", 5) == 0;
}

static void insert_row(int rel, const Val *row) {
    int arity = rels[rel].arity;
    for (int i = 0; i < nrows[rel]; i++) {
        int same = 1;
        for (int pos = 0; pos < arity; pos++) {
            if (rows[rel][i][pos] != row[pos]) {
                same = 0;
            }
        }
        if (same) {
            return;
        }
    }
    for (int pos = 0; pos < arity; pos++) {
        rows[rel][nrows[rel]][pos] = row[pos];
    }
    nrows[rel]++;
    if (is_new_rel(rel)) {
        g_round_inserts++;
    }
}

static Val re_eval(int e, Val tup[MAX_BODY][MAX_ATTR]) {
    RExpr *p = &rexprs[e];
    if (p->kind == R_NUM || p->kind == R_SYM) {
        return p->val;
    }
    if (p->kind == R_TUPLE) {
        return tup[p->level][p->col];
    }
    Val a = re_eval(p->a, tup);
    Val b = re_eval(p->b, tup);
    if (p->kind == R_ADD) {
        return a + b;
    }
    if (p->kind == R_SUB) {
        return a - b;
    }
    return a * b;
}

static int cond_eval(int c, Val tup[MAX_BODY][MAX_ATTR]) {
    Cond *p = &conds[c];
    if (p->kind == C_CONS) {
        Val a = re_eval(p->a, tup);
        Val b = re_eval(p->b, tup);
        if (p->op == OP_EQ) {
            return a == b;
        }
        if (p->op == OP_NE) {
            return a != b;
        }
        if (p->op == OP_LT) {
            return a < b;
        }
        if (p->op == OP_LE) {
            return a <= b;
        }
        return a >= b;
    }
    if (p->kind == C_NOT) {
        return !cond_eval(p->a, tup);
    }
    if (p->kind == C_AND) {
        return cond_eval(p->a, tup) && cond_eval(p->b, tup);
    }
    for (int i = 0; i < nrows[p->rel]; i++) {
        int same = 1;
        for (int pos = 0; pos < p->nargs; pos++) {
            Val value = re_eval(p->args[pos], tup);
            if (rows[p->rel][i][pos] != value) {
                same = 0;
            }
        }
        if (same) {
            return 1;
        }
    }
    return 0;
}

static void op_run(int o, Val tup[MAX_BODY][MAX_ATTR]) {
    RamOp *p = &ops[o];
    if (p->kind == O_INSERT) {
        Val row[MAX_ATTR];
        for (int pos = 0; pos < p->nvals; pos++) {
            row[pos] = re_eval(p->vals[pos], tup);
        }
        insert_row(p->rel, row);
        return;
    }
    if (p->kind == O_FILTER) {
        if (cond_eval(p->cond, tup)) {
            op_run(p->child, tup);
        }
        return;
    }
    if (p->kind == O_SCAN) {
        int total = nrows[p->rel];
        for (int i = 0; i < total; i++) {
            for (int pos = 0; pos < rels[p->rel].arity; pos++) {
                tup[p->level][pos] = rows[p->rel][i][pos];
            }
            op_run(p->child, tup);
        }
        return;
    }
    int total = nrows[p->rel];
    for (int i = 0; i < total; i++) {
        int ok = 1;
        for (int c = 0; c < p->ncols; c++) {
            Val value = re_eval(p->bounds[c], tup);
            if (rows[p->rel][i][p->col[c]] != value) {
                ok = 0;
            }
        }
        if (ok) {
            for (int pos = 0; pos < rels[p->rel].arity; pos++) {
                tup[p->level][pos] = rows[p->rel][i][pos];
            }
            op_run(p->child, tup);
        }
    }
}

static Val swap_buffer[MAX_ROWS][MAX_ATTR];

static int stmt_run(int s) {
    Stmt *p = &stmts[s];
    if (p->kind == S_QUERY) {
        Val tup[MAX_BODY][MAX_ATTR];
        op_run(p->op, tup);
        return 1;
    }
    if (p->kind == S_SEQ) {
        for (int i = 0; i < p->nkids; i++) {
            if (!stmt_run(p->kids[i])) {
                return 0;
            }
        }
        return 1;
    }
    if (p->kind == S_LOOP) {
        for (;;) {
            g_round_inserts = 0;
            int cont = stmt_run(p->op);
            round_count[nround_count] = g_round_inserts;
            nround_count++;
            if (!cont) {
                return 1;
            }
        }
    }
    if (p->kind == S_EXIT) {
        for (int i = 0; i < p->nrel_list; i++) {
            if (nrows[p->rel_list[i]] > 0) {
                return 1;
            }
        }
        return 0;
    }
    if (p->kind == S_CLEAR) {
        nrows[p->rel_a] = 0;
        return 1;
    }
    int a = p->rel_a;
    int b = p->rel_b;
    for (int i = 0; i < nrows[a]; i++) {
        for (int pos = 0; pos < MAX_ATTR; pos++) {
            swap_buffer[i][pos] = rows[a][i][pos];
        }
    }
    for (int i = 0; i < nrows[b]; i++) {
        for (int pos = 0; pos < MAX_ATTR; pos++) {
            rows[a][i][pos] = rows[b][i][pos];
        }
    }
    for (int i = 0; i < nrows[a]; i++) {
        for (int pos = 0; pos < MAX_ATTR; pos++) {
            rows[b][i][pos] = swap_buffer[i][pos];
        }
    }
    int na = nrows[a];
    nrows[a] = nrows[b];
    nrows[b] = na;
    return 1;
}

static void stage_ram(const char *example) {
    emit("== stage_ram: lowering of %s ==\n", example);
    print_relations();
    print_stmt(program_root, 0);
}

static void stage_run(const char *example) {
    emit("== stage_run: semi-naive evaluation of %s ==\n", example);
    Stmt *root = &stmts[program_root];
    for (int i = 0; i < root->nkids; i++) {
        Stmt *p = &stmts[root->kids[i]];
        int before = 0;
        for (int j = 0; j < p->nrel_list; j++) {
            before += nrows[p->rel_list[j]];
        }
        nround_count = 0;
        stmt_run(root->kids[i]);
        int after = 0;
        for (int j = 0; j < p->nrel_list; j++) {
            after += nrows[p->rel_list[j]];
        }
        emit("  scc %s: %d tuples\n", p->name, after - before);
        for (int r = 0; r < nround_count; r++) {
            if (round_count[r] > 0) {
                emit("    round %d: +%d\n", r + 1, round_count[r]);
            } else {
                emit("    round %d: nothing new\n", r + 1);
            }
        }
    }
    emit("  output %s (%d tuples)\n", rels[output_rel].name, nrows[output_rel]);
}

/* ------------------------------------------------------------------ */
/* The output relation, in the order Souffle stores it.                */

static int out_arity;

static int val_cmp(Val a, Val b) {
    if (a == b) {
        return 0;
    }
    if (is_sym(a)) {
        return strcmp(sym_of(a), sym_of(b)) < 0 ? -1 : 1;
    }
    return a < b ? -1 : 1;
}

static int row_cmp(const Val *a, const Val *b) {
    int i = 0;
    while (i < out_arity - 1 && val_cmp(a[i], b[i]) == 0) {
        i++;
    }
    return val_cmp(a[i], b[i]);
}

/* Insertion sort keeps the comparison order fixed, so the dump is the same
 * for every compiler and C library. */
static void sort_output(int rel, int n) {
    for (int i = 1; i < n; i++) {
        Val key[MAX_ATTR];
        for (int c = 0; c < out_arity; c++) {
            key[c] = rows[rel][i][c];
        }
        int j = i - 1;
        while (j >= 0 && row_cmp(rows[rel][j], key) > 0) {
            for (int c = 0; c < out_arity; c++) {
                rows[rel][j + 1][c] = rows[rel][j][c];
            }
            j--;
        }
        for (int c = 0; c < out_arity; c++) {
            rows[rel][j + 1][c] = key[c];
        }
    }
}

static void print_output(void) {
    int n = nrows[output_rel];
    out_arity = rels[output_rel].arity;
    sort_output(output_rel, n);
    for (int i = 0; i < n; i++) {
        for (int col = 0; col < out_arity; col++) {
            if (col > 0) {
                putchar('\t');
            }
            Val v = rows[output_rel][i][col];
            if (is_sym(v)) {
                printf("%s", sym_of(v));
            } else {
                printf("%lld", v);
            }
        }
        putchar('\n');
    }
}

int main(int argc, char **argv) {
    if (argc < 2) {
        return 2;
    }
    const char *example = argv[1];
    if (strcmp(example, "hello") == 0) {
        example_hello();
    } else if (strcmp(example, "arithmetic") == 0) {
        example_arithmetic();
    } else if (strcmp(example, "branch") == 0) {
        example_branch();
    } else if (strcmp(example, "call") == 0) {
        example_call();
    } else if (strcmp(example, "loop") == 0) {
        example_loop();
    } else if (strcmp(example, "index") == 0) {
        example_index();
    } else if (strcmp(example, "negation") == 0) {
        example_negation();
    } else if (strcmp(example, "chain") == 0) {
        example_chain();
    } else {
        return 2;
    }

    stage_datalog(example);
    build_dependencies();
    build_components();
    build_ram();
    stage_ram(example);
    stage_index(example);
    stage_run(example);
    print_output();
    return 0;
}
