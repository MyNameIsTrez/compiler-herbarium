/*
 * julia: Julia's type inference over a lattice, and its world-age specialization cache.
 *
 * Julia has no static types. A generic function is a table of methods, each with a signature over
 * a type lattice, and a call is dispatched at run time on the types of its arguments. The compiler
 * gives every call a return type, so the back end can drop the dynamic dispatch, and it does that
 * by abstract interpretation: every value starts at Any and the states of the basic blocks are
 * iterated to a fixpoint, joining with `tmerge`.
 *
 * The lattice is the one of Compiler/src/typelattice.jl and Compiler/src/typelimits.jl, cut down
 * to these elements over four concrete types:
 *   Bottom             the empty type, the identity of the join
 *   Int Float Bool String  pairwise disjoint concrete types
 *   Union{A, B}        the join of two concrete types, formed by `tmerge` when it cannot do better,
 *                      which is how a variable that is 1 on one arm and 2.5 on the other comes out
 *                      as Union{Int, Float}
 *   Const(v)           a value known exactly, an element of the singleton type of `v`
 *   Conditional(x, T, F)  the result of a type test, which carries what is known about `x` on the
 *                      true and on the false arm, so that a branch can narrow it
 *   Any                the top, the join of every concrete type
 *
 * A method is inferred once per tuple of argument types that reaches it: that is the
 * specialization, so `bump(x)` compiled for Int and for Float are two instances. Instances live in a cache keyed by
 * the argument types and by the world age, because `area(x::Int)` defined after `area(x::Any)` must
 * replace the answer for an Int call. Adding a method bumps the world age and invalidates the cache
 * entries the new method now captures, which is what `jl_method_table_insert` and
 * `activate_against_methods` do in src/gf.c.
 *
 * Not here: the parser, lowering, the real type system (no parametric types, no typevars, no field
 * types, no PartialStruct, no LimitedAccuracy) and the optimizer. Each example is a method table
 * and a few SSA bodies written out directly, next to the Lua program that prints the same result.
 *
 * Usage: ./a.out <example> [code.bin]
 *   Prints the program's output on stdout and the program after each stage on stderr. The program
 *   is interpreted, so the code.bin argument is ignored.
 *
 * Stages:
 *   stage_ir      the method table and the SSA body of every method, with the parameter types
 *                 from the signature and Any on every value that only inference can type
 *   stage_lattice the lattice, the subtype relation, the elements the program uses, the joins the
 *                 program needs, and the method table with its world age
 *   stage_infer   abstract interpretation to a fixpoint: the state at every block on every round,
 *                 every tmerge, every narrowing, every inferred call, the converged signature
 *   stage_cache   one instance per inferred argument type tuple, the cache keys, the world age and
 *                 the invalidation when a more specific method is added
 *   stage_run     interpret the specialized instances, and count rounds, instances and cache hits
 */

#define _DEFAULT_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------------------------------- */
/* The type lattice                                                                         */
/* ---------------------------------------------------------------------------------------- */

enum { T_INT, T_FLOAT, T_BOOL, T_STRING, NTYPE };

/* Any is the join of every concrete type, so it is the full mask: a set of types is a bit set,
 * the join is a bitwise or, and the subtype test is a subset test. */
#define LATTICE_ALL ((1 << NTYPE) - 1)

typedef struct {
    int mask;          /* the set of concrete types: 0 is Bottom, LATTICE_ALL is Any */
    int is_const;      /* Const(v): the value is known, and mask is exactly its type */
    int is_cond;       /* Conditional: a Bool that also narrows the variable `cvar` */
    double num;
    const char *str;
    int cvar;
    int then_mask;
    int else_mask;
} Lat;

static const char *const type_names[NTYPE] = {"Int", "Float", "Bool", "String"};

/* A signature stores a type id, or T_ANY for a method over every type. */
#define T_ANY (-1)

static const char *ty_name(int t)
{
    return t == T_ANY ? "Any" : type_names[t];
}

/* The lattice element of a signature entry, which is Any for a method over every type. */
static Lat sig_lat(int t);

static Lat lat_mk(int mask)
{
    Lat r;
    memset(&r, 0, sizeof r);
    r.mask = mask;
    return r;
}

static Lat lat_bot(void)
{
    return lat_mk(0);
}

static Lat lat_any(void)
{
    return lat_mk(LATTICE_ALL);
}

static Lat lat_type(int t)
{
    return lat_mk(1 << t);
}

static Lat lat_num(double v, int t)
{
    Lat r;
    memset(&r, 0, sizeof r);
    r.mask = 1 << t;
    r.is_const = 1;
    r.num = v;
    return r;
}

static Lat lat_lit(const char *s)
{
    Lat r;
    memset(&r, 0, sizeof r);
    r.mask = 1 << T_STRING;
    r.is_const = 1;
    r.str = s;
    return r;
}

/* A type test on `v`: the true arm is v narrowed to t, the false arm v without t. */
static Lat lat_cond(int cvar, Lat v, int t)
{
    Lat r;
    memset(&r, 0, sizeof r);
    r.mask = 1 << T_BOOL;
    r.is_cond = 1;
    r.cvar = cvar;
    r.then_mask = v.mask & (1 << t);
    r.else_mask = v.mask & ~(1 << t);
    return r;
}

static void mask_str(int mask, char *out)
{
    if (mask == 0) {
        strcpy(out, "Bottom");
    } else if (mask == LATTICE_ALL) {
        strcpy(out, "Any");
    } else if ((mask & (mask - 1)) == 0) {
        int t = 0;
        while (!(mask & (1 << t)))
            t++;
        strcpy(out, type_names[t]);
    } else {
        int first = 1;
        strcpy(out, "Union{");
        for (int t = 0; t < NTYPE; t++) {
            if (!(mask & (1 << t)))
                continue;
            if (!first)
                strcat(out, ", ");
            strcat(out, type_names[t]);
            first = 0;
        }
        strcat(out, "}");
    }
}

static void lat_str(Lat a, char *out)
{
    if (a.is_const && a.mask == (1 << T_BOOL)) {
        sprintf(out, "Const(%s)", a.num != 0 ? "true" : "false");
    } else if (a.is_const && a.str != NULL) {
        sprintf(out, "Const(\"%s\")", a.str);
    } else if (a.is_const) {
        sprintf(out, "Const(%g)", a.num);
    } else if (a.is_cond) {
        char t[64];
        char f[64];
        mask_str(a.then_mask, t);
        mask_str(a.else_mask, f);
        sprintf(out, "Conditional(%%%d, %s, %s)", a.cvar, t, f);
    } else {
        mask_str(a.mask, out);
    }
}

/* Equality of elements, as `is_lattice_equal` does. Every field is compared and the bitwise `&`
 * keeps the test free of branches, since both operands are compared whatever the first says. */
