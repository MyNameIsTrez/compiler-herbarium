/*
 * sbcl: the constraint propagation of SBCL, cut down to one C file.
 *
 * SBCL does not type every value from its syntax. It builds IR1, a graph of blocks, nodes, lvars
 * and lambda-vars, and then runs a global flow analysis whose dataflow fact is a *set of
 * constraints* rather than a type per variable. A constraint says something relational and local,
 * such as "this variable is less than 10" or "this variable is eql to 3", and it is attached to a
 * variable. The state flowing along an edge is the set of constraints that hold on that edge, and
 * the join of two paths is the *intersection* of their sets: only the facts true on every path
 * survive. That is the difference from an ordinary type lattice: two paths that know unrelated
 * things about a variable keep neither fact, and a variable that is 1 on one path and 2 on the
 * other ends up with a synthesised type that covers both, not with a union of type states.
 *
 * The pieces, from src/compiler/constraint.lisp:
 *   - a constraint is (kind x y not-p), where kind is one of TYPEP, <, >, =, EQL, x is the
 *     variable, y is a type, a constant or another variable, and not-p flips the sense. The
 *     complement of every test is added to the other arm, so `if (< i 10)` gives `(< i 10)` to
 *     the consequent and `(not (< i 10))` to the alternative. This entry keeps TYPEP, <, > and
 *     EQL, the last only against a constant.
 *   - constraints are hash-consed, so equal constraints are the same object and a set of them is
 *     a bit vector. Set union is "and", intersection is "on every path".
 *   - a block's IN is the intersection of the OUT sets of its predecessors, with one exception:
 *     for a variable that not every predecessor constrains, the fact would be lost, so
 *     join-type-constraints derives a TYPEP constraint from the union of the types each
 *     predecessor implies and adds that to IN.
 *   - a block whose first node is the bind of a local function has no ordinary predecessors: its
 *     IN is the intersection of the constraint sets of the call sites of that function.
 *   - blocks are visited in Tarjan SCC order of the constraint flow graph, and each SCC is
 *     iterated to a fixpoint, so a back edge through a recursive local call reaches its head.
 *   - at the end, type-from-constraints derives one type per variable, an EQL constraint rewrites
 *     the ref into a constant leaf, a numeric type is widened out to a nearby threshold when it is
 *     narrowed again in a later round, and a cast or a test that the derived type proves is
 *     deleted.
 *
 * Not here: the Lisp front end, the type checker, IR1 optimisers, multiple values and the back
 * end. Every example is a small IR1 graph written out by hand next to the Lua program that prints
 * the same thing, and the program is interpreted at the end instead of compiled.
 *
 * Usage: ./a.out <example> [code.bin]
 *   Prints the program's output on stdout and the program after each stage on stderr. The program
 *   is interpreted, so the code.bin argument is ignored.
 *
 * Stages:
 *   stage_ir1          the IR1 graph: functions, blocks, lvars, calls, tests, casts, one local
 *                      function called from two sites
 *   stage_constraints  the constraints each block generates, with a not flag on every one
 *   stage_propagate    Tarjan SCC order, a fixpoint per SCC, IN as the intersection of the
 *                      predecessors' OUT sets, a local function's IN as the intersection of its
 *                      call sites, and the typep synthesis that puts back a fact the intersection
 *                      dropped
 *   stage_derive       the type derived for every lvar, widening, an eql constraint turned into a
 *                      constant, the casts and tests that became redundant, the dead blocks
 *   stage_run          interpret the result, with the counter of generated constraints, the blocks
 *                      that moved in the last round, and the checks deleted
 */

#define _DEFAULT_SOURCE

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The type algebra. It is deliberately small: a set of integer intervals, so a single interval is
 * a range, a single point is a member type, the empty set is bottom and the whole line is any.
 * A finished type holds at most MAXIV pieces; an operation may build more before it is
 * normalized, so the arrays have room for twice that. SBCL's CTYPE is a full type system; see
 * FIDELITY.md for what that costs. */
#define MAXIV 4

typedef struct {
    int n;
    long lo[2 * MAXIV];
    long hi[2 * MAXIV];
} Type;

static Type ty_make(long lo, long hi)
{
    Type t;
    memset(&t, 0, sizeof t);
    t.n = 1;
    t.lo[0] = lo;
    t.hi[0] = hi;
    return t;
}

static Type ty_empty(void)
{
    Type t;
    memset(&t, 0, sizeof t);
    return t;
}

static Type ty_any(void)
{
    return ty_make(LONG_MIN, LONG_MAX);
}

static Type ty_const(long v)
{
    return ty_make(v, v);
}

static int ty_is_empty(Type t)
{
    return t.n == 0;
}

static int ty_is_any(Type t)
{
    return t.n == 1 && t.lo[0] == LONG_MIN && t.hi[0] == LONG_MAX;
}


/* The bounds below assume a non-empty type: every caller checks TY-IS-EMPTY first. */
static long ty_minv(Type t)
{
    return t.lo[0];
}

static long ty_maxv(Type t)
{
    return t.hi[t.n - 1];
}


/* Sort N intervals, drop the empty ones, fold the ones that touch or overlap, and keep the whole
 * line when the result needs more than MAXIV pieces. That last case loses the fact, but it keeps
 * the type finite and sound. */
static Type ty_canon(int n, const long *lo, const long *hi)
{
    Type t;
    int i;
    int j;
    int m;
    memset(&t, 0, sizeof t);
    for (i = 0; i < n; i++) {
        long l = lo[i];
        long h = hi[i];
        for (j = t.n; j > 0 && t.lo[j - 1] > l; j--) {
            t.lo[j] = t.lo[j - 1];
            t.hi[j] = t.hi[j - 1];
        }
        t.lo[j] = l;
        t.hi[j] = h;
        t.n++;
    }
    if (t.n == 0) {
        return t;
    }
    m = 0;
    for (i = 1; i < t.n; i++) {
        if (t.lo[i] <= t.hi[m] + 1) {
            if (t.hi[i] > t.hi[m]) {
                t.hi[m] = t.hi[i];
            }
        } else {
            m++;
            t.lo[m] = t.lo[i];
            t.hi[m] = t.hi[i];
        }
    }
    t.n = m + 1;
    if (t.n > MAXIV) {
        return ty_any();
    }
    return t;
}

/* The union of two types: every interval of both, normalized. */
static Type ty_union(Type a, Type b)
{
    long lo[2 * MAXIV];
    long hi[2 * MAXIV];
    int i;
    for (i = 0; i < a.n; i++) {
        lo[i] = a.lo[i];
        hi[i] = a.hi[i];
    }
    for (i = 0; i < b.n; i++) {
        lo[a.n + i] = b.lo[i];
        hi[a.n + i] = b.hi[i];
    }
    return ty_canon(a.n + b.n, lo, hi);
}

static Type ty_intersect(Type a, Type b)
{
    Type r;
    int i = 0;
    int j = 0;
    memset(&r, 0, sizeof r);
    while (i < a.n && j < b.n) {
        long lo = a.lo[i] > b.lo[j] ? a.lo[i] : b.lo[j];
        long hi = a.hi[i] < b.hi[j] ? a.hi[i] : b.hi[j];
        if (lo <= hi) {
            r.lo[r.n] = lo;
            r.hi[r.n] = hi;
            r.n++;
        }
        if (a.hi[i] < b.hi[j]) {
            i++;
        } else {
            j++;
        }
    }
    return r;
}

/* a minus b */
static Type ty_sub(Type a, Type b)
{
    Type r = a;
    int k;
    for (k = 0; k < b.n; k++) {
        long lo[2 * MAXIV];
        long hi[2 * MAXIV];
        int n = 0;
        int i;
        for (i = 0; i < r.n; i++) {
            if (r.hi[i] < b.lo[k] || r.lo[i] > b.hi[k]) {
                lo[n] = r.lo[i];
                hi[n] = r.hi[i];
                n++;
                continue;
            }
            if (r.lo[i] < b.lo[k]) {
                lo[n] = r.lo[i];
                hi[n] = b.lo[k] - 1;
                n++;
            }
            if (r.hi[i] > b.hi[k]) {
                lo[n] = b.hi[k] + 1;
                hi[n] = r.hi[i];
                n++;
            }
        }
        r = ty_canon(n, lo, hi);
    }
    return r;
}

/* Is every point of a in b? */
static int ty_subset(Type a, Type b)
{
    Type d = ty_sub(a, b);
    return d.n == 0;
}

static int ty_equal(Type a, Type b)
{
    Type d1;
    Type d2;
    if (a.n != b.n) {
        return 0;
    }
    d1 = ty_sub(a, b);
    d2 = ty_sub(b, a);
    return d1.n == 0 && d2.n == 0;
}

/* Print a non-empty type; every caller filters out the empty one first. */
static void ty_print(FILE *f, Type t)
{
    int i;
    if (ty_is_any(t)) {
        fputs("any", f);
        return;
    }
    for (i = 0; i < t.n; i++) {
        if (i > 0) {
            fputc('|', f);
        }
        if (t.lo[i] == t.hi[i]) {
            fprintf(f, "{%ld}", t.lo[i]);
        } else if (t.lo[i] == LONG_MIN) {
            fprintf(f, "(-inf,%ld]", t.hi[i]);
        } else if (t.hi[i] == LONG_MAX) {
            fprintf(f, "[%ld,inf)", t.lo[i]);
        } else {
            fprintf(f, "[%ld,%ld]", t.lo[i], t.hi[i]);
        }
    }
}

/* ---------------------------------------------------------------------------------------- */
/* Constraints and constraint sets                                                          */
/* ---------------------------------------------------------------------------------------- */

enum { C_TYPEP, C_LT, C_GT, C_EQL, NCONKIND };

typedef struct {
    int kind;
    int var;
    int notp;
    Type ty;    /* the type y of a typep, <, > or = constraint */
    long cval;  /* the constant of an eql constraint */
} Con;

#define MAXCON 192
#define CW ((MAXCON + 63) / 64)

typedef struct {
    uint64_t w[CW];
} CSet;

static Con cons[MAXCON];
static int ncons;

static const char *const kind_names[NCONKIND] = {"typep", "<", ">", "eql"};

static void lv_fmt(char *buf, size_t n, int v);

static void cs_clear(CSet *s)
{
    memset(s->w, 0, sizeof s->w);
}

static void cs_add(CSet *s, int c)
{
    s->w[c / 64] |= (uint64_t)1 << (c % 64);
}

static int cs_has(const CSet *s, int c)
{
    return (int)((s->w[c / 64] >> (c % 64)) & 1);
}

/* Drop every constraint on one variable, as a call site inherits nothing about the callee's
 * parameters from the caller: the argument's own type is what describes them. */
static void cs_clear_var(CSet *s, int var)
{
    int i;
    for (i = 0; i < ncons; i++) {
        if (cons[i].var == var) {
            s->w[i / 64] &= ~((uint64_t)1 << (i % 64));
        }
    }
}

