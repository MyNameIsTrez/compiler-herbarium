/* dialyzer: success typings over the call graph's SCCs.
 *
 * The input is a handful of Core Erlang style function definitions, built by hand. The stages
 * build them, order the call graph, generate type constraints, solve each SCC to a fixpoint and
 * warn about call sites that pass an argument disjoint from the callee's inferred domain. The
 * program is then run so stdout is the output of its Lua twin. See README.md and FIDELITY.md.
 */

#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Stages write their intermediate form to stderr; only the running program writes to stdout. */
#define DUMP(...) fprintf(stderr, __VA_ARGS__)

#define MAX_VARS 64
#define MAX_ATOMS 32
#define MAX_FUNS 16
#define MAX_CLAUSES 4
#define MAX_PAT 3
#define MAX_CALLS 32
#define HEAP_CELLS 4096

/* A type is a set of the four constructors this toy world has. The empty set is none(), the full
 * set is any(), so join is a bitwise or, meet a bitwise and, and disjointness a zero meet. */
typedef unsigned Type;
enum {
    T_NIL = 1u,
    T_CONS = 2u,
    T_INT = 4u,
    T_ATOM = 8u
};
#define T_NONE 0u
#define T_ANY (T_NIL | T_CONS | T_INT | T_ATOM)

/* ---------------------------------------------------------------- expressions */

enum { E_VAR, E_ATOM, E_INT, E_NIL, E_CONS, E_ARITH, E_CMP, E_CASE, E_CALL, E_LET, E_CLAUSE };
enum { OP_ADD, OP_SUB, OP_MUL };

typedef struct Node Node;
struct Node {
    int kind;
    int ival;      /* var id, atom id, integer value or operator */
    Node *ch[2];
    Node *clauses; /* first clause of a case */
    Node *next;    /* next clause */
    Node *pat;     /* pattern of a clause */
};

/* Patterns are variables, atoms, nil and cons(var, var); a case clause is a pattern and a body. */
typedef struct {
    int id;
    const char *name;
    int arity;
    int pvar[MAX_CLAUSES][MAX_PAT]; /* the variable of a parameter pattern, or -1 */
    int nclauses;
    Node *pat[MAX_CLAUSES][MAX_PAT];
    Node *body[MAX_CLAUSES];
} Fun;

static Node nodes[2048];
static int nnodes;
static Fun funs[MAX_FUNS];
static int nfuns;
static const char *var_names[MAX_VARS];
static int nvars;
static const char *atom_names[MAX_ATOMS];
static int natoms;

static Node *node(int kind, int ival, Node *a, Node *b)
{
    Node *n = &nodes[nnodes++];
    n->kind = kind;
    n->ival = ival;
    n->ch[0] = a;
    n->ch[1] = b;
    n->clauses = NULL;
    n->next = NULL;
    n->pat = NULL;
    return n;
}

static int intern(const char **table, int *count, const char *name)
{
    int i = 0;
    while (i < *count) {
        if (strcmp(table[i], name) == 0) {
            return i;
        }
        i = i + 1;
    }
    table[*count] = name;
    *count = *count + 1;
    return *count - 1;
}

static int var(const char *name) { return intern(var_names, &nvars, name); }
static int atom(const char *name) { return intern(atom_names, &natoms, name); }

static Node *v(int id) { return node(E_VAR, id, NULL, NULL); }
static Node *anum(int value) { return node(E_INT, value, NULL, NULL); }
static Node *aatom(const char *name) { return node(E_ATOM, atom(name), NULL, NULL); }
static Node *anil(void) { return node(E_NIL, 0, NULL, NULL); }
static Node *acons(Node *hd, Node *tl) { return node(E_CONS, 0, hd, tl); }
static Node *arith(int op, Node *a, Node *b) { return node(E_ARITH, op, a, b); }
static Node *cmp(Node *a, Node *b) { return node(E_CMP, 0, a, b); }
static Node *call(const char *name, Node *a, Node *b) { return node(E_CALL, atom(name), a, b); }
static Node *let(int id, Node *value, Node *body) { return node(E_LET, id, value, body); }

static Node *clause(Node *pat, Node *body)
{
    Node *c = node(E_CLAUSE, 0, body, NULL);
    c->pat = pat;
    return c;
}

static Node *acase(Node *scrutinee, Node *clauses)
{
    Node *n = node(E_CASE, 0, scrutinee, NULL);
    n->clauses = clauses;
    return n;
}

static Fun *newfun(const char *name, int arity)
{
    Fun *f = &funs[nfuns++];
    f->id = nfuns - 1;
    f->name = name;
    f->arity = arity;
    f->nclauses = 0;
    return f;
}

static void add_clause(Fun *f, Node *pat0, Node *pat1, Node *body)
{
    int c = f->nclauses;
    int p = 0;
    f->pat[c][0] = pat0;
    f->pat[c][1] = pat1;
    f->body[c] = body;
    while (p < f->arity) {
        f->pvar[c][p] = f->pat[c][p]->kind == E_VAR ? f->pat[c][p]->ival : -1;
        p = p + 1;
    }
    f->nclauses = c + 1;
}