static int lat_eq(Lat a, Lat b)
{
    return (a.mask == b.mask) & (a.is_const == b.is_const) & (a.is_cond == b.is_cond) &
           (a.num == b.num) & (a.str == b.str) & (a.cvar == b.cvar) &
           (a.then_mask == b.then_mask) & (a.else_mask == b.else_mask);
}

/* The subtype relation: the mask is a set of concrete types, so a is below b when its set is a
 * subset, which is `subtype`/`tmeet` in typelattice.jl. A Const or a Conditional is ordered by
 * equality with another one, as `is_lattice_equal` does. */
static int lat_leq(Lat a, Lat b)
{
    if (a.mask == 0)
        return 1;
    if (a.mask & ~b.mask)
        return 0;
    if (b.is_const || b.is_cond)
        return lat_eq(a, b);
    return 1;
}

/* The join, `tmerge` in typelimits.jl: Bottom is the identity, an element already above the other
 * is the answer, and otherwise the widened type is the union of the two type sets, so Consts of one
 * type widen to that type and Consts of two types widen to a Union. */
static Lat tmerge(Lat a, Lat b)
{
    if (a.mask == 0)
        return b;
    if (b.mask == 0)
        return a;
    if (lat_eq(a, b))
        return a;
    return lat_mk(a.mask | b.mask);
}

/* Narrow an element to a type, as a branch does with a Conditional arm. */
static Lat meet_type(Lat a, int mask)
{
    return lat_mk(a.mask & mask);
}

/* The operations of the IR, needed here only to type arithmetic. */
enum { OP_CONST, OP_ADD, OP_SUB, OP_MUL, OP_LT, OP_ISINT, OP_CALL, OP_PHI, OP_WORLD };

/* The type of `a op b`, joining over the possible pairs of operand types the way `tmerge` of the
 * per-pair results would. */
static Lat num_bin(int op, Lat a, Lat b)
{
    if (a.is_const && b.is_const) {
        double v;
        if (op == OP_ADD)
            v = a.num + b.num;
        else if (op == OP_SUB)
            v = a.num - b.num;
        else
            v = a.num * b.num;
        return lat_num(v, a.mask == (1 << T_FLOAT) || b.mask == (1 << T_FLOAT) ? T_FLOAT : T_INT);
    }
    return lat_mk((a.mask | b.mask) & ((1 << T_INT) | (1 << T_FLOAT)));
}

/* `widenconst` in typelattice.jl: a value becomes the plain type it is an element of. */
static Lat lat_widen(Lat a)
{
    if (a.is_const)
        return lat_mk(a.mask);
    if (a.is_cond)
        return lat_type(T_BOOL);
    return a;
}
static Lat sig_lat(int t)
{
    return t == T_ANY ? lat_any() : lat_type(t);
}
/* ---------------------------------------------------------------------------------------- */
/* The input: a method table of generic functions, each method a CFG of typed SSA values     */
/* ---------------------------------------------------------------------------------------- */

#define MAXV 64
#define MAXB 12
#define MAXI 24
#define MAXA 3
#define MAXM 24
#define MAXF 6

enum { TM_GOTO, TM_BR, TM_RET };

typedef struct {
    int op;
    int dst;
    int ty;
    int a;
    int b;
    int fn;
    int nargs;
    int args[MAXA];
    double num;
    const char *str;
    int nphi;
    int phi_val[MAXA];
    int phi_blk[MAXA];
} Inst;

typedef struct {
    int n;
    Inst inst[MAXI];
    int term;
    int cond;
    int succ[2];
    int ret;
} Block;

typedef struct {
    int id;
    int fn;
    int nsig;
    int sig[MAXA];
    int nparam;
    int builtin;
    int world;
    int def_world;
    int nval;
    int nblock;
    Block block[MAXB];
    Lat stat[MAXV];
    int phi_at[MAXV][MAXB];  /* the value a phi carries on the edge from each predecessor */
    int phi_where[MAXV];     /* the block a phi is defined in */
    int phi_index[MAXV];     /* and its index in that block's instruction list */
} Method;

static Method methods[MAXM];
static int nmeth;

static const char *fn_names[MAXF];
static int nfn;

static int fn_id(const char *name)
{
    for (int i = 0; i < nfn; i++)
        if (strcmp(fn_names[i], name) == 0)
            return i;
    fn_names[nfn] = name;
    return nfn++;
}

/* A method is installed at world 1 unless the example says otherwise, and a method with
 * `def_world` larger than 1 is only installed when the interpreter reaches its definition. */
static Method *add_method(const char *name, const int *sig, int nsig, int nparam, int builtin)
{
    Method *m = &methods[nmeth];
    memset(m, 0, sizeof *m);
    m->id = nmeth;
    m->fn = fn_id(name);
    m->nsig = nsig;
    for (int i = 0; i < nsig; i++)
        m->sig[i] = sig[i];
    m->nparam = nparam;
    m->builtin = builtin;
    m->world = 1;
    m->def_world = 1;
    m->nval = nparam;
    m->nblock = 1;
    for (int i = 0; i < nparam; i++)
        m->stat[i] = sig_lat(sig[i]);
    nmeth++;
    return m;
}

static int new_block(Method *m)
{
    return m->nblock++;
}

static Inst plain(int op)
{
    Inst in;
    memset(&in, 0, sizeof in);
    in.op = op;
    return in;
}

static int emit(Method *m, int blk, Inst in, Lat st)
{
    Block *b = &m->block[blk];
    in.dst = m->nval;
    m->stat[m->nval] = st;
    m->nval++;
    b->inst[b->n++] = in;
    return in.dst;
}

static int v_num(Method *m, int blk, double v, int ty)
{
    Inst in = plain(OP_CONST);
    in.ty = ty;
    in.num = v;
    return emit(m, blk, in, lat_num(v, ty));
}

static int v_lit(Method *m, int blk, const char *s)
{
    Inst in = plain(OP_CONST);
    in.ty = T_STRING;
    in.str = s;
    return emit(m, blk, in, lat_lit(s));
}

static int v_bin(Method *m, int blk, int op, int a, int b)
{
    Inst in = plain(op);
    in.a = a;
    in.b = b;
    /* The IR is untyped: the result starts at Any and inference assigns it a type. */
    return emit(m, blk, in, op == OP_LT ? lat_type(T_BOOL) : lat_any());
}

static int v_isint(Method *m, int blk, int a)
{
    Inst in = plain(OP_ISINT);
    in.a = a;
    return emit(m, blk, in, lat_type(T_BOOL));
}

static int v_call(Method *m, int blk, int fn, const int *args, int nargs)
{
    Inst in = plain(OP_CALL);
    in.fn = fn;
    in.nargs = nargs;
    for (int i = 0; i < nargs; i++)
        in.args[i] = args[i];
    return emit(m, blk, in, lat_any());
}

/* Defining a method at a later world age is an instruction, so that the example can say when
 * the definition happens relative to the calls. */
static int v_world(Method *m, int blk, int mid)
{
    Inst in = plain(OP_WORLD);
    in.fn = methods[mid].fn;
    in.a = mid;
    return emit(m, blk, in, lat_type(T_INT));
}