static int cs_equal(const CSet *a, const CSet *b)
{
    int i;
    for (i = 0; i < CW; i++) {
        if (a->w[i] != b->w[i]) {
            return 0;
        }
    }
    return 1;
}

static void cs_union(CSet *a, const CSet *b)
{
    int i;
    for (i = 0; i < CW; i++) {
        a->w[i] |= b->w[i];
    }
}

static void cs_intersect(CSet *a, const CSet *b)
{
    int i;
    for (i = 0; i < CW; i++) {
        a->w[i] &= b->w[i];
    }
}


static void con_print(FILE *f, int c)
{
    const Con *k = &cons[c];
    fprintf(f, "c%d: (", c);
    if (k->notp) {
        fputs("not ", f);
    }
    {
        char nm[48];
        lv_fmt(nm, sizeof nm, k->var);
        fprintf(f, "%s %s", kind_names[k->kind], nm);
    }
    if (k->kind == C_EQL) {
        fprintf(f, " %ld", k->cval);
    } else {
        fputc(' ', f);
        ty_print(f, k->ty);
    }
    fputc(')', f);
}

static void cs_print(FILE *f, const CSet *s)
{
    int i;
    int first = 1;
    fputc('{', f);
    for (i = 0; i < ncons; i++) {
        if (!cs_has(s, i)) {
            continue;
        }
        if (!first) {
            fputs(", ", f);
        }
        first = 0;
        fprintf(f, "c%d", i);
    }
    fputc('}', f);
}

/* Constraints are hash consed: two equal constraints are one object, as FIND-CONSTRAINT makes
 * them in the real file, so a set is a bit vector over constraint numbers. */
static int con_add(int kind, int var, int notp, Type ty, long cval)
{
    int i;
    for (i = 0; i < ncons; i++) {
        if (cons[i].kind != kind || cons[i].var != var || cons[i].notp != notp) {
            continue;
        }
        if (kind == C_EQL) {
            if (cons[i].cval == cval) {
                return i;
            }
        } else if (ty_equal(cons[i].ty, ty)) {
            return i;
        }
    }
    if (ncons == MAXCON) { /* GCOVR_EXCL_BR_LINE: no example comes near MAXCON */
        fputs("too many constraints\n", stderr); /* GCOVR_EXCL_LINE */
        exit(1); /* GCOVR_EXCL_LINE: a bigger program is out of scope for this entry */
    }
    cons[ncons].kind = kind;
    cons[ncons].var = var;
    cons[ncons].notp = notp;
    cons[ncons].ty = ty;
    cons[ncons].cval = cval;
    return ncons++;
}

/* ---------------------------------------------------------------------------------------- */
/* IR1: functions, blocks, nodes, lvars and lambda-vars                                     */
/* ---------------------------------------------------------------------------------------- */

#define MAXFUN 8
#define MAXBLK 48
#define MAXLV 160
#define MAXNODE 320
#define MAXNODES 24
#define MAXARGS 2

enum { N_CONST, N_BINOP, N_CMP, N_TYPEP, N_CAST, N_CALL, N_PRINT_INT, N_PRINT_STR, N_IF, N_JUMP, N_RETURN };
enum { OP_ADD, OP_SUB, OP_MUL };
enum { CMP_LT, CMP_EQL };

static const char *const op_names[3] = {"+", "-", "*"};
static const char *const cmp_names[2] = {"<", "eql"};

typedef struct {
    int kind;
    int lvar;
    int a;
    int b;
    int op;
    long val;
    const char *str;
    int fun;
    int nargs;
    int args[MAXARGS];
    Type ty;
    int then_b;
    int else_b;
    int target;
    int dead;
    int resolved;
    CSet callsite; /* the constraint set a local call passes to its callee */
} Node;

typedef struct {
    const char *label;
    int fun;
    int nodes[MAXNODES];
    int nnodes;
    CSet in;
    CSet out;
    CSet then_set;
    CSet else_set;
    CSet gen;
    int computed;
    int dead;
    long rew[MAXLV];
    unsigned char rewhas[MAXLV];
} Block;

typedef struct {
    const char *name;
    int nparams;
    int params[MAXARGS];
    Type pty[MAXARGS];
    int entry;
    int nblk;
} Fun;

static Node nodes[MAXNODE];
static Block blocks[MAXBLK];
static Fun funs[MAXFUN];
static const char *lvname[MAXLV];
static int nnodes;
static int nblocks;
static int nfuns;
static int nlv;

static void ir_reset(void)
{
    nnodes = 0;
    nblocks = 0;
    nfuns = 0;
    nlv = 0;
    ncons = 0;
}

static int lv_new(const char *name)
{
    lvname[nlv] = name;
    return nlv++;
}

static char blk_labels[MAXBLK][48];

static int blk_new(int f, const char *label)
{
    int b = nblocks++;
    memset(&blocks[b], 0, sizeof blocks[b]);
    snprintf(blk_labels[b], sizeof blk_labels[b], "%s.%s", funs[f].name, label);
    blocks[b].label = blk_labels[b];
    blocks[b].fun = f;
    return b;
}

static int node_new(int b, int kind)
{
    int id = nnodes++;
    memset(&nodes[id], 0, sizeof nodes[id]);
    nodes[id].kind = kind;
    nodes[id].lvar = -1;
    nodes[id].a = -1;
    nodes[id].b = -1;
    blocks[b].nodes[blocks[b].nnodes++] = id;
    return id;
}

static int fun_new(const char *name)
{
    int f = nfuns++;
    memset(&funs[f], 0, sizeof funs[f]);
    funs[f].name = name;
    return f;
}

static void fun_param(int f, Type ty, const char *name)
{
    int i = funs[f].nparams++;
    funs[f].params[i] = lv_new(name);
    funs[f].pty[i] = ty;
}

static void fun_entry(int f, int b)
{
    funs[f].entry = b;
}

static int n_const(int b, long v)
{
    int id = node_new(b, N_CONST);
    nodes[id].lvar = lv_new("c");
    nodes[id].val = v;
    return nodes[id].lvar;
}

static int n_binop(int b, int op, int a, int bb)
{
    int id = node_new(b, N_BINOP);
    nodes[id].lvar = lv_new("v");
    nodes[id].op = op;
    nodes[id].a = a;
    nodes[id].b = bb;
    return nodes[id].lvar;
}

static int n_cmp(int b, int op, int a, int bb)
{
    int id = node_new(b, N_CMP);
    nodes[id].lvar = lv_new("t");
    nodes[id].op = op;
    nodes[id].a = a;
    nodes[id].b = bb;
    return nodes[id].lvar;
}

static int n_typep(int b, int a, Type ty)
{
    int id = node_new(b, N_TYPEP);
    nodes[id].lvar = lv_new("p");
    nodes[id].a = a;
    nodes[id].ty = ty;
    return nodes[id].lvar;
}

static int n_cast(int b, int a, Type ty)
{
    int id = node_new(b, N_CAST);
    nodes[id].lvar = lv_new("x");
    nodes[id].a = a;
    nodes[id].ty = ty;
    return nodes[id].lvar;
}

static int n_call(int b, int f, int nargs, int a, int bb)
{
    int id = node_new(b, N_CALL);
    nodes[id].lvar = lv_new("r");
    nodes[id].fun = f;
    nodes[id].nargs = nargs;
    nodes[id].args[0] = a;
    nodes[id].args[1] = bb;
    return nodes[id].lvar;
}

static void n_print_int(int b, int a)
{
    int id = node_new(b, N_PRINT_INT);
    nodes[id].a = a;
}

static void n_print_str(int b, const char *s)
{
    int id = node_new(b, N_PRINT_STR);
    nodes[id].str = s;
}

static void n_if(int b, int t, int then_b, int else_b)
{
    int id = node_new(b, N_IF);
    nodes[id].lvar = t;
    nodes[id].then_b = then_b;
    nodes[id].else_b = else_b;
}

static void n_jump(int b, int target)
{
    int id = node_new(b, N_JUMP);
    nodes[id].target = target;
}

static void n_return(int b, int a)
{
    int id = node_new(b, N_RETURN);
    nodes[id].a = a;
}

/* The node that produced an lvar. */
static int lv_node(int v)
{
    int i;
    int j;
    for (i = 0; i < nblocks; i++) {
        for (j = 0; j < blocks[i].nnodes; j++) {
            int id = blocks[i].nodes[j];
            if (nodes[id].lvar == v) {
                return id;
            }
        }
    }
    return -1;
}

static void lv_fmt(char *buf, size_t n, int v)
{
    snprintf(buf, n, "%%%s%d", lvname[v], v);
}

/* The type a definition node gives its lvar, which is the only type information the IR carries
 * besides the declared type of a parameter. Everything else starts at any. */
static Type node_declared_type(int id)
{
    const Node *n = &nodes[id];
    if (n->kind == N_CONST) {
        return ty_const(n->val);
    }
    if (n->kind == N_CAST) {
        return n->ty;
    }
    return ty_any();
}


static void node_print(FILE *f, int id)
{
    const Node *n = &nodes[id];
    char va[48];
    char vb[48];
    switch (n->kind) {
    case N_CONST:
        lv_fmt(va, sizeof va, n->lvar);
        fprintf(f, "      %s = const %ld\n", va, n->val);
        break;
    case N_BINOP:
        lv_fmt(va, sizeof va, n->lvar);
        lv_fmt(vb, sizeof vb, n->a);
        fprintf(f, "      %s = %s %s", va, op_names[n->op], vb);
        lv_fmt(vb, sizeof vb, n->b);
        fprintf(f, " %s\n", vb);
        break;
    case N_CMP:
        lv_fmt(va, sizeof va, n->lvar);
        lv_fmt(vb, sizeof vb, n->a);
        fprintf(f, "      %s = cmp %s ", va, cmp_names[n->op]);
        fprintf(f, "%s", vb);
        lv_fmt(vb, sizeof vb, n->b);
        fprintf(f, " %s\n", vb);
        break;
    case N_TYPEP:
        lv_fmt(va, sizeof va, n->lvar);
        lv_fmt(vb, sizeof vb, n->a);
        fprintf(f, "      %s = typep %s ", va, vb);
        ty_print(f, n->ty);
        fputc('\n', f);
        break;
    case N_CAST:
        lv_fmt(va, sizeof va, n->lvar);
        lv_fmt(vb, sizeof vb, n->a);
        fprintf(f, "      %s = cast ", va);
        ty_print(f, n->ty);
        fprintf(f, " %s\n", vb);
        break;
    case N_CALL:
        lv_fmt(va, sizeof va, n->lvar);
        fprintf(f, "      %s = call %s(", va, funs[n->fun].name);
        if (n->nargs > 0) {
            lv_fmt(vb, sizeof vb, n->args[0]);
            fprintf(f, "%s", vb);
        }
        if (n->nargs > 1) {
            lv_fmt(vb, sizeof vb, n->args[1]);
            fprintf(f, ", %s", vb);
        }
        fputs(")\n", f);
        break;
    case N_PRINT_INT:
        lv_fmt(va, sizeof va, n->a);
        fprintf(f, "      print_int %s\n", va);
        break;
    case N_PRINT_STR:
        fprintf(f, "      print_str \"%s\"\n", n->str);
        break;
    case N_IF:
        if (n->resolved) {
            fprintf(f, "      jump %s\n", blocks[n->target].label);
            break;
        }
        lv_fmt(va, sizeof va, n->lvar);
        fprintf(f, "      if %s then %s else %s\n", va, blocks[n->then_b].label,
                blocks[n->else_b].label);
        break;
    case N_JUMP:
        fprintf(f, "      jump %s\n", blocks[n->target].label);
        break;
    default:
        fputs("      return\n", f);
        break;
    }
}