/* ---------------------------------------------------------------- types */

static void print_type(Type t)
{
    static const char *name[4] = { "nil()", "cons()", "integer()", "atom()" };
    Type bit = T_NIL;
    int i = 0;
    int first = 1;
    if (t == T_NONE) {
        DUMP("none()");
        return;
    }
    if (t == T_ANY) {
        DUMP("any()");
        return;
    }
    while (i < 4) {
        if (t & bit) {
            if (!first) {
                DUMP("|");
            }
            DUMP("%s", name[i]);
            first = 0;
        }
        bit = bit << 1;
        i = i + 1;
    }
}

/* ---------------------------------------------------------------- printing the Core-like terms */

static void print_pat(Node *p)
{
    if (p->kind == E_VAR) {
        DUMP("var %s", var_names[p->ival]);
    } else if (p->kind == E_ATOM) {
        DUMP("atom '%s'", atom_names[p->ival]);
    } else if (p->kind == E_NIL) {
        DUMP("nil");
    } else {
        DUMP("cons(");
        print_pat(p->ch[0]);
        DUMP(", ");
        print_pat(p->ch[1]);
        DUMP(")");
    }
}

static void print_expr(Node *e, int depth)
{
    int i;
    if (e->kind == E_VAR) {
        DUMP("%s", var_names[e->ival]);
    } else if (e->kind == E_ATOM) {
        DUMP("'%s'", atom_names[e->ival]);
    } else if (e->kind == E_INT) {
        DUMP("%d", e->ival);
    } else if (e->kind == E_NIL) {
        DUMP("[]");
    } else if (e->kind == E_CONS) {
        DUMP("[");
        print_expr(e->ch[0], depth);
        DUMP(" | ");
        print_expr(e->ch[1], depth);
        DUMP("]");
    } else if (e->kind == E_ARITH) {
        static const char *opname[3] = { "+", "-", "*" };
        DUMP("(%s ", opname[e->ival]);
        print_expr(e->ch[0], depth);
        DUMP(" ");
        print_expr(e->ch[1], depth);
        DUMP(")");
    } else if (e->kind == E_CMP) {
        DUMP("(< ");
        print_expr(e->ch[0], depth);
        DUMP(" ");
        print_expr(e->ch[1], depth);
        DUMP(")");
    } else if (e->kind == E_CALL) {
        DUMP("call '%s'(", atom_names[e->ival]);
        print_expr(e->ch[0], depth);
        if (e->ch[1] != NULL) {
            DUMP(", ");
            print_expr(e->ch[1], depth);
        }
        DUMP(")");
    } else if (e->kind == E_LET) {
        DUMP("let %s = ", var_names[e->ival]);
        print_expr(e->ch[0], depth);
        DUMP(" in ");
        print_expr(e->ch[1], depth);
    } else {
        Node *c = e->clauses;
        DUMP("case ");
        print_expr(e->ch[0], depth);
        while (c != NULL) {
            DUMP("\n");
            for (i = 0; i < depth + 1; i++) {
                DUMP("  ");
            }
            DUMP("clause ");
            print_pat(c->pat);
            DUMP(" -> ");
            print_expr(c->ch[0], depth + 1);
            c = c->next;
        }
        DUMP("\n");
        for (i = 0; i < depth; i++) {
            DUMP("  ");
        }
        DUMP("end");
    }
}

static void stage_core(void)
{
    int f = 0;
    DUMP("== stage_core ==\n");
    while (f < nfuns) {
        int c = 0;
        Fun *fn = &funs[f];
        DUMP("function %s/%d\n", fn->name, fn->arity);
        while (c < fn->nclauses) {
            int p = 0;
            DUMP("  clause %d: patterns", c + 1);
            while (p < fn->arity) {
                DUMP(" ");
                print_pat(fn->pat[c][p]);
                p = p + 1;
            }
            DUMP("\n    body: ");
            print_expr(fn->body[c], 2);
            DUMP("\n");
            c = c + 1;
        }
        f = f + 1;
    }
}

/* ---------------------------------------------------------------- the examples */

static Node *seq2(Node *a, Node *b)
{
    return let(var("_"), a, b);
}

static void build_hello(void)
{
    Fun *m = newfun("main", 0);
    add_clause(m, NULL, NULL, seq2(call("print", aatom("Hello, world!"), NULL), aatom("ok")));
}

static void build_arithmetic(void)
{
    Fun *m = newfun("main", 0);
    Node *e = arith(OP_SUB, arith(OP_MUL, arith(OP_ADD, anum(2), anum(3)), anum(4)), anum(6));
    add_clause(m, NULL, NULL, seq2(call("print", e, NULL), aatom("ok")));
}