static int v_phi(Method *m, int blk, int n)
{
    Inst in = plain(OP_PHI);
    in.nphi = n;
    for (int i = 0; i < n; i++) {
        in.phi_val[i] = -1;
        in.phi_blk[i] = -1;
    }
    int dst = emit(m, blk, in, lat_bot());
    m->phi_where[dst] = blk;
    m->phi_index[dst] = m->block[blk].n - 1;
    for (int b = 0; b < MAXB; b++)
        m->phi_at[dst][b] = -1;
    return dst;
}

/* A phi entry is the value it carries on the edge from `pred`, which is also where the
 * interpreter and inference look it up, so no search by block number is needed. */
static void phi_set(Method *m, int dst, int k, int val, int pred)
{
    Inst *in = &m->block[m->phi_where[dst]].inst[m->phi_index[dst]];
    in->phi_val[k] = val;
    in->phi_blk[k] = pred;
    m->phi_at[dst][pred] = val;
}

static void blk_goto(Method *m, int blk, int to)
{
    m->block[blk].term = TM_GOTO;
    m->block[blk].succ[0] = to;
}

static void blk_br(Method *m, int blk, int cond, int t, int f)
{
    m->block[blk].term = TM_BR;
    m->block[blk].cond = cond;
    m->block[blk].succ[0] = t;
    m->block[blk].succ[1] = f;
}

static void blk_ret(Method *m, int blk, int v)
{
    m->block[blk].term = TM_RET;
    m->block[blk].ret = v;
}

static int is_phi(const Inst *in)
{
    return in->op == OP_PHI;
}

static void inst_str(const Inst *in, char *out)
{
    switch (in->op) { // GCOVR_EXCL_BR_LINE: every op code has a case
    case OP_CONST:
        if (in->str != NULL)
            sprintf(out, "%%%d = const \"%s\"", in->dst, in->str);
        else
            sprintf(out, "%%%d = const %g", in->dst, in->num);
        break;
    case OP_ADD:
        sprintf(out, "%%%d = add %%%d, %%%d", in->dst, in->a, in->b);
        break;
    case OP_SUB:
        sprintf(out, "%%%d = sub %%%d, %%%d", in->dst, in->a, in->b);
        break;
    case OP_MUL:
        sprintf(out, "%%%d = mul %%%d, %%%d", in->dst, in->a, in->b);
        break;
    case OP_LT:
        sprintf(out, "%%%d = lt %%%d, %%%d", in->dst, in->a, in->b);
        break;
    case OP_ISINT:
        sprintf(out, "%%%d = isint %%%d", in->dst, in->a);
        break;
    case OP_CALL:
        sprintf(out, "%%%d = call @%s(", in->dst, fn_names[in->fn]);
        for (int i = 0; i < in->nargs; i++) {
            char arg[16];
            sprintf(arg, "%s%%%d", i == 0 ? "" : ", ", in->args[i]);
            strcat(out, arg);
        }
        strcat(out, ")");
        break;
    case OP_WORLD:
        sprintf(out, "%%%d = define @%s#%d", in->dst, fn_names[in->fn], in->a + 1);
        break;
    case OP_PHI:
        sprintf(out, "%%%d = phi", in->dst);
        for (int i = 0; i < in->nphi; i++) {
            char entry[48];
            sprintf(entry, "%s[ %%%d from block %d ]", i == 0 ? "" : ",", in->phi_val[i],
                    in->phi_blk[i]);
            strcat(out, entry);
        }
        break;
    }
}

static void stage_ir(void)
{
    fprintf(stderr, "== stage_ir ==\n");
    for (int f = 0; f < nfn; f++) {
        fprintf(stderr, "generic function @%s\n", fn_names[f]);
        for (int i = 0; i < nmeth; i++) {
            Method *m = &methods[i];
            if (m->fn != f)
                continue;
            fprintf(stderr, "  method %s#%d sig(", fn_names[m->fn], m->id + 1);
            for (int k = 0; k < m->nsig; k++)
                fprintf(stderr, "%s%s", k == 0 ? "" : ", ", ty_name(m->sig[k]));
            fprintf(stderr, ")");
            if (m->builtin) {
                fprintf(stderr, " builtin, no body\n");
                continue;
            }
            fprintf(stderr, "\n");
            for (int p = 0; p < m->nparam; p++)
                fprintf(stderr, "    param %%%d : %s\n", p, ty_name(m->sig[p]));
            for (int b = 0; b < m->nblock; b++) {
                Block *bb = &m->block[b];
                fprintf(stderr, "    block %d\n", b);
                for (int k = 0; k < bb->n; k++) {
                    char line[160];
                    char st[96];
                    inst_str(&bb->inst[k], line);
                    lat_str(m->stat[bb->inst[k].dst], st);
                    fprintf(stderr, "      %s : %s\n", line, st);
                }
                if (bb->term == TM_GOTO) {
                    fprintf(stderr, "      goto block %d\n", bb->succ[0]);
                } else if (bb->term == TM_BR) {
                    fprintf(stderr, "      br %%%d, block %d, block %d\n", bb->cond, bb->succ[0],
                            bb->succ[1]);
                } else {
                    fprintf(stderr, "      ret %%%d\n", bb->ret);
                }
            }
        }
    }
}

/* ---------------------------------------------------------------------------------------- */
/* The examples                                                                             */
/* ---------------------------------------------------------------------------------------- */

static void build_hello(void)
{
    Method *m = add_method("main", NULL, 0, 0, 0);
    int s = v_lit(m, 0, "Hello, world!");
    int args[1];
    args[0] = s;
    int r = v_call(m, 0, fn_id("print"), args, 1);
    blk_ret(m, 0, r);
}

static void build_arithmetic(void)
{
    Method *m = add_method("main", NULL, 0, 0, 0);
    int a = v_num(m, 0, 2, T_INT);
    int b = v_num(m, 0, 3, T_INT);
    int c = v_bin(m, 0, OP_ADD, a, b);
    int d = v_num(m, 0, 4, T_INT);
    int e = v_bin(m, 0, OP_MUL, c, d);
    int f = v_num(m, 0, 6, T_INT);
    int g = v_bin(m, 0, OP_SUB, e, f);
    int args[1];
    args[0] = g;
    int r = v_call(m, 0, fn_id("print"), args, 1);
    blk_ret(m, 0, r);
}

/* Both branches are decided by a constant, so inference prunes one arm each, as `typeinf_local`
 * does when a branch is decided by a constant. */