static void ir_print(FILE *f, const char *title)
{
    int i;
    int j;
    fprintf(f, "== %s ==\n", title);
    for (i = 0; i < nfuns; i++) {
        fprintf(f, "function %s(", funs[i].name);
        for (j = 0; j < funs[i].nparams; j++) {
            char va[48];
            lv_fmt(va, sizeof va, funs[i].params[j]);
            if (j > 0) {
                fputs(", ", f);
            }
            fprintf(f, "%s: ", va);
            ty_print(f, funs[i].pty[j]);
        }
        fprintf(f, ") entry %s\n", blocks[funs[i].entry].label);
    }
    for (i = 0; i < nblocks; i++) {
        fprintf(f, "  block %s of %s\n", blocks[i].label, funs[blocks[i].fun].name);
        for (j = 0; j < blocks[i].nnodes; j++) {
            node_print(f, blocks[i].nodes[j]);
        }
    }
}

/* ---------------------------------------------------------------------------------------- */
/* Constraint generation: what a block and its tests add                                    */
/* ---------------------------------------------------------------------------------------- */

/* The declared type of an lvar: a constant is its singleton, a cast is the type it asserts,
 * everything else is any. This is the `initial-type` that TYPE-FROM-CONSTRAINTS starts from. */
static Type lv_type(int v)
{
    int f;
    int i;
    int id;
    for (f = 0; f < nfuns; f++) {
        for (i = 0; i < funs[f].nparams; i++) {
            if (funs[f].params[i] == v) {
                return funs[f].pty[i];
            }
        }
    }
    id = lv_node(v);
    return node_declared_type(id);
}

/* A declared type is usable unless it is any: an any argument or operand says nothing. */
static int type_usable(Type t)
{
    return !ty_is_any(t);
}

/* Type-from-constraints: intersect the initial type with what every constraint implies. */
static Type type_from_constraints(int var, const CSet *s, Type init)
{
    Type t = init;
    int i;
    for (i = 0; i < ncons; i++) {
        const Con *k;
        if (!cs_has(s, i)) {
            continue;
        }
        k = &cons[i];
        if (k->var != var) {
            continue;
        }
        switch (k->kind) {
        case C_TYPEP:
            if (k->notp) {
                t = ty_sub(t, k->ty);
            } else {
                t = ty_intersect(t, k->ty);
            }
            break;
        case C_LT:
            /* (< x y): x <= high(y) - 1, and its negation x >= low(y) */
            if (k->notp) {
                t = ty_intersect(t, ty_make(ty_minv(k->ty), LONG_MAX));
            } else {
                t = ty_intersect(t, ty_make(LONG_MIN, ty_maxv(k->ty) - 1));
            }
            break;
        case C_GT:
            if (k->notp) {
                t = ty_intersect(t, ty_make(LONG_MIN, ty_maxv(k->ty)));
            } else {
                t = ty_intersect(t, ty_make(ty_minv(k->ty) + 1, LONG_MAX));
            }
            break;
        default:
            if (k->notp) {
                t = ty_sub(t, ty_const(k->cval));
            } else {
                t = ty_intersect(t, ty_const(k->cval));
            }
            break;
        }
    }
    return t;
}

/* The constraint set a block generates by itself: a cast asserts the type of its input. */
static void block_gen(int b)
{
    int j;
    cs_clear(&blocks[b].gen);
    for (j = 0; j < blocks[b].nnodes; j++) {
        const Node *n = &nodes[blocks[b].nodes[j]];
        if (n->kind == N_CAST) {
            int c = con_add(C_TYPEP, n->a, 0, n->ty, 0);
            cs_add(&blocks[b].gen, c);
        }
    }
}

/* ---------------------------------------------------------------------------------------- */
/* The constraint flow graph and the propagation                                            */
/* ---------------------------------------------------------------------------------------- */

static int preds[MAXBLK][MAXBLK];
static int pred_call[MAXBLK][MAXBLK]; /* the call node, or -1 when the edge is control flow */
static int npreds[MAXBLK];

/* A function entry is reached only by calls to that function, never by a jump. */
static int is_call_entry(int b)
{
    return funs[blocks[b].fun].entry == b;
}

static void call_targets(int id, int *f, int *b)
{
    *f = nodes[id].fun;
    *b = funs[*f].entry;
}

/* The set a predecessor sends into a successor: a call site sends the constraints of the call,
 * an IF sends its consequent or alternative set, anything else sends OUT. */
static void succ_set(int p, int b, CSet *dst)
{
    int i;
    for (i = 0; i < npreds[b]; i++) {
        if (preds[b][i] == p && pred_call[b][i] >= 0) {
            *dst = nodes[pred_call[b][i]].callsite;
            return;
        }
    }
    {
        int last = blocks[p].nodes[blocks[p].nnodes - 1];
        if (nodes[last].kind == N_IF) {
            *dst = nodes[last].then_b == b ? blocks[p].then_set : blocks[p].else_set;
            return;
        }
    }
    *dst = blocks[p].out;
}

static void build_graph(void)
{
    int b;
    int p;
    for (b = 0; b < nblocks; b++) {
        npreds[b] = 0;
    }
    for (p = 0; p < nblocks; p++) {
        int j;
        for (j = 0; j < blocks[p].nnodes; j++) {
            int id = blocks[p].nodes[j];
            if (nodes[id].kind == N_IF) {
                int s = nodes[id].then_b;
                preds[s][npreds[s]] = p;
                pred_call[s][npreds[s]] = -1;
                npreds[s]++;
                s = nodes[id].else_b;
                preds[s][npreds[s]] = p;
                pred_call[s][npreds[s]] = -1;
                npreds[s]++;
            } else if (nodes[id].kind == N_JUMP) {
                int s = nodes[id].target;
                preds[s][npreds[s]] = p;
                pred_call[s][npreds[s]] = -1;
                npreds[s]++;
            } else if (nodes[id].kind == N_CALL) {
                int f;
                int s;
                call_targets(id, &f, &s);
                preds[s][npreds[s]] = p;
                pred_call[s][npreds[s]] = id;
                npreds[s]++;
            }
        }
    }
}

/* The constraints an IF test adds to its two arms. A comparison is always built as `x < y` or
 * `x eql y`, so the left operand is the variable the test narrows and the right one supplies the
 * bound. */
static void test_constraints(int b)
{
    CSet thenc;
    CSet elsec;
    int last = blocks[b].nodes[blocks[b].nnodes - 1];
    cs_clear(&thenc);
    cs_clear(&elsec);
    if (nodes[last].kind == N_IF) {
        int id = lv_node(nodes[last].lvar);
        if (nodes[id].kind == N_CMP && nodes[id].op == CMP_LT) {
            const Node *n = &nodes[id];
            int sides[2];
            int j;
            sides[0] = n->a;
            sides[1] = n->b;
            for (j = 0; j < 2; j++) {
                int x = sides[j];
                int y = sides[1 - j];
                Type ty = lv_type(y);
                int xid = lv_node(x);
                if (xid >= 0 && nodes[xid].kind == N_CONST) {
                    continue;
                }
                if (!type_usable(ty)) {
                    continue;
                }
                cs_add(&thenc, con_add(j == 0 ? C_LT : C_GT, x, 0, ty, 0));
                cs_add(&elsec, con_add(j == 0 ? C_LT : C_GT, x, 1, ty, 0));
            }
        } else if (nodes[id].kind == N_CMP) {
            const Node *n = &nodes[id];
            int v = n->a;
            int w = n->b;
            int wid = lv_node(w);
            if (wid >= 0 && nodes[wid].kind == N_CONST) {
                cs_add(&thenc, con_add(C_EQL, v, 0, ty_any(), nodes[wid].val));
                cs_add(&elsec, con_add(C_EQL, v, 1, ty_any(), nodes[wid].val));
            }
        } else {
            const Node *n = &nodes[id];
            cs_add(&thenc, con_add(C_TYPEP, n->a, 0, n->ty, 0));
            cs_add(&elsec, con_add(C_TYPEP, n->a, 1, n->ty, 0));
        }
    }
    blocks[b].then_set = blocks[b].out;
    blocks[b].else_set = blocks[b].out;
    cs_union(&blocks[b].then_set, &thenc);
    cs_union(&blocks[b].else_set, &elsec);
}

/* Recompute OUT and the sets a block hands to its successors and its call sites. */
static void block_out(int b)
{
    int j;
    blocks[b].out = blocks[b].in;
    cs_union(&blocks[b].out, &blocks[b].gen);
    for (j = 0; j < blocks[b].nnodes; j++) {
        int id = blocks[b].nodes[j];
        if (nodes[id].kind == N_CALL) {
            CSet s = blocks[b].out;
            int k;
            int pi;
            for (pi = 0; pi < funs[nodes[id].fun].nparams; pi++) {
                cs_clear_var(&s, funs[nodes[id].fun].params[pi]);
            }
            for (k = 0; k < nodes[id].nargs; k++) {
                int pv = funs[nodes[id].fun].params[k];
                Type at = lv_type(nodes[id].args[k]);
                if (type_usable(at)) {
                    cs_add(&s, con_add(C_TYPEP, pv, 0, at, 0));
                }
            }
            nodes[id].callsite = s;
        }
    }
    test_constraints(b);
}

/* How many predecessors give a private constraint on v, and the union of the types they imply. */
static int synth_type(int b, int v, const CSet *in, Type *out)
{
    Type u = ty_empty();
    int all = 1;
    int i;
    for (i = 0; i < npreds[b]; i++) {
        CSet s;
        int k;
        int priv = 0;
        succ_set(preds[b][i], b, &s);
        for (k = 0; k < ncons; k++) {
            if (cs_has(&s, k) && cons[k].var == v && !cs_has(in, k)) {
                priv = 1;
            }
        }
        if (priv) {
            u = ty_union(u, type_from_constraints(v, &s, ty_any()));
        } else {
            all = 0;
        }
    }
    *out = u;
    return all;
}