static void build_branch(void)
{
    Fun *m = newfun("main", 0);
    int a = var("a");
    int b = var("b");
    Node *t = clause(aatom("true"), call("print", v(b), NULL));
    Node *f = clause(aatom("false"), call("print", v(a), NULL));
    t->next = f;
    Node *body = let(a, anum(3), let(b, anum(5), acase(cmp(v(a), v(b)), t)));
    add_clause(m, NULL, NULL, body);
}

static void build_call(void)
{
    int n = var("n");
    Fun *fact = newfun("fact", 1);
    Node *t = clause(aatom("true"), anum(1));
    Node *f = clause(aatom("false"), arith(OP_MUL, v(n), call("fact", arith(OP_SUB, v(n), anum(1)), NULL)));
    t->next = f;
    add_clause(fact, v(n), NULL, acase(cmp(v(n), anum(2)), t));
    Fun *m = newfun("main", 0);
    add_clause(m, NULL, NULL, seq2(call("print", call("fact", anum(5), NULL), NULL), aatom("ok")));
}

static void build_loop(void)
{
    int i = var("i");
    int s = var("s");
    Fun *loop = newfun("loop", 2);
    Node *t = clause(aatom("true"), call("loop", arith(OP_ADD, v(i), anum(1)), arith(OP_ADD, v(s), v(i))));
    Node *f = clause(aatom("false"), v(s));
    t->next = f;
    add_clause(loop, v(i), v(s), acase(cmp(v(i), anum(11)), t));
    Fun *m = newfun("main", 0);
    add_clause(m, NULL, NULL, seq2(call("print", call("loop", anum(1), anum(0)), NULL), aatom("ok")));
}

/* len/1 is the exported wrapper, so the call to the recursive worker count/1 is what gives len/1
 * its domain. count/1's two clauses are solved one per round, so its parameter domain grows
 * nil(), then nil()|cons(), and stops once a round changes nothing. */
static void build_widen(void)
{
    int l = var("l");
    int h = var("h");
    int t = var("t");
    Fun *len = newfun("len", 1);
    Fun *count = newfun("count", 1);
    Node *c_nil = clause(anil(), anum(0));
    Node *c_cons = clause(acons(v(h), v(t)), arith(OP_ADD, anum(1), call("count", v(t), NULL)));
    c_nil->next = c_cons;
    add_clause(count, v(l), NULL, acase(v(l), c_nil));
    add_clause(len, v(l), NULL, call("count", v(l), NULL));
    Fun *m = newfun("main", 0);
    Node *p1 = call("print", call("len", anil(), NULL), NULL);
    Node *p2 = call("print", call("len", acons(anum(10), acons(anum(20), acons(anum(30), anil()))), NULL), NULL);
    add_clause(m, NULL, NULL, seq2(p1, p2));
}

/* f/1 really is called with an atom, in a branch that never runs. sum/1 is called the same way,
 * and that call is not even inside the dead branch, so the warning and the fall-through of the
 * interpreter both come from it: sum/1's clauses cover only lists, and the case below covers only
 * non-empty ones, so both the call and the case match nothing at run time. */
static void build_disjoint(void)
{
    int x = var("x");
    int h = var("h");
    int t = var("t");
    Fun *f = newfun("f", 1);
    Fun *sumf = newfun("sum", 1);
    add_clause(f, v(x), NULL, arith(OP_ADD, v(x), anum(1)));
    add_clause(sumf, anil(), NULL, anum(0));
    add_clause(sumf, acons(v(h), v(t)), NULL, arith(OP_ADD, v(h), call("sum", v(t), NULL)));
    Fun *mainf = newfun("main", 0);
    Node *tr = clause(aatom("true"), call("print", call("f", aatom("ok"), NULL), NULL));
    Node *fa = clause(aatom("false"), call("print", call("f", anum(41), NULL), NULL));
    Node *zero = clause(aatom("zero"), anum(0));
    Node *only_cons = clause(acons(v(h), v(t)), v(h));
    zero->next = only_cons;
    tr->next = fa;
    add_clause(mainf, NULL, NULL,
               let(var("_"), acase(call("sum", aatom("unused"), NULL), zero),
                   acase(cmp(anum(1), anum(0)), tr)));
}

static int main_fun;

static int known_example(const char *name)
{
    static const char *names[] = { "arithmetic", "branch", "call", "disjoint", "hello", "loop", "widen" };
    int i = 0;
    while (i < 7) {
        if (strcmp(names[i], name) == 0) {
            return 1;
        }
        i = i + 1;
    }
    return 0;
}

static void build_program(const char *name)
{
    (void)atom("print");
    if (strcmp(name, "disjoint") == 0) {
        build_disjoint();
    } else if (strcmp(name, "hello") == 0) {
        build_hello();
    } else if (strcmp(name, "arithmetic") == 0) {
        build_arithmetic();
    } else if (strcmp(name, "branch") == 0) {
        build_branch();
    } else if (strcmp(name, "call") == 0) {
        build_call();
    } else if (strcmp(name, "loop") == 0) {
        build_loop();
    } else {
        build_widen();
    }
    main_fun = nfuns - 1;
}

/* ---------------------------------------------------------------- call graph and SCCs */