static void build_branch(void)
{
    Method *m = add_method("main", NULL, 0, 0, 0);
    int a = v_num(m, 0, 3, T_INT);
    int b = v_num(m, 0, 5, T_INT);
    int no = v_bin(m, 0, OP_LT, b, a);
    int bad = new_block(m);
    int ok = new_block(m);
    blk_br(m, 0, no, bad, ok);
    int args[1];
    args[0] = a;
    int br = v_call(m, bad, fn_id("print"), args, 1);
    blk_ret(m, bad, br);
    int c = v_bin(m, ok, OP_LT, a, b);
    int t = new_block(m);
    int f = new_block(m);
    blk_br(m, ok, c, t, f);
    args[0] = b;
    int r1 = v_call(m, t, fn_id("print"), args, 1);
    blk_ret(m, t, r1);
    args[0] = a;
    int r2 = v_call(m, f, fn_id("print"), args, 1);
    blk_ret(m, f, r2);
}

/* `fact` has two methods of different arity, so a dispatch on one argument has to reject the
 * two-argument method, and the recursive call carries the accumulator. */
static void build_call(void)
{
    int sig1[1] = {T_INT};
    Method *wrap = add_method("fact", sig1, 1, 1, 0);
    int one0 = v_num(wrap, 0, 1, T_INT);
    int args1[2];
    args1[0] = 0;
    args1[1] = one0;
    int w = v_call(wrap, 0, fn_id("fact"), args1, 2);
    blk_ret(wrap, 0, w);

    int sig2[2] = {T_INT, T_INT};
    Method *fact = add_method("fact", sig2, 2, 2, 0);
    int two = v_num(fact, 0, 2, T_INT);
    int c = v_bin(fact, 0, OP_LT, 0, two);
    int t = new_block(fact);
    int f = new_block(fact);
    blk_br(fact, 0, c, t, f);
    blk_ret(fact, t, 1);
    int one = v_num(fact, f, 1, T_INT);
    int n1 = v_bin(fact, f, OP_SUB, 0, one);
    int p = v_bin(fact, f, OP_MUL, 1, 0);
    int args2[2];
    args2[0] = n1;
    args2[1] = p;
    int r = v_call(fact, f, fn_id("fact"), args2, 2);
    blk_ret(fact, f, r);

    Method *m = add_method("main", NULL, 0, 0, 0);
    int five = v_num(m, 0, 5, T_INT);
    int args[1];
    args[0] = five;
    int v = v_call(m, 0, fn_id("fact"), args, 1);
    args[0] = v;
    int pr = v_call(m, 0, fn_id("print"), args, 1);
    blk_ret(m, 0, pr);
}

/* The phi of `i` starts as a Const, so the guard joins a constant bound against a constant and
 * then against the widened type of the phi. */
static void build_loop(void)
{
    Method *m = add_method("main", NULL, 0, 0, 0);
    int zero = v_num(m, 0, 0, T_INT);
    int ten = v_num(m, 0, 10, T_INT);
    int one = v_num(m, 0, 1, T_INT);
    int hdr = new_block(m);
    int body = new_block(m);
    int done = new_block(m);
    blk_goto(m, 0, hdr);

    int sum = v_phi(m, hdr, 2);
    int i = v_phi(m, hdr, 2);
    int c = v_bin(m, hdr, OP_LT, zero, i);
    blk_br(m, hdr, c, body, done);

    int sum2 = v_bin(m, body, OP_ADD, sum, i);
    int i2 = v_bin(m, body, OP_SUB, i, one);
    blk_goto(m, body, hdr);
    phi_set(m, sum, 0, zero, 0);
    phi_set(m, sum, 1, sum2, body);
    phi_set(m, i, 0, ten, 0);
    phi_set(m, i, 1, i2, body);

    int args[1];
    args[0] = sum;
    int r = v_call(m, done, fn_id("print"), args, 1);
    blk_ret(m, done, r);
}

/* value is 2 on one arm and 2.75 on the other, so its return type is Union{Int, Float}, and a
 * type test on it narrows each arm to one member before `bump` is called, which specializes
 * `bump` once for Int and once for Float. */
static void build_union(void)
{
    int bsig[1] = {T_BOOL};
    Method *val = add_method("value", bsig, 1, 1, 0);
    int t = new_block(val);
    int f = new_block(val);
    blk_br(val, 0, 0, t, f);
    int two = v_num(val, t, 2, T_INT);
    blk_ret(val, t, two);
    int x = v_num(val, f, 1, T_INT);
    int quarter = v_num(val, f, 0.25, T_FLOAT);
    int sum = v_bin(val, f, OP_ADD, x, quarter);
    int product = v_bin(val, f, OP_MUL, x, quarter);
    int rest = v_bin(val, f, OP_SUB, sum, product);
    int diff = v_bin(val, f, OP_SUB, x, quarter);
    int four = v_num(val, f, 4, T_INT);
    int twice = v_bin(val, f, OP_MUL, product, four);
    int halves = v_bin(val, f, OP_ADD, rest, twice);
    int res = v_bin(val, f, OP_ADD, halves, diff);
    blk_ret(val, f, res);

    /* One method per member of the union, so the test picks the method, and a call on a value
     * inferred as Bottom has both methods applicable and no argument type to order them. */
    int isig[1] = {T_INT};
    Method *bi = add_method("bump", isig, 1, 1, 0);
    int one_i = v_num(bi, 0, 1, T_INT);
    int ri = v_bin(bi, 0, OP_ADD, 0, one_i);
    blk_ret(bi, 0, ri);

    int fsig[1] = {T_FLOAT};
    Method *bf = add_method("bump", fsig, 1, 1, 0);
    int one_f = v_num(bf, 0, 1.0, T_FLOAT);
    int rf = v_bin(bf, 0, OP_ADD, 0, one_f);
    blk_ret(bf, 0, rf);

    Method *m = add_method("main", NULL, 0, 0, 0);
    int zero = v_num(m, 0, 0.0, T_FLOAT);
    int start = v_num(m, 0, 1, T_INT);
    int five = v_num(m, 0, 5, T_INT);
    int three2 = v_num(m, 0, 3, T_INT);
    int step = v_num(m, 0, 1, T_INT);
    int hdr = new_block(m);
    int body = new_block(m);
    int yes = new_block(m);
    int no = new_block(m);
    int back = new_block(m);
    int done = new_block(m);
    blk_goto(m, 0, hdr);

    int total = v_phi(m, hdr, 2);
    int i = v_phi(m, hdr, 2);
    int yz = v_phi(m, back, 2);
    int c = v_bin(m, hdr, OP_LT, i, five);
    blk_br(m, hdr, c, body, done);

    int cond = v_bin(m, body, OP_LT, i, three2);
    int args[1];
    args[0] = cond;
    int v = v_call(m, body, fn_id("value"), args, 1);
    int isint = v_isint(m, body, v);
    int next = v_bin(m, body, OP_ADD, i, step);
    blk_br(m, body, isint, yes, no);

    args[0] = v;
    int y = v_call(m, yes, fn_id("bump"), args, 1);
    blk_goto(m, yes, back);
    int z = v_call(m, no, fn_id("bump"), args, 1);
    blk_goto(m, no, back);
    int total2 = v_bin(m, back, OP_ADD, total, yz);
    blk_goto(m, back, hdr);
    phi_set(m, yz, 0, y, yes);
    phi_set(m, yz, 1, z, no);
    phi_set(m, total, 0, zero, 0);
    phi_set(m, total, 1, total2, back);
    phi_set(m, i, 0, start, 0);
    phi_set(m, i, 1, next, back);

    /* A test that is known to be false: its true arm is still inferred, with the tested value
     * narrowed to Bottom, so the call there has no argument type to dispatch on. */
    int other = v_num(m, done, 2.5, T_FLOAT);
    int test = v_isint(m, done, other);
    int empty = new_block(m);
    int halt = new_block(m);
    blk_br(m, done, test, empty, halt);
    int args3[1];
    args3[0] = other;
    int q = v_call(m, empty, fn_id("bump"), args3, 1);
    (void)q;
    blk_goto(m, empty, halt);
    int args2[1];
    args2[0] = total;
    int pr = v_call(m, halt, fn_id("print"), args2, 1);
    blk_ret(m, halt, pr);
}