/* Compute IN: the intersection of the predecessors' sets, then the typep synthesis that puts
 * back a fact the intersection dropped. A local function's entry takes the intersection of the
 * sets of its call sites instead. */
static void compute_in(int b, int print_join, FILE *f)
{
    CSet in;
    int i;
    int n = 0;
    cs_clear(&in);
    for (i = 0; i < npreds[b]; i++) {
        CSet s;
        if (pred_call[b][i] >= 0 && !blocks[preds[b][i]].computed) {
            continue;
        }
        succ_set(preds[b][i], b, &s);
        if (n == 0) {
            in = s;
        } else {
            cs_intersect(&in, &s);
        }
        n++;
    }
    if (print_join && n > 1) {
        fprintf(f, "    %s: intersection of %d predecessors", blocks[b].label, n);
        if (is_call_entry(b)) {
            fputs(" (the call sites)\n", f);
        } else {
            fputs("\n", f);
        }
        for (i = 0; i < npreds[b]; i++) {
            CSet s;
            succ_set(preds[b][i], b, &s);
            fprintf(f, "      from %s ", blocks[preds[b][i]].label);
            cs_print(f, &s);
            fputc('\n', f);
        }
        fputs("      = ", f);
        cs_print(f, &in);
        fputc('\n', f);
    }
    if (!is_call_entry(b) && n > 1) {
        int v;
        for (v = 0; v < nlv; v++) {
            Type u;
            int c;
            if (synth_type(b, v, &in, &u) && type_usable(u)) {
                c = con_add(C_TYPEP, v, 0, u, 0);
                if (!cs_has(&in, c)) {
                    char nm[48];
                    cs_add(&in, c);
                    lv_fmt(nm, sizeof nm, v);
                    fprintf(f, "      %s: the intersection dropped every constraint on %s",
                            blocks[b].label, nm);
                    fputs(", so join-type-constraints adds ", f);
                    con_print(f, c);
                    fputs(" from the union of what the paths imply\n", f);
                }
            }
        }
    }
    blocks[b].in = in;
}

/* ---------------------------------------------------------------------------------------- */
/* Tarjan SCCs of the constraint graph, in the order the real file computes them             */
/* ---------------------------------------------------------------------------------------- */

static int tj_idx[MAXBLK];
static int tj_low[MAXBLK];
static int tj_on[MAXBLK];
static int tj_stk[MAXBLK];
static int tj_sp;
static int tj_next;
static int scc_members[MAXBLK][MAXBLK];
static int scc_n[MAXBLK];
static int nscc;

static void tj_visit(int b)
{
    int i;
    tj_idx[b] = tj_next;
    tj_low[b] = tj_next;
    tj_next++;
    tj_stk[tj_sp++] = b;
    tj_on[b] = 1;
    for (i = 0; i < npreds[b]; i++) {
        int p = preds[b][i];
        if (tj_idx[p] < 0) {
            tj_visit(p);
            if (tj_low[p] < tj_low[b]) {
                tj_low[b] = tj_low[p];
            }
        } else if (tj_on[p] && tj_idx[p] < tj_low[b]) {
            tj_low[b] = tj_idx[p];
        }
    }
    if (tj_low[b] == tj_idx[b]) {
        int mem[MAXBLK];
        int n = 0;
        int x;
        int j;
        do {
            x = tj_stk[--tj_sp];
            tj_on[x] = 0;
            mem[n++] = x;
        } while (x != b);
        for (i = 1; i < n; i++) {
            int key = mem[i];
            j = i - 1;
            while (j >= 0 && mem[j] > key) {
                mem[j + 1] = mem[j];
                j--;
            }
            mem[j + 1] = key;
        }
        for (i = 0; i < n; i++) {
            scc_members[nscc][i] = mem[i];
        }
        scc_n[nscc] = n;
        nscc++;
    }
}

static void tarjan(void)
{
    int b;
    nscc = 0;
    tj_sp = 0;
    tj_next = 0;
    for (b = 0; b < nblocks; b++) {
        tj_idx[b] = -1;
        tj_low[b] = -1;
        tj_on[b] = 0;
    }
    for (b = 0; b < nblocks; b++) {
        if (tj_idx[b] < 0) {
            tj_visit(b);
        }
    }
}

/* Create every constraint up front, in block order, so the numbers are stable. */
static void prepare_constraints(void)
{
    int b;
    int j;
    for (b = 0; b < nblocks; b++) {
        block_gen(b);
        cs_clear(&blocks[b].out);
        test_constraints(b);
    }
    for (b = 0; b < nblocks; b++) {
        for (j = 0; j < blocks[b].nnodes; j++) {
            int id = blocks[b].nodes[j];
            if (nodes[id].kind == N_CALL) {
                int k;
                for (k = 0; k < nodes[id].nargs; k++) {
                    int pv = funs[nodes[id].fun].params[k];
                    Type at = lv_type(nodes[id].args[k]);
                    if (type_usable(at)) {
                        con_add(C_TYPEP, pv, 0, at, 0);
                    }
                }
            }
        }
    }
}

static void universe_print(FILE *f)
{
    int i;
    fputs("the constraint universe, hash consed:\n", f);
    for (i = 0; i < ncons; i++) {
        fputs("  ", f);
        con_print(f, i);
        fputc('\n', f);
    }
}

static void stage_ir1(FILE *f)
{
    ir_print(f, "stage_ir1: the IR1 graph");
}

static void stage_constraints(FILE *f)
{
    int b;
    int j;
    fputs("== stage_constraints: the constraints the program generates ==\n", f);
    universe_print(f);
    for (b = 0; b < nblocks; b++) {
        int last;
        fprintf(f, "block %s of %s\n", blocks[b].label, funs[blocks[b].fun].name);
        fputs("  gen ", f);
        cs_print(f, &blocks[b].gen);
        fputc('\n', f);
        last = blocks[b].nodes[blocks[b].nnodes - 1];
        if (nodes[last].kind == N_IF) {
            fputs("  consequent ", f);
            cs_print(f, &blocks[b].then_set);
            fputs("\n  alternative ", f);
            cs_print(f, &blocks[b].else_set);
            fputc('\n', f);
        }
        for (j = 0; j < blocks[b].nnodes; j++) {
            int id = blocks[b].nodes[j];
            if (nodes[id].kind == N_CALL) {
                int k;
                fprintf(f, "  call site of %s passes", funs[nodes[id].fun].name);
                for (k = 0; k < nodes[id].nargs; k++) {
                    int pv = funs[nodes[id].fun].params[k];
                    Type at = lv_type(nodes[id].args[k]);
                    if (type_usable(at)) {
                        int c = con_add(C_TYPEP, pv, 0, at, 0);
                        fputc(' ', f);
                        con_print(f, c);
                    }
                }
                fputc('\n', f);
            }
        }
    }
}

/* ---------------------------------------------------------------------------------------- */
/* Propagation                                                                              */
/* ---------------------------------------------------------------------------------------- */

static int last_round_changed;

static int in_changed(int b)
{
    CSet old = blocks[b].in;
    compute_in(b, npreds[b] > 1, stderr);
    block_out(b);
    blocks[b].computed = 1;
    return !cs_equal(&old, &blocks[b].in);
}

static void block_sets_print(FILE *f, int b)
{
    fprintf(f, "    %s in ", blocks[b].label);
    cs_print(f, &blocks[b].in);
    fputs(" out ", f);
    cs_print(f, &blocks[b].out);
    fputc('\n', f);
}

static void stage_propagate(FILE *f)
{
    int s;
    int i;
    int rounds = 0;
    int moved_last = -1;
    build_graph();
    tarjan();
    fprintf(f, "== stage_propagate: %d blocks, %d SCCs of the constraint graph ==\n", nblocks, nscc);
    for (s = 0; s < nscc; s++) {
        int cyclic = scc_n[s] > 1;
        fputs("SCC in topological order: {", f);
        for (i = 0; i < scc_n[s]; i++) {
            if (i > 0) {
                fputs(", ", f);
            }
            fputs(blocks[scc_members[s][i]].label, f);
        }
        fputs("}", f);
        if (cyclic) {
            fputs(" (a cycle, iterated to a fixpoint)\n", f);
            for (rounds = 1;; rounds++) {
                int changed = 0;
                fprintf(f, "  round %d\n", rounds);
                for (i = 0; i < scc_n[s]; i++) {
                    int b = scc_members[s][i];
                    if (in_changed(b)) {
                        changed++;
                    }
                    block_sets_print(f, b);
                }
                moved_last = changed;
                if (changed == 0) {
                    break;
                }
            }
        } else {
            int b = scc_members[s][0];
            fputs("\n", f);
            in_changed(b);
            block_sets_print(f, b);
        }
    }
    fputs("final block sets:\n", f);
    for (i = 0; i < nblocks; i++) {
        block_sets_print(f, i);
    }
    last_round_changed = moved_last < 0 ? 0 : moved_last;
    fprintf(f, "last round: %d block(s) changed\n", last_round_changed);
}

/* ---------------------------------------------------------------------------------------- */
/* Deriving types, substituting constants, deleting what became redundant                   */
/* ---------------------------------------------------------------------------------------- */

#define MAXTH 64

static long thresholds[MAXTH];
static int nthresholds;

static void threshold_add(long v)
{
    int i;
    if (nthresholds == MAXTH) { /* GCOVR_EXCL_BR_LINE: no example comes near MAXTH */
        return; /* GCOVR_EXCL_LINE */
    }
    for (i = 0; i < nthresholds; i++) {
        if (thresholds[i] == v) {
            return;
        }
    }
    i = nthresholds++;
    while (i > 0 && thresholds[i - 1] > v) {
        thresholds[i] = thresholds[i - 1];
        i--;
    }
    thresholds[i] = v;
}

/* The widening thresholds: the powers of two, the constants the program mentions and their
 * neighbours, which is the cut-down version of COMPONENT-WIDENING-THRESHOLDS. */
static void build_thresholds(void)
{
    int i;
    long p;
    nthresholds = 0;
    threshold_add(0);
    threshold_add(1);
    threshold_add(-1);
    for (p = 1; p <= 64; p *= 2) {
        threshold_add(p);
        threshold_add(-p);
    }
    for (i = 0; i < nnodes; i++) {
        if (nodes[i].kind == N_CONST) {
            threshold_add(nodes[i].val);
        }
        if (nodes[i].kind == N_CMP || nodes[i].kind == N_BINOP) {
            int j;
            int sides[2];
            sides[0] = nodes[i].a;
            sides[1] = nodes[i].b;
            for (j = 0; j < 2; j++) {
                int id = lv_node(sides[j]);
                if (id >= 0 && nodes[id].kind == N_CONST) {
                    threshold_add(nodes[id].val);
                }
            }
        }
    }
}