static int call_target(int atom_id)
{
    int i = 0;
    while (i < nfuns) {
        if (strcmp(atom_names[atom_id], funs[i].name) == 0) {
            return i;
        }
        i = i + 1;
    }
    return -1;
}

static int edges[MAX_FUNS][MAX_FUNS];
static int scc_of[MAX_FUNS];   /* the smallest member of the SCC, which names it */
static int scc_rank[MAX_FUNS]; /* 0 for the SCCs every other SCC depends on */
static int scc_count;
static int scc_members[MAX_FUNS][MAX_FUNS];
static int scc_size[MAX_FUNS];

/* Visit the calls in a body; the callee is added to the caller's edge row. */
static void collect_calls(Node *e, int from)
{
    if (e == NULL) {
        return;
    }
    if (e->kind == E_CALL) {
        int t = call_target(e->ival);
        if (t >= 0) {
            edges[from][t] = 1;
        }
    }
    if (e->kind == E_CASE) {
        Node *c = e->clauses;
        while (c != NULL) {
            collect_calls(c->ch[0], from);
            c = c->next;
        }
    }
    collect_calls(e->ch[0], from);
    collect_calls(e->ch[1], from);
}

static void build_callgraph(void)
{
    int f = 0;
    while (f < nfuns) {
        int c = 0;
        while (c < funs[f].nclauses) {
            collect_calls(funs[f].body[c], f);
            c = c + 1;
        }
        f = f + 1;
    }
}

/* The lowest set bit of a non-empty mask; every function reaches itself, so the mask is never 0. */
static int lowest_member(unsigned mask)
{
    int i = 0;
    while (!(mask & (1u << i))) {
        i = i + 1;
    }
    return i;
}

/* The condensation, from the transitive closure: v and w share an SCC when each reaches the
 * other. An SCC's rank is one past the highest rank of the SCCs it calls. */
static void build_sccs(void)
{
    static unsigned reach[MAX_FUNS];
    int i = 0;
    int j = 0;
    while (i < nfuns) {
        unsigned row = 1u << i;
        j = 0;
        while (j < nfuns) {
            if (edges[i][j]) {
                row = row | (1u << j);
            }
            j = j + 1;
        }
        reach[i] = row;
        i = i + 1;
    }
    j = 0;
    while (j < nfuns) {
        i = 0;
        while (i < nfuns) {
            if (reach[i] & (1u << j)) {
                reach[i] = reach[i] | reach[j];
            }
            i = i + 1;
        }
        j = j + 1;
    }
    i = 0;
    while (i < nfuns) {
        unsigned same = 0;
        j = 0;
        while (j < nfuns) {
            if ((reach[i] & (1u << j)) && (reach[j] & (1u << i))) {
                same = same | (1u << j);
            }
            j = j + 1;
        }
        scc_of[i] = lowest_member(same);
        scc_rank[i] = 0;
        i = i + 1;
    }
    i = 0;
    while (i < nfuns) {
        int pass = 0;
        while (pass < nfuns) {
            j = 0;
            while (j < nfuns) {
                if (edges[i][j] && scc_of[i] != scc_of[j]) {
                    if (scc_rank[scc_of[i]] < scc_rank[scc_of[j]] + 1) {
                        scc_rank[scc_of[i]] = scc_rank[scc_of[j]] + 1;
                    }
                }
                j = j + 1;
            }
            pass = pass + 1;
        }
        i = i + 1;
    }
    scc_count = 0;
    i = 0;
    while (i < nfuns) {
        if (scc_rank[i] >= scc_count) {
            scc_count = scc_rank[i] + 1;
        }
        i = i + 1;
    }
    i = 0;
    while (i < nfuns) {
        int r = scc_rank[i];
        scc_members[r][scc_size[r]] = i;
        scc_size[r] = scc_size[r] + 1;
        i = i + 1;
    }
}

static void stage_callgraph(void)
{
    int f = 0;
    DUMP("== stage_callgraph ==\n");
    DUMP("edges:");
    while (f < nfuns) {
        int g = 0;
        while (g < nfuns) {
            if (edges[f][g]) {
                DUMP(" %s->%s", funs[f].name, funs[g].name);
            }
            g = g + 1;
        }
        f = f + 1;
    }
    DUMP("\nSCCs in solve order (callees before callers):\n");
    {
        int r = 0;
        while (r < scc_count) {
            int i = 0;
            DUMP("  scc %d:", r);
            while (i < nfuns) {
                if (scc_rank[i] == r) {
                    DUMP(" %s/%d", funs[i].name, funs[i].arity);
                }
                i = i + 1;
            }
            DUMP("\n");
            r = r + 1;
        }
    }
}

/* ---------------------------------------------------------------- typing walk and constraints */

typedef struct {
    Type dom[MAX_PAT];
    Type range;
} FType;

static FType table[MAX_FUNS]; /* the current success typing of every function */

typedef struct {
    Type env[MAX_VARS];
    Type req[MAX_PAT]; /* what the clause demands of each parameter */
    int funid;
    int clause;
    int trace;
    int collect;
    int budget; /* case clauses solved this round; a small budget is the widening step */
} Ctx;