/* area(x::Any) is inferred and cached, then area(x::Int) is defined at a later world age: the
 * cache entry for an Int call is invalidated, the next Int call infers the new method, and a
 * Float call keeps the old one. */
static void build_worldage(void)
{
    int asig[1] = {T_ANY};
    Method *any = add_method("area", asig, 1, 1, 0);
    int ten = v_num(any, 0, 10, T_INT);
    blk_ret(any, 0, ten);

    int isig[1] = {T_INT};
    Method *in = add_method("area", isig, 1, 1, 0);
    int hundred = v_num(in, 0, 100, T_INT);
    blk_ret(in, 0, hundred);
    in->world = 0;
    in->def_world = 2;

    Method *m = add_method("main", NULL, 0, 0, 0);
    int three = v_num(m, 0, 3, T_INT);
    int half = v_num(m, 0, 2.5, T_FLOAT);
    int args[1];
    args[0] = three;
    int a = v_call(m, 0, fn_id("area"), args, 1);
    args[0] = a;
    int p1 = v_call(m, 0, fn_id("print"), args, 1);
    /* A Float call before the redefinition: the new Int method does not capture its instance. */
    args[0] = half;
    int pre = v_call(m, 0, fn_id("area"), args, 1);
    (void)pre;
    v_world(m, 0, in->id);
    args[0] = three;
    int b = v_call(m, 0, fn_id("area"), args, 1);
    args[0] = b;
    int p2 = v_call(m, 0, fn_id("print"), args, 1);
    args[0] = half;
    int c = v_call(m, 0, fn_id("area"), args, 1);
    args[0] = c;
    int p3 = v_call(m, 0, fn_id("print"), args, 1);
    (void)p1;
    (void)p2;
    blk_ret(m, 0, p3);
}/* ---------------------------------------------------------------------------------------- */
/* Dispatch, inference and the specialization cache                                         */
/* ---------------------------------------------------------------------------------------- */

#define MAXINST 32
#define WORLD_END 1000000

typedef struct {
    int id;
    int mid;
    int nargs;
    Lat args[MAXA];
    Lat ret;
    Lat vtype[MAXV];
    Lat entry[MAXB][MAXV];
    int reach[MAXB];
    int rounds;
    int valid_from;
    int valid_to;
} Instance;

static Instance insts[MAXINST];
static int ninst;

static int cur_world = 1;
static long n_rounds;
static int n_specializations;
static long n_hits;
static long n_misses;

static int sig_leq(const Method *a, const Method *b, int n)
{
    for (int i = 0; i < n; i++)
        if (!lat_leq(sig_lat(a->sig[i]), sig_lat(b->sig[i])))
            return 0;
    return 1;
}

static int method_applicable(const Method *m, const Lat *args, int nargs)
{
    if (m->nsig != nargs)
        return 0;
    for (int i = 0; i < nargs; i++)
        if (!lat_leq(args[i], sig_lat(m->sig[i])))
            return 0;
    return 1;
}

/* The most specific method that is installed at `world`. A method is more specific when its
 * signature is below the other one, which is how find_method_matches orders them. Methods with
 * equal signatures are not used by the examples, so a tie keeps the earlier definition. */
static Method *dispatch_method(int fn, const Lat *args, int nargs, int world)
{
    Method *best = NULL;
    for (int i = 0; i < nmeth; i++) {
        Method *m = &methods[i];
        if (m->fn != fn || m->world == 0)
            continue;
        if (m->world > world)
            continue;
        if (!method_applicable(m, args, nargs))
            continue;
        if (best == NULL || sig_leq(m, best, nargs))
            best = m;
    }
    return best;
}

static int inst_same_key(const Instance *in, const Lat *args, int nargs)
{
    for (int i = 0; i < nargs; i++)
        if (!lat_eq(in->args[i], args[i]))
            return 0;
    return 1;
}

static void print_key(int fn, const Lat *args, int nargs, char *out)
{
    char tmp[80];
    sprintf(out, "@%s(", fn_names[fn]);
    for (int i = 0; i < nargs; i++) {
        lat_str(args[i], tmp);
        strcat(out, i == 0 ? "" : ", ");
        strcat(out, tmp);
    }
    strcat(out, ")");
}

static char inval_log[8][160];
static int ninval;

/* Install a method at a world age, as `jl_method_table_insert` does: the counter moves and every
 * specialization of that generic function that the new method now captures is invalidated, which
 * is what `activate_against_methods`/`invalidate_specialization` do. */
static void define_method_at(int mid, int world)
{
    Method *nm = &methods[mid];
    nm->world = world;
    cur_world = world;
    for (int i = 0; i < ninst; i++) {
        Instance *in = &insts[i];
        if (methods[in->mid].fn != nm->fn)
            continue;
        Method *now = dispatch_method(nm->fn, in->args, in->nargs, world);
        if (now->id == in->mid)
            continue;
        in->valid_to = world - 1;
        char key[96];
        print_key(nm->fn, in->args, in->nargs, key);
        snprintf(inval_log[ninval], sizeof inval_log[0],
                 "world %d: define @%s#%d, invalidate instance #%d %s", world, fn_names[nm->fn],
                 mid + 1, in->id + 1, key);
        ninval++;
    }
}

static void infer_body(Instance *in);

/* Specialize one method for one tuple of argument types: create the instance, then infer its
 * body. `typeinf_edge` -> `specialize_method` does the same per MethodInstance. */
static int instantiate(int mid, const Lat *args, int nargs, int world)
{
    Instance *in = &insts[ninst];
    memset(in, 0, sizeof *in);
    in->id = ninst;
    in->mid = mid;
    in->nargs = nargs;
    for (int i = 0; i < nargs; i++)
        in->args[i] = args[i];
    in->ret = lat_bot();
    in->valid_from = world;
    in->valid_to = WORLD_END;
    ninst++;
    n_specializations++;
    infer_body(in);
    return in->id;
}

/* A cache lookup by (generic function, widened argument types) at a world age. A miss dispatches
 * to the most specific method installed at that world, instantiates it and infers its body. */