/* Move an upper bound out to the nearest threshold at or above it, but not above OLD. */
static long widen_high(long v, long old)
{
    int i;
    long best = old;
    for (i = 0; i < nthresholds; i++) {
        if (thresholds[i] >= v && thresholds[i] < best) {
            best = thresholds[i];
        }
    }
    return best;
}

/* Widening, cut down to single intervals: keep the bounds inside OLD, and move the new bounds
 * out to the nearest threshold. This is WIDEN-NUMERIC-TYPE without the union-of-kinds part. */
static Type widen_numeric(Type old, Type neat)
{
    long hi;
    if (old.n != 1) {
        return neat;
    }
    hi = widen_high(neat.hi[0], old.hi[0]);
    return ty_make(neat.lo[0], hi);
}

static int checks_deleted;
static int blocks_deleted;
static int alias_of[MAXLV];
static unsigned char aliashas[MAXLV];

/* An eql constraint on a variable turns a reference into a constant leaf. */
static int eql_constant(const CSet *s, int var, long *out)
{
    int i;
    for (i = 0; i < ncons; i++) {
        if (cs_has(s, i) && cons[i].var == var && cons[i].kind == C_EQL && !cons[i].notp) {
            *out = cons[i].cval;
            return 1;
        }
    }
    return 0;
}

/* The type at a use site inside a block: the block's IN plus the constraints its casts
 * generate. A cast sees only what comes before it, through FLOW_BEFORE. */
static Type use_type(int b, int v)
{
    CSet s = blocks[b].in;
    cs_union(&s, &blocks[b].gen);
    return type_from_constraints(v, &s, lv_type(v));
}

/* The constraints that hold just before node IDX of block B, so a cast is not proved by its own
 * constraint. */
static Type flow_before(int b, int idx, int v)
{
    CSet s = blocks[b].in;
    int k;
    for (k = 0; k < idx; k++) {
        int id = blocks[b].nodes[k];
        if (nodes[id].kind == N_CAST) {
            cs_add(&s, con_add(C_TYPEP, nodes[id].a, 0, nodes[id].ty, 0));
        }
    }
    return type_from_constraints(v, &s, lv_type(v));
}

/* Whether a test is already decided by the derived type of its operands, and which arm it takes. */
static int test_decided(int b, int id, int *target)
{
    const Node *n = &nodes[id];
    int cid = lv_node(n->lvar);
    if (nodes[cid].kind == N_TYPEP) {
        Type t = use_type(b, nodes[cid].a);
        if (ty_is_empty(t)) {
            return 0;
        }
        if (ty_subset(t, nodes[cid].ty)) {
            *target = n->then_b;
            return 1;
        }
        if (ty_is_empty(ty_intersect(t, nodes[cid].ty))) {
            *target = n->else_b;
            return 1;
        }
        return 0;
    }
    {
        const Node *c = &nodes[cid];
        Type t = use_type(b, c->a);
        Type w = use_type(b, c->b);
        if (ty_is_empty(t) || ty_is_empty(w)) {
            return 0;
        }
        if (c->op == CMP_LT) {
            if (ty_maxv(t) < ty_minv(w)) {
                *target = n->then_b;
                return 1;
            }
            if (ty_minv(t) >= ty_maxv(w)) {
                *target = n->else_b;
                return 1;
            }
            return 0;
        }
        if (ty_is_empty(ty_intersect(t, w))) {
            *target = n->else_b;
            return 1;
        }
        if (ty_equal(t, w) && t.lo[0] == t.hi[0]) {
            *target = n->then_b;
            return 1;
        }
        return 0;
    }
}

static void mark_reachable(int b)
{
    int j;
    if (blocks[b].dead == -1) {
        return;
    }
    blocks[b].dead = -1;
    for (j = 0; j < blocks[b].nnodes; j++) {
        int id = blocks[b].nodes[j];
        if (nodes[id].kind == N_IF) {
            if (nodes[id].resolved) {
                mark_reachable(nodes[id].target);
            } else {
                mark_reachable(nodes[id].then_b);
                mark_reachable(nodes[id].else_b);
            }
        } else if (nodes[id].kind == N_JUMP) {
            mark_reachable(nodes[id].target);
        } else if (nodes[id].kind == N_CALL) {
            mark_reachable(funs[nodes[id].fun].entry);
        }
    }
}

/* The type a variable had before the last constraint the block put on it, which stands in for
 * the type it had in the previous round of the real propagation. */
static Type old_type(int b, int v)
{
    CSet s = blocks[b].in;
    int i;
    int last = -1;
    for (i = 0; i < ncons; i++) {
        if (cs_has(&s, i) && cons[i].var == v && (cons[i].kind == C_LT || cons[i].kind == C_GT)) {
            last = i;
        }
    }
    s.w[last / 64] &= ~((uint64_t)1 << (last % 64));
    return type_from_constraints(v, &s, lv_type(v));
}

/* How many test constraints narrow one variable. A variable narrowed twice is the cut-down
 * trigger for widening: SBCL widens once a ref has been narrowed in an earlier round, because a
 * loop would otherwise keep refining the same bound. */
static int narrowings(const CSet *s, int var)
{
    int i;
    int n = 0;
    for (i = 0; i < ncons; i++) {
        if (cs_has(s, i) && cons[i].var == var && (cons[i].kind == C_LT || cons[i].kind == C_GT)) {
            n++;
        }
    }
    return n;
}

static void stage_derive(FILE *f)
{
    int b;
    int v;
    int j;
    fputs("== stage_derive: the type of every lvar, from its constraint set ==\n", f);
    build_thresholds();
    for (b = 0; b < nblocks; b++) {
        fprintf(f, "block %s\n", blocks[b].label);
        for (v = 0; v < nlv; v++) {
            Type t;
            Type init = lv_type(v);
            int used = 0;
            long k;
            for (j = 0; j < blocks[b].nnodes; j++) {
                const Node *n = &nodes[blocks[b].nodes[j]];
                if (n->a == v) {
                    used = 1;
                }
                if (n->b == v) {
                    used = 1;
                }
            }
            if (!used) {
                continue;
            }
            t = use_type(b, v);
            if (ty_is_empty(t)) {
                continue;
            }
            if (narrowings(&blocks[b].in, v) >= 2) {
                Type w = widen_numeric(old_type(b, v), t);
                if (!ty_equal(w, t)) {
                    char nm[48];
                    fputs("  widened ", f);
                    lv_fmt(nm, sizeof nm, v);
                    fprintf(f, "%s from ", nm);
                    ty_print(f, t);
                    fputs(" to ", f);
                    ty_print(f, w);
                    fputc('\n', f);
                    t = w;
                }
            }
            if (ty_equal(t, init)) {
                continue;
            }
            fprintf(f, "  in %s: ", blocks[b].label);
            {
                char nm[48];
                lv_fmt(nm, sizeof nm, v);
                fprintf(f, "%s is ", nm);
            }
            ty_print(f, t);
            if (eql_constant(&blocks[b].in, v, &k)) {
                fprintf(f, ", eql to %ld, so refs become the constant leaf %ld", k, k);
            }
            fputc('\n', f);
        }
    }
    /* An eql constraint turns every ref to that variable into a constant leaf. */
    for (b = 0; b < nblocks; b++) {
        for (v = 0; v < nlv; v++) {
            long k;
            if (eql_constant(&blocks[b].in, v, &k)) {
                blocks[b].rew[v] = k;
                blocks[b].rewhas[v] = 1;
            }
        }
    }
    /* Delete the casts whose asserted type the derived type already satisfies, and the tests
     * whose answer is known. */
    for (b = 0; b < nblocks; b++) {
        for (j = 0; j < blocks[b].nnodes; j++) {
            int id = blocks[b].nodes[j];
            if (nodes[id].kind == N_CAST) {
                Type t = flow_before(b, j, nodes[id].a);
                if (!ty_is_empty(t) && ty_subset(t, nodes[id].ty)) {
                    nodes[id].dead = 1;
                    aliashas[nodes[id].lvar] = 1;
                    alias_of[nodes[id].lvar] = nodes[id].a;
                    checks_deleted++;
                    fputs("  deleted: the cast of ", f);
                    {
                        char nm[48];
                        lv_fmt(nm, sizeof nm, nodes[id].a);
                        fprintf(f, "%s in %s to ", nm, blocks[b].label);
                    }
                    ty_print(f, nodes[id].ty);
                    fputs(", the derived type already says so\n", f);
                }
            }
            if (nodes[id].kind == N_IF) {
                int target;
                if (test_decided(b, id, &target)) {
                    nodes[id].target = target;
                    nodes[id].resolved = 1;
                    checks_deleted++;
                    fprintf(f, "  deleted: the test in %s, its operands are already decided\n",
                            blocks[b].label);
                }
            }
        }
    }
    for (b = 0; b < nblocks; b++) {
        blocks[b].dead = 0;
    }
    mark_reachable(funs[0].entry);
    for (b = 0; b < nblocks; b++) {
        if (blocks[b].dead != -1) {
            blocks[b].dead = 1;
            blocks_deleted++;
            fprintf(f, "  dead block %s, no path reaches it\n", blocks[b].label);
        } else {
            blocks[b].dead = 0;
        }
    }
}

/* ---------------------------------------------------------------------------------------- */
/* Running the result                                                                       */
/* ---------------------------------------------------------------------------------------- */

static int ty_has_value(Type t, long v)
{
    int i;
    for (i = 0; i < t.n; i++) {
        if (v >= t.lo[i] && v <= t.hi[i]) {
            return 1;
        }
    }
    return 0;
}

static long use_value(long *env, int b, int v)
{
    if (blocks[b].rewhas[v]) {
        return blocks[b].rew[v];
    }
    while (aliashas[v]) {
        v = alias_of[v];
        if (blocks[b].rewhas[v]) {
            return blocks[b].rew[v];
        }
    }
    return env[v];
}

static long run_fun(int f, const long *argv, int nargs);