typedef struct {
    int callee; /* -1 for the builtin print */
    const char *name;
    int arity;
    int pos;
    Type arg;
} CallSite;

static CallSite sites[MAX_CALLS];
static int nsites;

static Type texpr(Node *e, Ctx *cx);

static Type list_type(void) { return T_NIL | T_CONS; }

static Type pat_type(Node *p)
{
    if (p->kind == E_VAR) {
        return T_ANY;
    } else if (p->kind == E_ATOM) {
        return T_ATOM;
    } else if (p->kind == E_NIL) {
        return T_NIL;
    } else {
        return T_CONS;
    }
}

/* Bind what a pattern binds when its scrutinee has the given type. */
static void pat_bind(Node *p, Type scrut, Type *env)
{
    if (p->kind == E_VAR) {
        env[p->ival] = scrut;
    } else if (p->kind == E_CONS) {
        env[p->ch[0]->ival] = T_ANY;
        env[p->ch[1]->ival] = list_type();
    }
}

static int param_index(int funid, int clause, int varid)
{
    int p = 0;
    while (p < funs[funid].arity) {
        if (funs[funid].pvar[clause][p] == varid) {
            return p;
        }
        p = p + 1;
    }
    return -1;
}

static int indent_now;
static void trace_prefix(void)
{
    int i = 0;
    while (i < indent_now) {
        DUMP("  ");
        i = i + 1;
    }
}

/* Record that an operand of type t must be an integer; a parameter operand narrows its domain. */
static void require_int(Node *operand, Type t, Ctx *cx, const char *why)
{
    int p = operand->kind == E_VAR ? param_index(cx->funid, cx->clause, operand->ival) : -1;
    if (p >= 0) {
        cx->req[p] = cx->req[p] & (t & T_INT);
    }
    if (cx->trace) {
        trace_prefix();
        DUMP("constraint: ");
        print_expr(operand, 0);
        DUMP(" :: sub integer()   [%s, operand has type ", why);
        print_type(t);
        DUMP("]\n");
    }
}

/* What a call to callee demands of one argument of type t: the argument type met with the
 * callee's domain. An unsolved callee (none()) demands nothing yet. */
static Type demand(int callee, int pos, Type t)
{
    Type dom = table[callee].dom[pos];
    return dom == T_NONE ? T_ANY : (t & dom);
}

static Type texpr(Node *e, Ctx *cx)
{
    if (e->kind == E_VAR) {
        return cx->env[e->ival];
    } else if (e->kind == E_ATOM) {
        return T_ATOM;
    } else if (e->kind == E_INT) {
        return T_INT;
    } else if (e->kind == E_NIL) {
        return T_NIL;
    } else if (e->kind == E_CONS) {
        (void)texpr(e->ch[0], cx);
        (void)texpr(e->ch[1], cx);
        return T_CONS;
    } else if (e->kind == E_ARITH) {
        static const char *why[3] = { "arith +", "arith -", "arith *" };
        Type a = texpr(e->ch[0], cx);
        Type b = texpr(e->ch[1], cx);
        require_int(e->ch[0], a, cx, why[e->ival]);
        require_int(e->ch[1], b, cx, why[e->ival]);
        return T_INT;
    } else if (e->kind == E_CMP) {
        Type a = texpr(e->ch[0], cx);
        Type b = texpr(e->ch[1], cx);
        require_int(e->ch[0], a, cx, "comparison <");
        require_int(e->ch[1], b, cx, "comparison <");
        return T_ATOM;
    } else if (e->kind == E_LET) {
        Type val = texpr(e->ch[0], cx);
        cx->env[e->ival] = val;
        return texpr(e->ch[1], cx);
    } else if (e->kind == E_CALL) {
        int callee = call_target(e->ival);
        Node *arg[2];
        Type type[2];
        int nargs = e->ch[1] != NULL ? 2 : 1;
        int a = 0;
        arg[0] = e->ch[0];
        arg[1] = e->ch[1];
        type[0] = texpr(arg[0], cx);
        type[1] = nargs == 2 ? texpr(arg[1], cx) : T_NONE;
        while (a < nargs) {
            Node *operand = arg[a];
            int p = operand->kind == E_VAR ? param_index(cx->funid, cx->clause, operand->ival) : -1;
            Type need;
            if (callee >= 0) {
                need = demand(callee, a, type[a]);
                if (p >= 0) {
                    cx->req[p] = cx->req[p] & need;
                }
            } else {
                need = T_ANY;
            }
            if (cx->trace) {
                trace_prefix();
                DUMP("constraint: call %s/%d argument %d :: sub domain(%s/%d)[%d]", atom_names[e->ival], nargs,
                     a + 1, atom_names[e->ival], nargs, a + 1);
                DUMP("   [argument has type ");
                print_type(type[a]);
                DUMP(", callee domain ");
                print_type(callee >= 0 ? table[callee].dom[a] : T_ANY);
                DUMP("]\n");
            }
            if (cx->collect) {
                CallSite *s = &sites[nsites++];
                s->callee = callee;
                s->name = atom_names[e->ival];
                s->arity = nargs;
                s->pos = a + 1;
                s->arg = type[a];
            }
            a = a + 1;
        }
        return callee >= 0 ? table[callee].range : T_ATOM;
    } else {
        Node *c = e->clauses;
        Type scrut = texpr(e->ch[0], cx);
        Type result = T_NONE;
        Type covers = T_NONE;
        int sp = e->ch[0]->kind == E_VAR ? param_index(cx->funid, cx->clause, e->ch[0]->ival) : -1;
        int ci = 0;
        if (cx->trace) {
            trace_prefix();
            DUMP("case on ");
            print_expr(e->ch[0], 0);
            DUMP(" :: ");
            print_type(scrut);
            DUMP("\n");
        }
        while (c != NULL) {
            if (ci < cx->budget) {
                Type narrow = scrut & pat_type(c->pat);
                Type body;
                Type saved[MAX_VARS];
                int i = 0;
                while (i < nvars) {
                    saved[i] = cx->env[i];
                    i = i + 1;
                }
                pat_bind(c->pat, narrow, cx->env);
                covers = covers | pat_type(c->pat);
                if (cx->trace) {
                    trace_prefix();
                    DUMP("constraint: case argument :: pattern ");
                    print_pat(c->pat);
                    DUMP(" narrows it to ");
                    print_type(narrow);
                    DUMP("\n");
                }
                body = texpr(c->ch[0], cx);
                result = result | body;
                i = 0;
                while (i < nvars) {
                    cx->env[i] = saved[i];
                    i = i + 1;
                }
            }
            ci = ci + 1;
            c = c->next;
        }
        if (sp >= 0) {
            cx->req[sp] = cx->req[sp] & covers;
        }
        return result;
    }
}