static int cache_lookup(int fn, const Lat *args, int nargs, int world)
{
    Method *m = dispatch_method(fn, args, nargs, world);
    for (int i = 0; i < ninst; i++) {
        Instance *in = &insts[i];
        char key[160];
        if (methods[in->mid].fn != fn || !inst_same_key(in, args, nargs))
            continue;
        /* An entry from an older world that the new method captured is not reused. */
        if (in->valid_to < world)
            continue;
        n_hits++;
        print_key(fn, args, nargs, key);
        fprintf(stderr, "  lookup %s at world %d: hit instance #%d\n", key, world, in->id + 1);
        return in->id;
    }
    n_misses++;
    {
        char key[160];
        print_key(fn, args, nargs, key);
        fprintf(stderr, "  lookup %s at world %d: miss, dispatch to %s#%d\n", key, world,
                fn_names[fn], m->id + 1);
    }
    int id = instantiate(m->id, args, nargs, world);
    {
        char key[160];
        print_key(fn, args, nargs, key);
        fprintf(stderr, "  cache misses %s at world %d -> instance #%d\n", key, world, id + 1);
    }
    return id;
}

/* The type of one instruction, given the state of the block it runs in. */
static Lat eval_inst(const Lat *cur, const Inst *ins)
{
    if (ins->op == OP_CONST)
        return ins->str != NULL ? lat_lit(ins->str) : lat_num(ins->num, ins->ty);
    if (ins->op == OP_ISINT)
        return lat_cond(ins->a, cur[ins->a], T_INT);
    if (ins->op == OP_CALL) {
        Lat args[MAXA];
        for (int i = 0; i < ins->nargs; i++)
            args[i] = lat_widen(cur[ins->args[i]]);
        int id = cache_lookup(ins->fn, args, ins->nargs, cur_world);
        char key[160];
        char rt[96];
        print_key(ins->fn, args, ins->nargs, key);
        lat_str(insts[id].ret, rt);
        fprintf(stderr, "  call %s -> instance #%d : %s\n", key, id + 1, rt);
        return insts[id].ret;
    }
    if (ins->op == OP_LT) {
        if (cur[ins->a].is_const && cur[ins->b].is_const)
            return lat_num(cur[ins->a].num < cur[ins->b].num, T_BOOL);
        return lat_type(T_BOOL);
    }
    return num_bin(ins->op, cur[ins->a], cur[ins->b]);
}

static int is_phi_dst(const Method *m, int b, int v)
{
    for (int k = 0; k < m->block[b].n; k++)
        if (is_phi(&m->block[b].inst[k]) && m->block[b].inst[k].dst == v)
            return 1;
    return 0;
}

/* The entry state of a block, printed before the block runs: the parameters at the entry block
 * and the phis everywhere else, since those are the values the join produced. */
static void print_entry(const Instance *in, int b)
{
    Method *m = &methods[in->mid];
    fprintf(stderr, "  block %d entry:", b);
    for (int v = 0; v < m->nval; v++) {
        if (is_phi_dst(m, b, v) || (b == 0 && v < m->nparam)) {
            char s[96];
            lat_str(in->entry[b][v], s);
            fprintf(stderr, " %%%d=%s", v, s);
        }
    }
    fprintf(stderr, "\n");
}

/* Join the state of `cur` into the entry state of block `to`, which the edge from `from` reaches.
 * Every value is joined, and a phi takes only the incoming value of this predecessor, which is
 * `update_bbstate!` and `stupdate!`. */
static int merge_into(Instance *in, int to, int from, const Lat *cur)
{
    Method *m = &methods[in->mid];
    int changed = 0;
    for (int v = 0; v < m->nval; v++) {
        if (is_phi_dst(m, to, v))
            continue;
        if (lat_leq(cur[v], in->entry[to][v]))
            continue;
        in->entry[to][v] = tmerge(in->entry[to][v], cur[v]);
        changed = 1;
        char s[96];
        lat_str(in->entry[to][v], s);
        fprintf(stderr, "  tmerge into block %d: %%%d is now %s\n", to, v, s);
    }
    for (int k = 0; k < m->block[to].n; k++) {
        const Inst *ins = &m->block[to].inst[k];
        if (!is_phi(ins))
            continue;
        for (int e = 0; e < ins->nphi; e++) {
            if (ins->phi_blk[e] != from)
                continue;
            Lat val = cur[ins->phi_val[e]];
            if (lat_leq(val, in->entry[to][ins->dst]))
                continue;
            in->entry[to][ins->dst] = tmerge(in->entry[to][ins->dst], val);
            changed = 1;
            char s[96];
            lat_str(in->entry[to][ins->dst], s);
            fprintf(stderr, "  tmerge into block %d: %%%d is now %s\n", to, ins->dst, s);
        }
    }
    if (changed)
        in->reach[to] = 1;
    return changed;
}

/* The worklist to a fixpoint of `typeinf_local`: every round walks the reachable blocks in order
 * and joins the state at each edge, until no entry state moves. */