static long run_block(int b, long *env)
{
    for (;;) {
        int j;
        int next = -1;
        for (j = 0;; j++) {
            int id = blocks[b].nodes[j];
            Node *n = &nodes[id];
            if (n->dead) {
                continue;
            }
            switch (n->kind) {
            case N_CONST:
                env[n->lvar] = n->val;
                break;
            case N_BINOP: {
                long x = use_value(env, b, n->a);
                long y = use_value(env, b, n->b);
                if (n->op == OP_ADD) {
                    env[n->lvar] = x + y;
                } else if (n->op == OP_SUB) {
                    env[n->lvar] = x - y;
                } else {
                    env[n->lvar] = x * y;
                }
                break;
            }
            case N_CMP: {
                long x = use_value(env, b, n->a);
                long y = use_value(env, b, n->b);
                int t;
                if (n->op == CMP_LT) {
                    t = x < y;
                } else {
                    t = x == y;
                }
                env[n->lvar] = t;
                break;
            }
            case N_TYPEP:
                env[n->lvar] = ty_has_value(n->ty, use_value(env, b, n->a));
                break;
            case N_CAST:
                env[n->lvar] = use_value(env, b, n->a);
                break;
            case N_CALL: {
                long args[MAXARGS];
                int k;
                long r;
                for (k = 0; k < n->nargs; k++) {
                    args[k] = use_value(env, b, n->args[k]);
                }
                r = run_fun(n->fun, args, n->nargs);
                env[n->lvar] = r;
                break;
            }
            case N_PRINT_INT:
                printf("%ld\n", use_value(env, b, n->a));
                break;
            case N_PRINT_STR:
                printf("%s\n", n->str);
                break;
            case N_IF:
                next = n->resolved ? n->target : (env[n->lvar] ? n->then_b : n->else_b);
                break;
            case N_JUMP:
                next = n->target;
                break;
            default:
                return n->a >= 0 ? use_value(env, b, n->a) : 0;
            }
            if (n->kind == N_IF || n->kind == N_JUMP) {
                break;
            }
        }
        b = next;
    }
}

static long run_fun(int f, const long *argv, int nargs)
{
    long env[MAXLV];
    int i;
    for (i = 0; i < nlv; i++) {
        env[i] = 0;
    }
    for (i = 0; i < nargs; i++) {
        env[funs[f].params[i]] = argv[i];
    }
    return run_block(funs[f].entry, env);
}

/* ---------------------------------------------------------------------------------------- */
/* The examples                                                                             */
/* ---------------------------------------------------------------------------------------- */

static void build_hello(void)
{
    int m = fun_new("main");
    int b = blk_new(m, "entry");
    fun_entry(m, b);
    n_print_str(b, "Hello, world!");
    n_return(b, -1);
}

static void build_arithmetic(void)
{
    int m = fun_new("main");
    int b = blk_new(m, "entry");
    int c2;
    int c3;
    int c4;
    int c6;
    int v;
    fun_entry(m, b);
    c2 = n_const(b, 2);
    c3 = n_const(b, 3);
    v = n_binop(b, OP_ADD, c2, c3);
    c4 = n_const(b, 4);
    v = n_binop(b, OP_MUL, v, c4);
    c6 = n_const(b, 6);
    v = n_binop(b, OP_SUB, v, c6);
    n_print_int(b, v);
    n_return(b, v);
}

static void build_branch(void)
{
    int m = fun_new("main");
    int b = blk_new(m, "entry");
    int t = blk_new(m, "then");
    int f = blk_new(m, "else");
    int j = blk_new(m, "join");
    int a;
    int bb;
    int c;
    fun_entry(m, b);
    a = n_const(b, 3);
    bb = n_const(b, 5);
    c = n_cmp(b, CMP_LT, a, bb);
    n_if(b, c, t, f);
    n_print_int(t, bb);
    n_jump(t, j);
    n_print_int(f, a);
    n_jump(f, j);
    n_return(j, -1);
}

static void build_call(void)
{
    int m = fun_new("main");
    int f = fun_new("fact");
    int mb = blk_new(m, "entry");
    int e = blk_new(f, "entry");
    int base = blk_new(f, "base");
    int rec = blk_new(f, "rec");
    int n;
    int c5;
    int r;
    int c2;
    int t;
    int c1;
    int c1b;
    int m1;
    int rr;
    int v;
    fun_param(f, ty_any(), "n");
    n = funs[f].params[0];
    fun_entry(m, mb);
    c5 = n_const(mb, 5);
    r = n_call(mb, f, 1, c5, -1);
    n_print_int(mb, r);
    n_return(mb, r);
    fun_entry(f, e);
    c2 = n_const(e, 2);
    t = n_cmp(e, CMP_LT, n, c2);
    n_if(e, t, base, rec);
    c1 = n_const(base, 1);
    n_return(base, c1);
    c1b = n_const(rec, 1);
    m1 = n_binop(rec, OP_SUB, n, c1b);
    rr = n_call(rec, f, 1, m1, -1);
    v = n_binop(rec, OP_MUL, n, rr);
    n_return(rec, v);
}

static void build_loop(void)
{
    int m = fun_new("main");
    int f = fun_new("sumto");
    int mb = blk_new(m, "entry");
    int e = blk_new(f, "entry");
    int body = blk_new(f, "body");
    int done = blk_new(f, "done");
    int i;
    int s;
    int c1;
    int c0;
    int r;
    int c11;
    int t;
    int a;
    int n;
    int rr;
    int x1;
    int xn;
    fun_param(f, ty_any(), "i");
    fun_param(f, ty_any(), "s");
    i = funs[f].params[0];
    s = funs[f].params[1];
    fun_entry(m, mb);
    c1 = n_const(mb, 1);
    x1 = n_cast(mb, c1, ty_make(1, 11));
    c0 = n_const(mb, 0);
    r = n_call(mb, f, 2, x1, c0);
    n_print_int(mb, r);
    n_return(mb, r);
    fun_entry(f, e);
    c11 = n_const(e, 11);
    t = n_cmp(e, CMP_LT, i, c11);
    n_if(e, t, body, done);
    a = n_binop(body, OP_ADD, s, i);
    c1 = n_const(body, 1);
    n = n_binop(body, OP_ADD, i, c1);
    xn = n_cast(body, n, ty_make(1, 11));
    rr = n_call(body, f, 2, xn, a);
    n_return(body, rr);
    n_return(done, s);
}

/* A chosen type test, an eql that becomes a constant, a widening and a type with two intervals.
 * classify runs on a value a cast has already put in [0,12]. */
static void build_narrow(void)
{
    int m = fun_new("main");
    int f = fun_new("classify");
    int mb = blk_new(m, "entry");
    int e = blk_new(f, "entry");
    int ten = blk_new(f, "under10");
    int cmp4 = blk_new(f, "cmp4");
    int result = blk_new(f, "result");
    int not4 = blk_new(f, "not4");
    int atleast10 = blk_new(f, "atleast10");
    int atleast100 = blk_new(f, "atleast100");
    int c2;
    int c2b;
    int sum;
    int arg;
    int r;
    int v;
    int c100;
    int t100;
    int c10;
    int t10;
    int c4;
    int t4;
    int ten2;
    int prod;
    int z;
    fun_param(f, ty_any(), "v");
    v = funs[f].params[0];
    fun_entry(m, mb);
    c2 = n_const(mb, 2);
    c2b = n_const(mb, 2);
    sum = n_binop(mb, OP_ADD, c2, c2b);
    arg = n_cast(mb, sum, ty_make(0, 12));
    r = n_call(mb, f, 1, arg, -1);
    n_print_int(mb, r);
    n_return(mb, r);
    fun_entry(f, e);
    c100 = n_const(e, 100);
    t100 = n_cmp(e, CMP_LT, v, c100);
    n_if(e, t100, ten, atleast100);
    c10 = n_const(ten, 10);
    t10 = n_cmp(ten, CMP_LT, v, c10);
    n_if(ten, t10, cmp4, atleast10);
    c4 = n_const(cmp4, 4);
    t4 = n_cmp(cmp4, CMP_EQL, v, c4);
    n_if(cmp4, t4, result, not4);
    ten2 = n_const(result, 10);
    prod = n_binop(result, OP_MUL, v, ten2);
    n_return(result, prod);
    z = n_const(not4, 0);
    n_return(not4, z);
    z = n_const(atleast10, 0);
    n_return(atleast10, z);
    z = n_const(atleast100, 0);
    n_return(atleast100, z);
}

/* Two call sites of a local function, each passing the same constraint on its parameter; the
 * entry of bump therefore starts with (typep n [0,9]) and its own test is deleted. pick adds a
 * join of two paths that constrain the same variable differently: the intersection of the sets
 * drops both, and join-type-constraints puts back one typep covering both. */
static void build_localcall(void)
{
    int m = fun_new("main");
    int f = fun_new("bump");
    int p = fun_new("pick");
    int mb = blk_new(m, "entry");
    int e = blk_new(f, "entry");
    int ok = blk_new(f, "ok");
    int bad = blk_new(f, "bad");
    int pe = blk_new(p, "entry");
    int small = blk_new(p, "small");
    int large = blk_new(p, "large");
    int after = blk_new(p, "after");
    int n;
    int y;
    int c3;
    int k3;
    int c0;
    int c7;
    int s7;
    int k7;
    int r1;
    int r2;
    int tp;
    int c1;
    int v;
    int arg;
    int r3;
    int c3b;
    int t;
    int c9;
    int c1b;
    int a;
    int c2;
    int c29;
    int c2b;
    int bb;
    fun_param(f, ty_any(), "n");
    fun_param(p, ty_any(), "y");
    n = funs[f].params[0];
    y = funs[p].params[0];
    fun_entry(m, mb);
    c3 = n_const(mb, 3);
    k3 = n_cast(mb, c3, ty_make(0, 9));
    r1 = n_call(mb, f, 1, k3, -1);
    n_print_int(mb, r1);
    c0 = n_const(mb, 0);
    c7 = n_const(mb, 7);
    s7 = n_binop(mb, OP_ADD, c0, c7);
    k7 = n_cast(mb, s7, ty_make(0, 9));
    r2 = n_call(mb, f, 1, k7, -1);
    n_print_int(mb, r2);
    c0 = n_const(mb, 0);
    c2 = n_const(mb, 2);
    arg = n_binop(mb, OP_ADD, c0, c2);
    r3 = n_call(mb, p, 1, arg, -1);
    n_return(mb, r3);
    fun_entry(f, e);
    tp = n_typep(e, n, ty_make(0, 9));
    n_if(e, tp, ok, bad);
    c1 = n_const(ok, 1);
    v = n_binop(ok, OP_ADD, n, c1);
    n_return(ok, v);
    n_return(bad, n);
    fun_entry(p, pe);
    c3b = n_const(pe, 3);
    t = n_cmp(pe, CMP_LT, y, c3b);
    n_if(pe, t, small, large);
    c9 = n_cast(small, y, ty_make(0, 4));
    c1b = n_const(small, 1);
    a = n_binop(small, OP_ADD, c9, c1b);
    n_print_int(small, a);
    n_jump(small, after);
    c29 = n_cast(large, y, ty_make(6, 9));
    c2b = n_const(large, 2);
    bb = n_binop(large, OP_ADD, c29, c2b);
    n_print_int(large, bb);
    n_jump(large, after);
    n_print_int(after, y);
    n_return(after, -1);
}

/* A type with two intervals; the examples use it where a join or a subtraction leaves a hole. */
static Type ty_two(long a, long b, long c, long d)
{
    Type t;
    memset(&t, 0, sizeof t);
    t.n = 2;
    t.lo[0] = a;
    t.hi[0] = b;
    t.lo[1] = c;
    t.hi[1] = d;
    return t;
}