/* Start a clause: every variable is any(), every parameter domain is its pattern, narrowed by
 * whatever the body demands as the walk goes. */
static void enter_clause(Ctx *cx, int f, int c, int trace, int collect, int budget, const FType *view)
{
    int i = 0;
    int p = 0;
    while (i < nvars) {
        cx->env[i] = T_ANY;
        i = i + 1;
    }
    while (p < MAX_PAT) {
        cx->req[p] = T_ANY;
        p = p + 1;
    }
    cx->funid = f;
    cx->clause = c;
    cx->trace = trace;
    cx->collect = collect;
    cx->budget = budget;
    p = 0;
    while (p < funs[f].arity) {
        Type pt = pat_type(funs[f].pat[c][p]);
        Type start = pt;
        if (view != NULL) {
            Type cur = view[f].dom[p];
            if (cur != T_NONE) {
                start = cur & pt;
            }
        }
        pat_bind(funs[f].pat[c][p], start, cx->env);
        cx->req[p] = pt;
        p = p + 1;
    }
}

/* Walk one clause under the current table. dom[] gets the domain it demands of each parameter,
 * which is the pattern narrowed by the body, and the return is set to *range. */
static void clause_types(Fun *fn, int c, int budget, Type *dom, Type *range)
{
    Ctx cx;
    int i = 0;
    enter_clause(&cx, fn->id, c, 0, 0, budget, table);
    *range = texpr(fn->body[c], &cx);
    while (i < fn->arity) {
        dom[i] = cx.req[i];
        i = i + 1;
    }
}

static void stage_constraints(void)
{
    int f = 0;
    DUMP("== stage_constraints ==\n");
    while (f < nfuns) {
        int c = 0;
        Fun *fn = &funs[f];
        while (c < fn->nclauses) {
            Ctx cx;
            Type range;
            int p = 0;
            enter_clause(&cx, f, c, 1, 0, MAX_CLAUSES, NULL);
            indent_now = 2;
            DUMP("function %s/%d clause %d\n", fn->name, fn->arity, c + 1);
            while (p < fn->arity) {
                DUMP("  parameter ");
                print_pat(fn->pat[c][p]);
                DUMP(" :: sub ");
                print_type(pat_type(fn->pat[c][p]));
                DUMP("   [pattern]\n");
                p = p + 1;
            }
            range = texpr(fn->body[c], &cx);
            DUMP("  clause type: fun(");
            p = 0;
            while (p < fn->arity) {
                if (p > 0) {
                    DUMP(", ");
                }
                print_type(cx.req[p]);
                p = p + 1;
            }
            DUMP(") -> ");
            print_type(range);
            DUMP("\n");
            c = c + 1;
        }
        f = f + 1;
    }
}

/* ---------------------------------------------------------------- solving each SCC */

static void print_fun_type(int f)
{
    int p = 0;
    DUMP("%s/%d :: fun(", funs[f].name, funs[f].arity);
    while (p < funs[f].arity) {
        if (p > 0) {
            DUMP(", ");
        }
        print_type(table[f].dom[p]);
        p = p + 1;
    }
    DUMP(") -> ");
    print_type(table[f].range);
}