static void infer_body(Instance *in)
{
    Method *m = &methods[in->mid];
    if (m->builtin) {
        in->ret = lat_type(T_INT);
        return;
    }
    in->reach[0] = 1;
    for (int i = 0; i < in->nargs; i++)
        in->entry[0][i] = in->args[i];
    int changed = 1;
    while (changed) {
        changed = 0;
        in->rounds++;
        n_rounds++;
        cur_world = 1;
        char key[160];
        print_key(m->fn, in->args, in->nargs, key);
        fprintf(stderr, "round %d of %s (instance #%d)\n", in->rounds, key, in->id + 1);
        for (int b = 0; b < m->nblock; b++) {
            if (!in->reach[b])
                continue;
            Lat cur[MAXV];
            memcpy(cur, in->entry[b], sizeof cur);
            print_entry(in, b);
            for (int k = 0; k < m->block[b].n; k++) {
                const Inst *ins = &m->block[b].inst[k];
                Lat t;
                if (is_phi(ins)) {
                    t = in->entry[b][ins->dst];
                } else if (ins->op == OP_WORLD) {
                    if (methods[ins->a].world == 0)
                        define_method_at(ins->a, methods[ins->a].def_world);
                    cur_world = methods[ins->a].world;
                    t = lat_type(T_INT);
                } else {
                    t = eval_inst(cur, ins);
                }
                if (!lat_leq(t, in->vtype[ins->dst])) {
                    char line[160];
                    char s[96];
                    in->vtype[ins->dst] = tmerge(in->vtype[ins->dst], t);
                    changed = 1;
                    inst_str(ins, line);
                    lat_str(in->vtype[ins->dst], s);
                    fprintf(stderr, "  %s : %s\n", line, s);
                }
                cur[ins->dst] = in->vtype[ins->dst];
            }
            Block *bb = &m->block[b];
            if (bb->term == TM_GOTO) {
                if (merge_into(in, bb->succ[0], b, cur))
                    changed = 1;
            } else if (bb->term == TM_BR) {
                Lat c = cur[bb->cond];
                if (c.is_const) {
                    int to = bb->succ[c.num == 0];
                    fprintf(stderr, "  the condition is Const(%s): only block %d follows\n",
                            c.num != 0 ? "true" : "false", to);
                    if (merge_into(in, to, b, cur))
                        changed = 1;
                } else {
                    Lat thens[MAXV];
                    Lat elses[MAXV];
                    memcpy(thens, cur, sizeof thens);
                    memcpy(elses, cur, sizeof elses);
                    if (c.is_cond) {
                        thens[c.cvar] = meet_type(thens[c.cvar], c.then_mask);
                        elses[c.cvar] = meet_type(elses[c.cvar], c.else_mask);
                        char t[96];
                        char f[96];
                        lat_str(thens[c.cvar], t);
                        lat_str(elses[c.cvar], f);
                        fprintf(stderr,
                                "  narrow %%%d to %s on block %d and to %s on block %d\n",
                                c.cvar, t, bb->succ[0], f, bb->succ[1]);
                    }
                    if (merge_into(in, bb->succ[0], b, thens))
                        changed = 1;
                    if (merge_into(in, bb->succ[1], b, elses))
                        changed = 1;
                }
            } else {
                Lat rt = cur[bb->ret];
                if (!lat_leq(rt, in->ret)) {
                    in->ret = tmerge(in->ret, rt);
                    changed = 1;
                    char s[96];
                    lat_str(in->ret, s);
                    fprintf(stderr, "  return is now %s\n", s);
                }
            }
        }
    }
    char key[160];
    char rt[96];
    print_key(m->fn, in->args, in->nargs, key);
    lat_str(in->ret, rt);
    fprintf(stderr, "converged %s -> %s (instance #%d, %d rounds)\n", key, rt, in->id + 1,
            in->rounds);
}
/* ---------------------------------------------------------------------------------------- */
/* The lattice dump                                                                         */
/* ---------------------------------------------------------------------------------------- */

/* Every join the program can form: each concrete type with itself and with every other one, which
 * is the whole table of `tmerge` on this lattice, plus Bottom and Any. Printing it shows the two
 * shapes that matter, a Const with its type and a type with another type. */
static void stage_lattice(void)
{
    Lat pairs[NTYPE][NTYPE];
    fprintf(stderr, "== stage_lattice ==\n");
    fprintf(stderr, "the lattice, from the bottom up:\n");
    fprintf(stderr, "  Bottom                  the empty type, the identity of the join\n");
    fprintf(stderr, "  Int Float Bool String   pairwise disjoint concrete types\n");
    fprintf(stderr, "  Union{A, B}             the join of two concrete types\n");
    fprintf(stderr, "  Const(v)                a value known exactly, of the singleton type of v\n");
    fprintf(stderr, "  Conditional(x, T, F)    a Bool that also narrows x to T on the true arm\n");
    fprintf(stderr, "                          and to F on the false arm\n");
    fprintf(stderr, "  Any                     the top, the join of every concrete type\n");
    fprintf(stderr, "the subtype relation, from the join:\n");
    for (int i = 0; i < NTYPE; i++)
        for (int j = 0; j < NTYPE; j++)
            pairs[i][j] = tmerge(lat_type(i), lat_type(j));
    for (int i = 0; i < NTYPE; i++) {
        char line[128];
        char both[96];
        lat_str(pairs[i][i], both);
        sprintf(line, "  %s = %s", type_names[i], both);
        fprintf(stderr, "%s\n", line);
    }
    fprintf(stderr, "the joins the program can form:\n");
    for (int i = 0; i < NTYPE; i++)
        for (int j = i + 1; j < NTYPE; j++) {
            char a[96];
            char b[96];
            char r[96];
            lat_str(lat_type(i), a);
            lat_str(lat_type(j), b);
            lat_str(pairs[i][j], r);
            fprintf(stderr, "  tmerge(%s, %s) = %s\n", a, b, r);
        }
    fprintf(stderr, "  tmerge(Const(3), Const(4)) = ");
    {
        char r[96];
        lat_str(tmerge(lat_num(3, T_INT), lat_num(4, T_INT)), r);
        fprintf(stderr, "%s\n", r);
    }
    fprintf(stderr, "  tmerge(Const(3), Const(4.5)) = ");
    {
        char r[96];
        lat_str(tmerge(lat_num(3, T_INT), lat_num(4.5, T_FLOAT)), r);
        fprintf(stderr, "%s\n", r);
    }
    {
        char r[96];
        char s[96];
        lat_str(tmerge(lat_bot(), lat_type(T_INT)), r);
        fprintf(stderr, "  tmerge(Bottom, Int) = %s\n", r);
        lat_str(tmerge(lat_type(T_INT), lat_bot()), r);
        fprintf(stderr, "  tmerge(Int, Bottom) = %s\n", r);
        lat_str(lat_widen(lat_num(3, T_INT)), s);
        fprintf(stderr, "  widenconst(Const(3)) = %s\n", s);
        Lat u = tmerge(lat_type(T_INT), lat_type(T_FLOAT));
        lat_str(lat_widen(lat_cond(0, u, T_INT)), s);
        fprintf(stderr, "  widenconst(Conditional(%%0, Int, Float)) = %s\n", s);
    }
    fprintf(stderr, "the method table, by world age:\n");
    for (int w = 1; w < nmeth + 2; w++) {
        int any = 0;
        for (int i = 0; i < nmeth; i++) {
            Method *m = &methods[i];
            if (m->world != w)
                continue;
            if (!any)
                fprintf(stderr, "  world %d:\n", w);
            any = 1;
            fprintf(stderr, "    %s#%d sig(", fn_names[m->fn], m->id + 1);
            for (int k = 0; k < m->nsig; k++)
                fprintf(stderr, "%s%s", k == 0 ? "" : ", ", ty_name(m->sig[k]));
            fprintf(stderr, ")\n");
        }
    }
    for (int i = 0; i < nmeth; i++)
        if (methods[i].world == 0)
            fprintf(stderr, "  not installed yet, at world %d: %s#%d\n", methods[i].def_world,
                    fn_names[methods[i].fn], i + 1);
}

/* ---------------------------------------------------------------------------------------- */
/* The cache dump                                                                           */
/* ---------------------------------------------------------------------------------------- */

static void stage_cache(void)
{
    fprintf(stderr, "== stage_cache ==\n");
    fprintf(stderr, "instances, keyed by generic function and the widened argument types:\n");
    for (int i = 0; i < ninst; i++) {
        Instance *in = &insts[i];
        char key[160];
        char rt[96];
        char until[32];
        print_key(methods[in->mid].fn, in->args, in->nargs, key);
        lat_str(in->ret, rt);
        if (in->valid_to == WORLD_END)
            strcpy(until, "end");
        else
            sprintf(until, "world %d", in->valid_to);
        fprintf(stderr, "  instance #%d %s -> %s, from %s#%d, valid at world %d to %s\n", i + 1,
                key, rt, fn_names[methods[in->mid].fn], in->mid + 1, in->valid_from, until);
    }
    for (int i = 0; i < ninval; i++)
        fprintf(stderr, "  %s\n", inval_log[i]);
    fprintf(stderr, "%d instances, %ld cache hits, %ld misses\n", n_specializations, n_hits,
            n_misses);
}