/* Tests the derived types already answer in both directions, an eql that turns refs into a leaf,
 * the inconsistent arm of a decided test, and a chain of four eqls whose leftovers need a fifth
 * piece, which turns the type back into any. */
static void build_compare(void)
{
    int m = fun_new("main");
    int f = fun_new("classify");
    int g = fun_new("many");
    int mb = blk_new(m, "entry");
    int e = blk_new(f, "entry");
    int under100 = blk_new(f, "under100");
    int over10 = blk_new(f, "over10");
    int under10 = blk_new(f, "under10");
    int is4 = blk_new(f, "is4");
    int same = blk_new(f, "same");
    int diff = blk_new(f, "diff");
    int not4 = blk_new(f, "not4");
    int dead4 = blk_new(f, "dead4");
    int not4b = blk_new(f, "not4b");
    int huge = blk_new(f, "huge");
    int huge1 = blk_new(f, "huge1");
    int huge2 = blk_new(f, "huge2");
    int huge3 = blk_new(f, "huge3");
    int huge4 = blk_new(f, "huge4");
    int huge5 = blk_new(f, "huge5");
    int huge6 = blk_new(f, "huge6");
    int me = blk_new(g, "entry");
    int not1 = blk_new(g, "not1");
    int not3 = blk_new(g, "not3");
    int not5 = blk_new(g, "not5");
    int not7 = blk_new(g, "not7");
    int one = blk_new(g, "one");
    int three = blk_new(g, "three");
    int five = blk_new(g, "five");
    int seven = blk_new(g, "seven");
    int v;
    int x;
    int n;
    int c2;
    int c3;
    int sum;
    int arg;
    int r;
    int c100;
    int t;
    int c10;
    int c4;
    int c0;
    int c1;
    int c5;
    int c7;
    int w;
    int y;
    fun_param(f, ty_any(), "v");
    fun_param(g, ty_any(), "n");
    v = funs[f].params[0];
    n = funs[g].params[0];
    fun_entry(m, mb);
    c2 = n_const(mb, 2);
    c3 = n_const(mb, 2);
    sum = n_binop(mb, OP_ADD, c2, c3);
    arg = n_cast(mb, sum, ty_make(0, 10));
    r = n_call(mb, f, 1, arg, -1);
    n_print_int(mb, r);
    c2 = n_const(mb, 2);
    c3 = n_const(mb, 3);
    sum = n_binop(mb, OP_ADD, c2, c3);
    r = n_call(mb, g, 1, sum, -1);
    n_print_int(mb, r);
    n_return(mb, -1);

    fun_entry(f, e);
    c100 = n_const(e, 100);
    t = n_cmp(e, CMP_LT, v, c100);
    n_if(e, t, under100, huge);
    c10 = n_const(under100, 10);
    t = n_cmp(under100, CMP_LT, v, c10);
    n_if(under100, t, under10, over10);
    c4 = n_const(under10, 4);
    t = n_cmp(under10, CMP_EQL, v, c4);
    n_if(under10, t, is4, not4);
    y = n_cast(is4, v, ty_make(4, 4));
    n_print_int(is4, y);
    c4 = n_const(is4, 4);
    t = n_cmp(is4, CMP_EQL, v, c4);
    n_if(is4, t, same, diff);
    n_print_int(same, v);
    n_return(same, v);
    n_print_int(diff, v);
    n_return(diff, v);
    n_print_int(not4, v);
    c4 = n_const(not4, 4);
    t = n_cmp(not4, CMP_EQL, v, c4);
    n_if(not4, t, dead4, not4b);
    n_print_int(dead4, v);
    n_return(dead4, v);
    n_print_int(not4b, v);
    n_return(not4b, v);
    n_print_int(over10, v);
    n_return(over10, v);
    c0 = n_const(huge, 0);
    t = n_cmp(huge, CMP_LT, v, c0);
    n_if(huge, t, huge1, huge2);
    n_print_int(huge1, v);
    n_return(huge1, v);
    c0 = n_const(huge2, 0);
    t = n_cmp(huge2, CMP_LT, c0, v);
    n_if(huge2, t, huge3, huge4);
    n_print_int(huge3, v);
    n_return(huge3, v);
    t = n_typep(huge4, v, ty_make(0, 4));
    n_if(huge4, t, huge5, huge6);
    n_print_int(huge5, v);
    n_return(huge5, v);
    w = n_cast(huge6, v, ty_make(0, 4));
    n_print_int(huge6, w);
    n_return(huge6, w);

    fun_entry(g, me);
    x = n_cast(me, n, ty_make(0, 10));
    c1 = n_const(me, 1);
    t = n_cmp(me, CMP_EQL, x, c1);
    n_if(me, t, one, not1);
    c3 = n_const(not1, 3);
    t = n_cmp(not1, CMP_EQL, x, c3);
    n_if(not1, t, three, not3);
    c5 = n_const(not3, 5);
    t = n_cmp(not3, CMP_EQL, x, c5);
    n_if(not3, t, five, not5);
    c7 = n_const(not5, 7);
    t = n_cmp(not5, CMP_EQL, x, c7);
    n_if(not5, t, seven, not7);
    n_print_int(one, x);
    n_return(one, x);
    n_print_int(three, x);
    n_return(three, x);
    n_print_int(five, x);
    n_return(five, x);
    n_print_int(seven, x);
    n_return(seven, x);
    n_print_int(not7, x);
    n_return(not7, x);
}

/* A parameter compared against a cast lvar: each test knows only one end of the other operand,
 * so the derived type of the parameter keeps the other end open. */
static void build_probe(void)
{
    int m = fun_new("main");
    int f = fun_new("probe");
    int g = fun_new("probe2");
    int mb = blk_new(m, "entry");
    int fe = blk_new(f, "entry");
    int ft = blk_new(f, "over");
    int ff = blk_new(f, "under");
    int ge = blk_new(g, "entry");
    int gt = blk_new(g, "below");
    int gt2 = blk_new(g, "between");
    int gt3 = blk_new(g, "inrange");
    int gf2 = blk_new(g, "toohigh");
    int gf = blk_new(g, "above");
    int p;
    int q;
    int c1;
    int c2;
    int c5;
    int c3;
    int c100;
    int xa;
    int xb;
    int t;
    int r;
    fun_param(f, ty_any(), "p");
    fun_param(g, ty_any(), "q");
    p = funs[f].params[0];
    q = funs[g].params[0];
    fun_entry(m, mb);
    c1 = n_const(mb, 0);
    c5 = n_const(mb, 5);
    c2 = n_binop(mb, OP_ADD, c1, c5);
    r = n_call(mb, f, 1, c2, -1);
    n_print_int(mb, r);
    c1 = n_const(mb, 0);
    c5 = n_const(mb, 1);
    c2 = n_binop(mb, OP_ADD, c1, c5);
    r = n_call(mb, f, 1, c2, -1);
    n_print_int(mb, r);
    c1 = n_const(mb, 0);
    c5 = n_const(mb, 2);
    c2 = n_binop(mb, OP_ADD, c1, c5);
    r = n_call(mb, g, 1, c2, -1);
    n_print_int(mb, r);
    c1 = n_const(mb, 0);
    c5 = n_const(mb, 5);
    c2 = n_binop(mb, OP_ADD, c1, c5);
    r = n_call(mb, g, 1, c2, -1);
    n_print_int(mb, r);
    n_return(mb, -1);
    fun_entry(f, fe);
    c3 = n_const(fe, 3);
    xa = n_cast(fe, c3, ty_make(1, 5));
    t = n_cmp(fe, CMP_LT, xa, p);
    n_if(fe, t, ft, ff);
    n_print_int(ft, p);
    n_return(ft, p);
    n_print_int(ff, p);
    n_return(ff, p);
    fun_entry(g, ge);
    c3 = n_const(ge, 3);
    xb = n_cast(ge, c3, ty_make(1, 5));
    t = n_cmp(ge, CMP_LT, q, xb);
    n_if(ge, t, gt, gf);
    c100 = n_const(gt, 100);
    t = n_cmp(gt, CMP_LT, q, c100);
    n_if(gt, t, gt2, gf2);
    c3 = n_const(gt2, 3);
    t = n_cmp(gt2, CMP_LT, c3, q);
    n_if(gt2, t, gt3, gf2);
    n_print_int(gt3, q);
    n_return(gt3, q);
    n_print_int(gf2, q);
    n_return(gf2, q);
    n_print_int(gf, q);
    n_return(gf, q);
}

/* Three paths whose casts of one parameter land in one join, and a join whose arms agree so the
 * intersection keeps the constraint and nothing is added. */
static void build_join(void)
{
    int m = fun_new("main");
    int f = fun_new("pick3");
    int g = fun_new("dup");
    int mb = blk_new(m, "entry");
    int fe = blk_new(f, "entry");
    int fsecond = blk_new(f, "second");
    int fa = blk_new(f, "wide");
    int fb = blk_new(f, "narrow");
    int fc = blk_new(f, "high");
    int fj = blk_new(f, "join");
    int ge = blk_new(g, "entry");
    int gt = blk_new(g, "then");
    int gf = blk_new(g, "else");
    int gj = blk_new(g, "join");
    int v;
    int n;
    int x;
    int c1;
    int c2;
    int c5;
    int c8;
    int c100;
    int t;
    int r;
    fun_param(f, ty_any(), "v");
    fun_param(f, ty_any(), "n");
    fun_param(g, ty_any(), "x");
    v = funs[f].params[0];
    n = funs[f].params[1];
    x = funs[g].params[0];
    fun_entry(m, mb);
    c2 = n_const(mb, 0);
    c1 = n_const(mb, 2);
    c5 = n_binop(mb, OP_ADD, c2, c1);
    c2 = n_const(mb, 0);
    c1 = n_const(mb, 1);
    c8 = n_binop(mb, OP_ADD, c2, c1);
    r = n_call(mb, f, 2, c5, c8);
    n_print_int(mb, r);
    c2 = n_const(mb, 0);
    c1 = n_const(mb, 2);
    c5 = n_binop(mb, OP_ADD, c2, c1);
    r = n_call(mb, g, 1, c5, -1);
    n_print_int(mb, r);
    n_return(mb, -1);
    fun_entry(f, fe);
    c5 = n_const(fe, 5);
    t = n_cmp(fe, CMP_LT, n, c5);
    n_if(fe, t, fa, fsecond);
    c8 = n_const(fsecond, 8);
    t = n_cmp(fsecond, CMP_LT, n, c8);
    n_if(fsecond, t, fb, fc);
    n_cast(fa, v, ty_two(0, 3, 7, 9));
    n_jump(fa, fj);
    n_cast(fb, v, ty_make(1, 2));
    n_jump(fb, fj);
    n_cast(fc, v, ty_make(10, 12));
    n_jump(fc, fj);
    n_print_int(fj, v);
    n_return(fj, v);
    fun_entry(g, ge);
    c100 = n_const(ge, 100);
    t = n_cmp(ge, CMP_LT, x, c100);
    n_if(ge, t, gt, gf);
    n_cast(gt, x, ty_make(0, 9));
    n_jump(gt, gj);
    n_cast(gf, x, ty_make(0, 9));
    n_jump(gf, gj);
    n_print_int(gj, x);
    n_return(gj, x);
}