static void stage_solve(void)
{
    static FType next[MAX_FUNS];
    int id = 0;
    DUMP("== stage_solve ==\n");
    while (id < scc_count) {
        int round = 0;
        int done = 0;
        int i = 0;
        while (i < scc_size[id]) {
            int f = scc_members[id][i];
            int p = 0;
            while (p < funs[f].arity) {
                table[f].dom[p] = T_NONE;
                p = p + 1;
            }
            table[f].range = T_NONE;
            i = i + 1;
        }
        DUMP("scc %d:", id);
        i = 0;
        while (i < scc_size[id]) {
            int f = scc_members[id][i];
            DUMP(" %s/%d", funs[f].name, funs[f].arity);
            i = i + 1;
        }
        DUMP("\n");
        while (!done) {
            int changed = 0;
            round = round + 1;
            i = 0;
            while (i < nfuns) {
                next[i] = table[i];
                i = i + 1;
            }
            i = 0;
            while (i < scc_size[id]) {
                int f = scc_members[id][i];
                Fun *fn = &funs[f];
                Type ndom[MAX_PAT];
                Type nrange = T_NONE;
                int c = 0;
                int p = 0;
                while (p < MAX_PAT) {
                    ndom[p] = T_NONE;
                    p = p + 1;
                }
                while (c < fn->nclauses) {
                    if (c < round) {
                        Type dom[MAX_PAT];
                        Type r = T_NONE;
                        clause_types(fn, c, round, dom, &r);
                        p = 0;
                        while (p < fn->arity) {
                            ndom[p] = ndom[p] | dom[p];
                            p = p + 1;
                        }
                        nrange = nrange | r;
                    }
                    c = c + 1;
                }
                p = 0;
                while (p < fn->arity) {
                    if (ndom[p] != table[f].dom[p]) {
                        changed = 1;
                    }
                    next[f].dom[p] = ndom[p];
                    p = p + 1;
                }
                if (nrange != table[f].range) {
                    changed = 1;
                }
                next[f].range = nrange;
                i = i + 1;
            }
            DUMP("  round %d\n", round);
            i = 0;
            while (i < scc_size[id]) {
                int f = scc_members[id][i];
                int p = 0;
                DUMP("    ");
                print_fun_type(f);
                DUMP("\n");
                while (p < funs[f].arity) {
                    if (table[f].dom[p] != next[f].dom[p]) {
                        DUMP("      parameter %d: ", p + 1);
                        print_type(table[f].dom[p]);
                        DUMP(" -> ");
                        print_type(next[f].dom[p]);
                        DUMP("  [union over clauses]\n");
                    }
                    p = p + 1;
                }
                if (table[f].range != next[f].range) {
                    DUMP("      range: ");
                    print_type(table[f].range);
                    DUMP(" -> ");
                    print_type(next[f].range);
                    DUMP("  [union over clauses]\n");
                }
                i = i + 1;
            }
            i = 0;
            while (i < nfuns) {
                table[i] = next[i];
                i = i + 1;
            }
            if (!changed) {
                DUMP("  fixpoint reached in round %d\n", round);
                done = 1;
            }
        }
        id = id + 1;
    }
    DUMP("final success typings:\n");
    {
        int f = 0;
        while (f < nfuns) {
            DUMP("  ");
            print_fun_type(f);
            DUMP("\n");
            f = f + 1;
        }
    }
}

/* ---------------------------------------------------------------- warnings */

static void stage_warn(void)
{
    int f = 0;
    DUMP("== stage_warn ==\n");
    while (f < nfuns) {
        int c = 0;
        while (c < funs[f].nclauses) {
            Ctx cx;
            enter_clause(&cx, f, c, 0, 1, MAX_CLAUSES, table);
            (void)texpr(funs[f].body[c], &cx);
            c = c + 1;
        }
        f = f + 1;
    }
    {
        int s = 0;
        int warned = 0;
        while (s < nsites) {
            CallSite *cs = &sites[s];
            Type dom = cs->callee >= 0 ? table[cs->callee].dom[cs->pos - 1] : T_ANY;
            Type inf = cs->arg & dom;
            if (inf == T_NONE) {
                DUMP("  warning: call to %s/%d with argument %d of type ", cs->name, cs->arity, cs->pos);
                print_type(cs->arg);
                DUMP("\n    %s/%d accepts argument %d of type ", cs->name, cs->arity, cs->pos);
                print_type(dom);
                DUMP("\n    the two types are disjoint, so this call can never succeed\n");
                warned = warned + 1;
            } else {
                DUMP("  call to %s/%d argument %d: ", cs->name, cs->arity, cs->pos);
                print_type(cs->arg);
                DUMP(" & ");
                print_type(dom);
                DUMP(" = ");
                print_type(inf);
                DUMP("\n");
            }
            s = s + 1;
        }
        DUMP("warnings: %d\n", warned);
    }
}

/* ---------------------------------------------------------------- running the program */

enum { V_INT, V_ATOM, V_NIL, V_CONS };