/* ---------------------------------------------------------------------------------------- */
/* Running the specialized instances                                                        */
/* ---------------------------------------------------------------------------------------- */

typedef struct {
    int ty;
    double num;
    const char *str;
} Val;

static const char *run_fn;

static Val v_int(double v)
{
    Val r;
    r.ty = T_INT;
    r.num = v;
    r.str = NULL;
    return r;
}

static Val v_float(double v)
{
    Val r;
    r.ty = T_FLOAT;
    r.num = v;
    r.str = NULL;
    return r;
}

static Val v_bool(int b)
{
    Val r;
    r.ty = T_BOOL;
    r.num = b != 0;
    r.str = NULL;
    return r;
}

static Val v_string(const char *s)
{
    Val r;
    r.ty = T_STRING;
    r.num = 0;
    r.str = s;
    return r;
}

static void val_print(Val v)
{
    if (v.str != NULL)
        printf("%s\n", v.str);
    else
        printf("%g\n", v.num);
}

static Val run_value(int inst_id, const Val *argv, int nargs);

/* A call while running goes through the same cache as inference, so a call the compiler already
 * specialized is a hit and a call it did not is specialized then. */
static Val run_call(int fn, Val *args, int nargs)
{
    Lat at[MAXA];
    for (int i = 0; i < nargs; i++)
        at[i] = lat_widen(lat_type(args[i].ty));
    int id = cache_lookup(fn, at, nargs, cur_world);
    if (methods[insts[id].mid].builtin) {
        for (int i = 0; i < nargs; i++)
            val_print(args[i]);
        return v_int(0);
    }
    return run_value(id, args, nargs);
}

/* Interpret one instantiated method, following the terminators from its entry block. */
static Val run_value(int inst_id, const Val *argv, int nargs)
{
    Instance *in = &insts[inst_id];
    Method *m = &methods[in->mid];
    Val env[MAXV];
    int blk = 0;
    int pred = -1;
    memset(env, 0, sizeof env);
    for (int i = 0; i < nargs; i++)
        env[i] = argv[i];
    for (;;) {
        Block *bb = &m->block[blk];
        for (int k = 0; k < bb->n; k++) {
            const Inst *ins = &bb->inst[k];
            Val a;
            Val b;
            switch (ins->op) {
            case OP_CONST:
                env[ins->dst] = ins->str != NULL ? v_string(ins->str)
                                                 : (ins->ty == T_FLOAT ? v_float(ins->num)
                                                                       : v_int(ins->num));
                break;
            case OP_ADD:
                a = env[ins->a];
                b = env[ins->b];
                env[ins->dst] = a.ty == T_FLOAT || b.ty == T_FLOAT ? v_float(a.num + b.num)
                                                                  : v_int(a.num + b.num);
                break;
            case OP_SUB:
                a = env[ins->a];
                b = env[ins->b];
                env[ins->dst] = a.ty == T_FLOAT || b.ty == T_FLOAT ? v_float(a.num - b.num)
                                                                  : v_int(a.num - b.num);
                break;
            case OP_MUL:
                a = env[ins->a];
                b = env[ins->b];
                env[ins->dst] = a.ty == T_FLOAT || b.ty == T_FLOAT ? v_float(a.num * b.num)
                                                                  : v_int(a.num * b.num);
                break;
            case OP_LT:
                env[ins->dst] = v_bool(env[ins->a].num < env[ins->b].num);
                break;
            case OP_ISINT:
                env[ins->dst] = v_bool(env[ins->a].ty == T_INT);
                break;
            case OP_PHI:
                env[ins->dst] = env[m->phi_at[ins->dst][pred]];
                break;
            case OP_WORLD:
                cur_world = methods[ins->a].world;
                fprintf(stderr, "  %s: @%s#%d takes effect at world %d\n", run_fn,
                        fn_names[methods[ins->a].fn], ins->a + 1, cur_world);
                env[ins->dst] = v_int(cur_world);
                break;
            default: {
                Val av[MAXA];
                for (int i = 0; i < ins->nargs; i++)
                    av[i] = env[ins->args[i]];
                env[ins->dst] = run_call(ins->fn, av, ins->nargs);
                break;
            }
            }
        }
        if (bb->term == TM_GOTO) {
            pred = blk;
            blk = bb->succ[0];
        } else if (bb->term == TM_BR) {
            pred = blk;
            blk = bb->succ[env[bb->cond].num == 0];
        } else {
            return env[bb->ret];
        }
    }
}

static int main_instance;

static void stage_run(void)
{
    fprintf(stderr, "== stage_run ==\n");
    fprintf(stderr, "running instance #%d @main()\n", main_instance + 1);
    cur_world = 1;
    run_value(main_instance, NULL, 0);
    fprintf(stderr, "%d instances, %ld inference rounds, %ld cache hits, %ld misses\n",
            n_specializations, n_rounds, n_hits, n_misses);
}

/* ---------------------------------------------------------------------------------------- */
/* The driver                                                                               */
/* ---------------------------------------------------------------------------------------- */

/* Infer the entry point: the cache lookup dispatches and specializes `@main()`, and the body's
 * inference is the dump. */
static void stage_infer(void)
{
    fprintf(stderr, "== stage_infer ==\n");
    Lat no_args[MAXA];
    memset(no_args, 0, sizeof no_args);
    main_instance = cache_lookup(fn_id("main"), no_args, 0, cur_world);
}

typedef struct {
    const char *name;
    void (*build)(void);
} Example;

static const Example examples[] = {
    {"hello", build_hello},
    {"arithmetic", build_arithmetic},
    {"branch", build_branch},
    {"call", build_call},
    {"loop", build_loop},
    {"union", build_union},
    {"worldage", build_worldage},
};

static const Example *find_example(const char *name)
{
    for (size_t i = 0; i < sizeof examples / sizeof examples[0]; i++)
        if (strcmp(examples[i].name, name) == 0)
            return &examples[i];
    return NULL;
}

int main(int argc, char **argv)
{
    const Example *ex;
    if (argc < 2 || (ex = find_example(argv[1])) == NULL) {
        fprintf(stderr, "usage: a.out <example> [code.bin]\n");
        return 2;
    }
    /* print is the one builtin, so that every example can write its result. */
    int psig[1] = {T_ANY};
    add_method("print", psig, 1, 1, 1);
    ex->build();

    stage_ir();
    stage_lattice();

    stage_infer();

    stage_cache();

    run_fn = "run";
    stage_run();
    return 0;
}