/* A two-interval type, narrowed twice so widening sees a type it must leave alone, and two
 * constants tested against it at run time, one inside the second interval and one in neither. */
static void build_range(void)
{
    int m = fun_new("main");
    int f = fun_new("span");
    int g = fun_new("zero");
    int mb = blk_new(m, "entry");
    int fe = blk_new(f, "entry");
    int f1 = blk_new(f, "under9");
    int f0 = blk_new(f, "atleast9");
    int f2 = blk_new(f, "under8");
    int f3 = blk_new(f, "atleast8");
    int ge = blk_new(g, "entry");
    int g1 = blk_new(g, "first");
    int g2 = blk_new(g, "second");
    int g3 = blk_new(g, "miss");
    int g4 = blk_new(g, "other");
    int v;
    int x;
    int t;
    int r;
    int c2;
    int c5;
    int c7;
    int c8;
    int c9;
    int p;
    Type two = ty_two(0, 3, 7, 9);
    fun_param(f, ty_any(), "v");
    v = funs[f].params[0];
    fun_entry(m, mb);
    c2 = n_const(mb, 0);
    r = n_const(mb, 2);
    r = n_binop(mb, OP_ADD, c2, r);
    c2 = n_call(mb, f, 1, r, -1);
    n_print_int(mb, r);
    r = n_call(mb, g, 0, -1, -1);
    n_print_int(mb, r);
    n_return(mb, -1);
    fun_entry(f, fe);
    x = n_cast(fe, v, two);
    c9 = n_const(fe, 9);
    t = n_cmp(fe, CMP_LT, x, c9);
    n_if(fe, t, f1, f0);
    n_print_int(f0, x);
    n_return(f0, x);
    c8 = n_const(f1, 8);
    t = n_cmp(f1, CMP_LT, x, c8);
    n_if(f1, t, f2, f3);
    n_print_int(f3, x);
    n_return(f3, x);
    n_print_int(f2, x);
    n_return(f2, x);
    fun_entry(g, ge);
    c7 = n_const(ge, 7);
    c5 = n_const(ge, 5);
    p = n_typep(ge, c7, two);
    n_if(ge, p, g1, g4);
    n_print_int(g1, c7);
    p = n_typep(g1, c5, two);
    n_if(g1, p, g2, g3);
    n_print_int(g2, c7);
    n_return(g2, c7);
    n_print_int(g3, c5);
    n_return(g3, c5);
    n_print_int(g4, c5);
    n_return(g4, c5);
}

/* Three functions that call each other in a ring, so the constraint graph has one SCC of six
 * blocks and the propagation iterates it to a fixpoint. */
static void build_mutual(void)
{
    int m = fun_new("main");
    int fa = fun_new("a");
    int fb = fun_new("b");
    int fc = fun_new("c");
    int mb = blk_new(m, "entry");
    int ae = blk_new(fa, "entry");
    int ab = blk_new(fa, "base");
    int ar = blk_new(fa, "rec");
    int be = blk_new(fb, "entry");
    int bb = blk_new(fb, "base");
    int br = blk_new(fb, "rec");
    int ce = blk_new(fc, "entry");
    int cb = blk_new(fc, "base");
    int cr = blk_new(fc, "rec");
    int n;
    int c1;
    int c2;
    int c3;
    int t;
    int r;
    fun_param(fa, ty_any(), "n");
    fun_param(fb, ty_any(), "n");
    fun_param(fc, ty_any(), "n");
    n = funs[fa].params[0];
    fun_entry(m, mb);
    c3 = n_const(mb, 3);
    r = n_call(mb, fa, 1, c3, -1);
    n_print_int(mb, r);
    n_return(mb, -1);
    fun_entry(fa, ae);
    c1 = n_const(ae, 1);
    t = n_cmp(ae, CMP_LT, n, c1);
    n_if(ae, t, ab, ar);
    c1 = n_const(ab, 1);
    n_return(ab, c1);
    c1 = n_const(ar, 1);
    r = n_binop(ar, OP_SUB, n, c1);
    r = n_call(ar, fb, 1, r, -1);
    n_return(ar, r);
    fun_entry(fb, be);
    c1 = n_const(be, 1);
    t = n_cmp(be, CMP_LT, n, c1);
    n_if(be, t, bb, br);
    c2 = n_const(bb, 2);
    n_return(bb, c2);
    c1 = n_const(br, 1);
    r = n_binop(br, OP_SUB, n, c1);
    r = n_call(br, fc, 1, r, -1);
    n_return(br, r);
    fun_entry(fc, ce);
    c1 = n_const(ce, 1);
    t = n_cmp(ce, CMP_LT, n, c1);
    n_if(ce, t, cb, cr);
    c3 = n_const(cb, 3);
    n_return(cb, c3);
    c1 = n_const(cr, 1);
    r = n_binop(cr, OP_SUB, n, c1);
    r = n_call(cr, fa, 1, r, -1);
    n_return(cr, r);
}

/* Two parameters of one type: `a eql b` is a comparison of two variables, so neither operand is
 * the constant the constraint builder needs, and the derived types are equal but not one point.
 * The cast of the first parameter narrows nothing and is deleted, so the second comparison runs
 * through the alias, and a typep of the second parameter with a type that only partly overlaps
 * leaves its test undecided. */
static void build_same(void)
{
    int m = fun_new("main");
    int f = fun_new("pair");
    int mb = blk_new(m, "entry");
    int fe = blk_new(f, "entry");
    int fsame = blk_new(f, "same");
    int fdiff = blk_new(f, "diff");
    int fboth = blk_new(f, "both");
    int fcdiff = blk_new(f, "cdiff");
    int fin = blk_new(f, "inside");
    int fout = blk_new(f, "outside");
    int a;
    int b;
    int c;
    int arg;
    int r;
    int t;
    int u;
    int c0;
    int c2;
    int sum;
    fun_param(f, ty_any(), "a");
    fun_param(f, ty_any(), "b");
    a = funs[f].params[0];
    b = funs[f].params[1];
    fun_entry(m, mb);
    c0 = n_const(mb, 0);
    c2 = n_const(mb, 2);
    sum = n_binop(mb, OP_ADD, c0, c2);
    arg = n_cast(mb, sum, ty_make(0, 5));
    r = n_call(mb, f, 2, arg, arg);
    n_print_int(mb, r);
    n_return(mb, r);
    fun_entry(f, fe);
    c = n_cast(fe, a, ty_make(0, 5));
    t = n_cmp(fe, CMP_EQL, a, b);
    n_if(fe, t, fsame, fdiff);
    t = n_cmp(fsame, CMP_EQL, a, c);
    n_if(fsame, t, fboth, fcdiff);
    u = n_typep(fdiff, b, ty_make(3, 9));
    n_if(fdiff, u, fin, fout);
    n_print_int(fboth, a);
    n_return(fboth, a);
    n_print_int(fcdiff, b);
    n_return(fcdiff, b);
    n_print_int(fin, b);
    n_return(fin, b);
    n_print_int(fout, a);
    n_return(fout, a);
}

/* A ring of three functions that one branch calls, a branch the test builder proves is never
 * taken. The call survives in the constraint graph until the dead code is deleted, so the three
 * entries form one SCC even though the run never enters any of them. */
static void build_scc(void)
{
    int m = fun_new("main");
    int z = fun_new("z");
    int g = fun_new("g");
    int h = fun_new("h");
    int mb = blk_new(m, "entry");
    int mdead = blk_new(m, "never");
    int mlive = blk_new(m, "taken");
    int ze = blk_new(z, "entry");
    int ge = blk_new(g, "entry");
    int he = blk_new(h, "entry");
    int r;
    int s;
    int t;
    int c0;
    int c1;
    int c42;
    fun_param(z, ty_any(), "n");
    fun_param(g, ty_any(), "n");
    fun_param(h, ty_any(), "n");
    fun_entry(m, mb);
    c1 = n_const(mb, 1);
    c0 = n_const(mb, 0);
    t = n_cmp(mb, CMP_LT, c1, c0);
    n_if(mb, t, mdead, mlive);
    c0 = n_const(mdead, 0);
    r = n_call(mdead, z, 1, c0, -1);
    n_return(mdead, r);
    c42 = n_const(mlive, 42);
    n_print_int(mlive, c42);
    n_return(mlive, c42);
    fun_entry(z, ze);
    c0 = n_const(ze, 0);
    r = n_call(ze, h, 1, c0, -1);
    n_return(ze, r);
    fun_entry(g, ge);
    c0 = n_const(ge, 0);
    r = n_call(ge, z, 1, c0, -1);
    n_return(ge, r);
    fun_entry(h, he);
    c0 = n_const(he, 0);
    r = n_call(he, g, 1, c0, -1);
    s = n_call(he, z, 1, c0, -1);
    n_return(he, s);
}

/* ---------------------------------------------------------------------------------------- */
/* The run and the command line                                                             */
/* ---------------------------------------------------------------------------------------- */

static void stage_run(FILE *f)
{
    fputs("== stage_run: the counters of the run ==\n", f);
    fprintf(f, "constraints generated: %d\n", ncons);
    fprintf(f, "blocks changed in the last round: %d\n", last_round_changed);
    fprintf(f, "checks deleted: %d\n", checks_deleted);
    fprintf(f, "dead blocks deleted: %d\n", blocks_deleted);
    ir_print(f, "stage_run: the program after the propagation");
    run_fun(0, NULL, 0);
}

typedef struct {
    const char *name;
    void (*build)(void);
} Example;

static const Example examples[] = {
    {"arithmetic", build_arithmetic},
    {"branch", build_branch},
    {"call", build_call},
    {"compare", build_compare},
    {"hello", build_hello},
    {"join", build_join},
    {"localcall", build_localcall},
    {"loop", build_loop},
    {"mutual", build_mutual},
    {"narrow", build_narrow},
    {"probe", build_probe},
    {"range", build_range},
    {"same", build_same},
    {"scc", build_scc},
};

int main(int argc, char **argv)
{
    size_t i;
    int found = 0;
    if (argc < 2) {
        return 2;
    }
    for (i = 0; i < sizeof examples / sizeof examples[0]; i++) {
        if (strcmp(argv[1], examples[i].name) == 0) {
            found = 1;
            break;
        }
    }
    if (!found) {
        return 2;
    }
    ir_reset();
    examples[i].build();
    prepare_constraints();
    stage_ir1(stderr);
    stage_constraints(stderr);
    stage_propagate(stderr);
    stage_derive(stderr);
    stage_run(stderr);
    return 0;
}