typedef struct Value Value;
struct Value {
    int kind;
    int ival; /* integer value or atom id */
    Value *a;
    Value *b;
};

static Value heap[HEAP_CELLS];
static int nheap;

static Value *vint(int n)
{
    Value *v = &heap[nheap++];
    v->kind = V_INT;
    v->ival = n;
    return v;
}

static Value *vatom(int id)
{
    Value *v = &heap[nheap++];
    v->kind = V_ATOM;
    v->ival = id;
    return v;
}

static Value *vnil(void)
{
    Value *v = &heap[nheap++];
    v->kind = V_NIL;
    return v;
}

static Value *vcons(Value *a, Value *b)
{
    Value *v = &heap[nheap++];
    v->kind = V_CONS;
    v->a = a;
    v->b = b;
    return v;
}

static Value *run(Node *e, Value *env[]);

/* Match a pattern. A cons pattern binds its variable head and recurses on its variable or nil
 * tail, which is the whole pattern grammar. */
static int match(Node *pat, Value *val, Value *env[])
{
    if (pat->kind == E_VAR) {
        env[pat->ival] = val;
        return 1;
    } else if (pat->kind == E_ATOM) {
        return val->kind == V_ATOM && val->ival == pat->ival;
    } else if (pat->kind == E_NIL) {
        return val->kind == V_NIL;
    } else {
        if (val->kind != V_CONS) {
            return 0;
        }
        env[pat->ch[0]->ival] = val->a;
        return match(pat->ch[1], val->b, env);
    }
}

static Value *run_call(Node *e, Value *env[])
{
    int callee = call_target(e->ival);
    Value *arg[2];
    arg[0] = run(e->ch[0], env);
    arg[1] = e->ch[1] != NULL ? run(e->ch[1], env) : NULL;
    if (callee < 0) {
        if (arg[0]->kind == V_INT) {
            printf("%d\n", arg[0]->ival);
        } else {
            printf("%s\n", atom_names[arg[0]->ival]);
        }
        return vatom(atom("ok"));
    }
    {
        Fun *fn = &funs[callee];
        int c = 0;
        while (c < fn->nclauses) {
            Value *local[MAX_VARS];
            int i = 0;
            int ok = 1;
            int p = 0;
            while (i < nvars) {
                local[i] = env[i];
                i = i + 1;
            }
            while (ok && p < fn->arity) {
                ok = match(fn->pat[c][p], arg[p], local);
                p = p + 1;
            }
            if (ok) {
                return run(fn->body[c], local);
            }
            c = c + 1;
        }
    }
    return vnil();
}

static Value *run(Node *e, Value *env[])
{
    if (e->kind == E_VAR) {
        return env[e->ival];
    } else if (e->kind == E_ATOM) {
        return vatom(e->ival);
    } else if (e->kind == E_INT) {
        return vint(e->ival);
    } else if (e->kind == E_NIL) {
        return vnil();
    } else if (e->kind == E_CONS) {
        Value *hd = run(e->ch[0], env);
        Value *tl = run(e->ch[1], env);
        return vcons(hd, tl);
    } else if (e->kind == E_ARITH) {
        Value *a = run(e->ch[0], env);
        Value *b = run(e->ch[1], env);
        if (e->ival == OP_ADD) {
            return vint(a->ival + b->ival);
        } else if (e->ival == OP_SUB) {
            return vint(a->ival - b->ival);
        }
        return vint(a->ival * b->ival);
    } else if (e->kind == E_CMP) {
        Value *a = run(e->ch[0], env);
        Value *b = run(e->ch[1], env);
        return vatom(atom(a->ival < b->ival ? "true" : "false"));
    } else if (e->kind == E_LET) {
        Value *val = run(e->ch[0], env);
        env[e->ival] = val;
        return run(e->ch[1], env);
    } else if (e->kind == E_CALL) {
        return run_call(e, env);
    } else {
        Value *scrut = run(e->ch[0], env);
        Node *c = e->clauses;
        while (c != NULL) {
            Value *local[MAX_VARS];
            int i = 0;
            while (i < nvars) {
                local[i] = env[i];
                i = i + 1;
            }
            if (match(c->pat, scrut, local)) {
                return run(c->ch[0], local);
            }
            c = c->next;
        }
        return vnil();
    }
}

static void stage_run(void)
{
    Value *env[MAX_VARS];
    int i = 0;
    while (i < MAX_VARS) {
        env[i] = NULL;
        i = i + 1;
    }
    DUMP("== stage_run ==\n");
    (void)run(funs[main_fun].body[0], env);
}

/* ---------------------------------------------------------------- entry point */

int main(int argc, char **argv)
{
    if (argc < 2) {
        return 2;
    }
    if (!known_example(argv[1])) {
        return 2;
    }
    build_program(argv[1]);
    build_callgraph();
    build_sccs();
    stage_core();
    stage_callgraph();
    stage_constraints();
    stage_solve();
    stage_warn();
    stage_run();
    return 0;
}
