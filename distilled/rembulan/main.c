/*
 * rembulan: resumable functions and a type fixpoint, distilled from Rembulan.
 *
 * Rembulan compiles Lua 5.3 to JVM bytecode through a small CFG IR. Two things in it are worth
 * keeping. The first is that every compiled Lua function has two entry points: `invoke` starts it,
 * and `resume` re-enters it after a coroutine switch. A pause throws a control exception that
 * every frame on the call stack catches, saving its live slots into a snapshot and rethrowing, so
 * a yield unwinds the Java stack and a resume rebuilds it. The second is a type analysis over a
 * small lattice that runs together with branch inlining to a fixed point: when a branch tests a
 * value whose type is a known literal or a known concrete type, the other arm is dropped, which
 * removes work from the generated code.
 *
 * This entry keeps the IR, the type analysis and branch inlining, and the invoke/resume split.
 * Each example is a hardcoded IR next to a Lua program that prints the same output. There is no
 * parser, no JVM and no ASM: a small interpreter plays the part of the generated Java classes,
 * with an explicit frame stack that is saved on a yield and restored on a resume.
 *
 * Usage: ./a.out <example> [code.bin]
 *   stdout is the program's output, stderr the IR after each stage. The code.bin argument is
 *   accepted and ignored, because the two entry points are interpreted rather than emitted.
 *
 * Stages:
 *   stage_ir      every function as a CFG: blocks, phi loads and stores, var loads and stores,
 *                 constants, arithmetic, calls, branches, returns and yield
 *   stage_types   the type lattice iterated to a fixpoint, the phi merges and var merges that
 *                 make the first round change, and every branch inlined because its condition
 *                 type is known
 *   stage_resume  split each function at every suspend point into an invoke entry and a resume
 *                 entry, the slots live across each suspend point, the saved-frame layout and
 *                 the resume switch on the saved block
 *   stage_run     invoke and resume the functions with a scheduler, print the yields and count
 *                 blocks, inlined branches, suspend points, resumes and saved slots
 */

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_FUNCS 8
#define MAX_BLOCKS 64
#define MAX_INSTR 32
#define MAX_VALS 48
#define MAX_VARS 10
#define MAX_PHIS 6
#define MAX_SLOTS (MAX_VALS + MAX_VARS + MAX_PHIS)
#define MAX_ARGS 3
#define MAX_FRAMES 64

_Static_assert(MAX_SLOTS <= 64, "the saved-slot mask is one uint64_t");

/* ---------------------------------------------------------------------------------------- */
/* The type lattice                                                                         */
/* ---------------------------------------------------------------------------------------- */

/* Bottom is the identity of the join; a literal carries its value; Dynamic is the top. The
 * concrete kinds are disjoint, so a join of two different kinds is Dynamic. TY_FUNC carries the
 * function it names, which is how a call gets the result type of its callee. */
typedef enum {
    TY_BOTTOM, TY_NIL, TY_BOOL, TY_INT, TY_STR, TY_FUNC, TY_DYNAMIC
} TypeKind;

typedef struct {
    TypeKind kind;
    int lit;
    long ival;      /* the value of a literal, or the index of a function value */
    const char *sval;
} Type;

static const char *const kind_names[] = {
    "bottom", "nil", "bool", "int", "str", "func", "any"
};

static Type type_mk(TypeKind k)
{
    Type t;
    memset(&t, 0, sizeof t);
    t.kind = k;
    return t;
}

static Type type_bottom(void) { return type_mk(TY_BOTTOM); }
static Type type_nil(void) { return type_mk(TY_NIL); }
static Type type_bool(void) { return type_mk(TY_BOOL); }
static Type type_int(void) { return type_mk(TY_INT); }
static Type type_dynamic(void) { return type_mk(TY_DYNAMIC); }

static Type type_bool_lit(int v)
{
    Type t = type_mk(TY_BOOL);
    t.lit = 1;
    t.ival = v != 0;
    return t;
}

static Type type_int_lit(long v)
{
    Type t = type_mk(TY_INT);
    t.lit = 1;
    t.ival = v;
    return t;
}

static Type type_str_lit(const char *s)
{
    Type t = type_mk(TY_STR);
    t.lit = 1;
    t.sval = s;
    return t;
}

static Type type_func(int idx)
{
    Type t = type_mk(TY_FUNC);
    t.ival = idx;
    return t;
}

static int type_equal(Type a, Type b);

/* The caller always passes the accumulated type first, so Bottom on the left is the only
 * identity case that arises. Two literals of the same kind keep their value only while they
 * agree; otherwise the join is the concrete kind, which is what makes a variable assigned 1 on
 * one path and 10 on the other come out as int. */
static Type type_join(Type a, Type b)
{
    if (a.kind == TY_BOTTOM)
        return b;
    if (a.kind != b.kind)
        return type_dynamic();
    if (a.lit && b.lit)
        return type_equal(a, b) ? a : type_mk(a.kind);
    return type_mk(a.kind);
}

static int type_equal(Type a, Type b)
{
    if (a.kind != b.kind)
        return 0;
    if (a.lit != b.lit)
        return 0;
    if (!a.lit)
        return 1;
    if (a.kind == TY_STR)
        return strcmp(a.sval, b.sval) == 0;
    return a.ival == b.ival;
}

/* ---------------------------------------------------------------------------------------- */
/* Values and the IR                                                                        */
/* ---------------------------------------------------------------------------------------- */

typedef enum { V_NIL, V_BOOL, V_INT, V_STR, V_FUNC } ValueKind;

typedef struct {
    ValueKind kind;
    long i;
    const char *s;
    int fn;
} Value;

static Value value_nil(void)
{
    Value v;
    memset(&v, 0, sizeof v);
    v.kind = V_NIL;
    return v;
}

static Value value_bool(int b)
{
    Value v = value_nil();
    v.kind = V_BOOL;
    v.i = b != 0;
    return v;
}

static Value value_int(long n)
{
    Value v = value_nil();
    v.kind = V_INT;
    v.i = n;
    return v;
}

static Value value_str(const char *s)
{
    Value v = value_nil();
    v.kind = V_STR;
    v.s = s;
    return v;
}

static Value value_fn(int idx)
{
    Value v = value_nil();
    v.kind = V_FUNC;
    v.fn = idx;
    return v;
}

typedef enum {
    I_CONST, I_ADD, I_SUB, I_MUL, I_LT, I_LE,
    I_VARLOAD, I_VARSTORE, I_PHILOAD, I_PHISTORE, I_CALL, I_YIELD
} InstrKind;

typedef struct {
    InstrKind kind;
    int dest;      /* val defined by CONST, arithmetic, VARLOAD, PHILOAD and CALL */
    int a;         /* left operand, or source of VARSTORE and PHISTORE */
    int b;         /* right operand */
    int var;
    int phi;
    int args[MAX_ARGS];
    int nargs;
    Value kon;
    int state;     /* resume state, filled in by stage_resume */
} Instr;

typedef enum { TERM_JMP, TERM_BRANCH, TERM_RET } TermKind;

typedef struct {
    int id;
    Instr body[MAX_INSTR];
    int nbody;
    TermKind term;
    int target;
    int target2;
    int cond;
    int rets[MAX_ARGS];
    int nrets;
} Block;

typedef struct {
    int state;
    int block;
    int instr;
    int cont;
    int is_call;
    uint64_t saved;
    int nsaved;
} Susp;

typedef struct {
    const char *name;
    int nparams;
    int nvals;
    int nvars;
    int nphis;
    int nblocks;
    Block blocks[MAX_BLOCKS];
    Type result;

    Type var_entry[MAX_BLOCKS][MAX_VARS];
    Type val_type[MAX_VALS];
    Type phi_type[MAX_PHIS];

    int reachable[MAX_BLOCKS];
    int succs[MAX_BLOCKS][2];
    int nsuccs[MAX_BLOCKS];
    int preds[MAX_BLOCKS][MAX_BLOCKS];
    int npreds[MAX_BLOCKS];

    Susp susp[MAX_BLOCKS];
    int nsusp;
    int frame_size;

    uint64_t phi_load_blocks[MAX_PHIS];
    int phi_store_src[MAX_PHIS][MAX_BLOCKS];
} Func;

static Func funcs[MAX_FUNCS];
static int nfuncs;
static long branches_inlined;
static int merge_trace;
static int total_blocks;
static int total_susp;
static int total_saved;

static void emit(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

static void print_type(Type t)
{
    switch (t.kind) {
    case TY_BOTTOM:
        emit("bottom");
        return;
    case TY_NIL:
        emit("nil");
        return;
    case TY_DYNAMIC:
        emit("any");
        return;
    case TY_FUNC:
        emit("fn %s", t.ival < 0 ? "print" : funcs[t.ival].name);
        return;
    default:
        break;
    }
    emit("%s", kind_names[t.kind]);
    if (!t.lit)
        return;
    if (t.kind == TY_BOOL) {
        emit("(%s)", t.ival ? "true" : "false");
        return;
    }
    if (t.kind == TY_INT) {
        emit("(%ld)", t.ival);
        return;
    }
    emit("(\"%s\")", t.sval);
}

static Type type_of_const(Value v)
{
    switch (v.kind) {
    case V_NIL:
        return type_nil();
    case V_BOOL:
        return type_bool_lit((int)v.i);
    case V_INT:
        return type_int_lit(v.i);
    case V_STR:
        return type_str_lit(v.s);
    default:
        return type_func(v.fn);
    }
}

/* Lua truthiness of a known type: nil is false, a boolean literal is its value, a boolean with
 * an unknown value and the dynamic type are unknown, and every other type is true. */
static int type_truth(Type t)
{
    switch (t.kind) {
    case TY_NIL:
        return 0;
    case TY_BOOL:
        return t.lit ? (int)t.ival : -1;
    case TY_DYNAMIC:
        return -1;
    default:
        return 1;
    }
}

static Type binop_type(InstrKind kind, Type l, Type r)
{
    int cmp = kind == I_LT || kind == I_LE;

    if (l.kind == TY_INT && r.kind == TY_INT) {
        if (l.lit && r.lit) {
            if (kind == I_LT)
                return type_bool_lit(l.ival < r.ival);
            if (kind == I_LE)
                return type_bool_lit(l.ival <= r.ival);
            if (kind == I_ADD)
                return type_int_lit(l.ival + r.ival);
            if (kind == I_SUB)
                return type_int_lit(l.ival - r.ival);
            return type_int_lit(l.ival * r.ival);
        }
        return cmp ? type_bool() : type_int();
    }
    return cmp ? type_bool() : type_dynamic();
}

/* ---------------------------------------------------------------------------------------- */
/* Building the hardcoded IR                                                                */
/* ---------------------------------------------------------------------------------------- */

static void add_func(const char *name, int nparams, Type result)
{
    Func *f = &funcs[nfuncs];
    memset(f, 0, sizeof *f);
    f->name = name;
    f->nparams = nparams;
    f->nvars = nparams;
    f->nblocks = 1;
    f->blocks[0].id = 0;
    f->result = result;
    nfuncs++;
}

static int new_val(Func *f)
{
    return f->nvals++;
}

static int new_var(Func *f)
{
    return f->nvars++;
}

static int new_phi(Func *f)
{
    return f->nphis++;
}

static int new_block(Func *f)
{
    int b = f->nblocks++;
    memset(&f->blocks[b], 0, sizeof f->blocks[b]);
    f->blocks[b].id = b;
    return b;
}

static Instr *next_instr(Func *f, int b)
{
    Block *blk = &f->blocks[b];
    Instr *in = &blk->body[blk->nbody];
    memset(in, 0, sizeof *in);
    blk->nbody++;
    return in;
}

static int emit_const(Func *f, int b, Value v)
{
    int d = new_val(f);
    Instr *in = next_instr(f, b);
    in->kind = I_CONST;
    in->dest = d;
    in->kon = v;
    return d;
}

static int emit_bin(Func *f, int b, InstrKind kind, int a, int c)
{
    int d = new_val(f);
    Instr *in = next_instr(f, b);
    in->kind = kind;
    in->dest = d;
    in->a = a;
    in->b = c;
    return d;
}

static int emit_var_load(Func *f, int b, int var)
{
    int d = new_val(f);
    Instr *in = next_instr(f, b);
    in->kind = I_VARLOAD;
    in->dest = d;
    in->var = var;
    return d;
}

static void emit_var_store(Func *f, int b, int var, int src)
{
    Instr *in = next_instr(f, b);
    in->kind = I_VARSTORE;
    in->var = var;
    in->a = src;
}

static int emit_phi_load(Func *f, int b, int phi)
{
    int d = new_val(f);
    f->phi_load_blocks[phi] |= UINT64_C(1) << b;
    Instr *in = next_instr(f, b);
    in->kind = I_PHILOAD;
    in->dest = d;
    in->phi = phi;
    return d;
}

static void emit_phi_store(Func *f, int b, int phi, int src)
{
    Instr *in = next_instr(f, b);
    f->phi_store_src[phi][b] = src;
    in->kind = I_PHISTORE;
    in->phi = phi;
    in->a = src;
}

static int emit_call(Func *f, int b, int fnval, const int *args, int nargs)
{
    int d = new_val(f);
    Instr *in = next_instr(f, b);
    int i;
    in->kind = I_CALL;
    in->dest = d;
    in->a = fnval;
    in->nargs = nargs;
    for (i = 0; i < nargs; i++)
        in->args[i] = args[i];
    return d;
}

static void emit_yield(Func *f, int b, int val)
{
    Instr *in = next_instr(f, b);
    in->kind = I_YIELD;
    in->a = val;
}

static void set_jmp(Func *f, int b, int target)
{
    f->blocks[b].term = TERM_JMP;
    f->blocks[b].target = target;
}

static void set_branch(Func *f, int b, int cond, int t, int e)
{
    f->blocks[b].term = TERM_BRANCH;
    f->blocks[b].cond = cond;
    f->blocks[b].target = t;
    f->blocks[b].target2 = e;
}

static void set_ret(Func *f, int b, const int *vals, int n)
{
    int i;
    f->blocks[b].term = TERM_RET;
    f->blocks[b].nrets = n;
    for (i = 0; i < n; i++)
        f->blocks[b].rets[i] = vals[i];
}

static void build_hello(void)
{
    Func *f;
    int s;
    int p;
    int args[1];

    add_func("main", 0, type_nil());
    f = &funcs[0];
    s = emit_const(f, 0, value_str("Hello, world!"));
    p = emit_const(f, 0, value_fn(-1));
    args[0] = s;
    (void)emit_call(f, 0, p, args, 1);
    set_ret(f, 0, NULL, 0);
}

static void build_arithmetic(void)
{
    Func *f;
    int a;
    int b;
    int c;
    int d;
    int e;
    int g;
    int h;
    int p;
    int args[1];

    add_func("main", 0, type_nil());
    f = &funcs[0];
    a = emit_const(f, 0, value_int(2));
    b = emit_const(f, 0, value_int(3));
    c = emit_bin(f, 0, I_ADD, a, b);
    d = emit_const(f, 0, value_int(4));
    e = emit_bin(f, 0, I_MUL, c, d);
    g = emit_const(f, 0, value_int(6));
    h = emit_bin(f, 0, I_SUB, e, g);
    p = emit_const(f, 0, value_fn(-1));
    args[0] = h;
    (void)emit_call(f, 0, p, args, 1);
    set_ret(f, 0, NULL, 0);
}

static void build_branch(void)
{
    Func *f;
    int b1;
    int b2;
    int b3;
    int a;
    int b;
    int lt;
    int phi;
    int v;
    int p;
    int args[1];

    add_func("main", 0, type_nil());
    f = &funcs[0];
    b1 = new_block(f);
    b2 = new_block(f);
    b3 = new_block(f);

    a = emit_const(f, 0, value_int(3));
    b = emit_const(f, 0, value_int(5));
    lt = emit_bin(f, 0, I_LT, a, b);
    set_branch(f, 0, lt, b1, b2);

    phi = new_phi(f);
    emit_phi_store(f, b1, phi, b);
    set_jmp(f, b1, b3);
    emit_phi_store(f, b2, phi, a);
    set_jmp(f, b2, b3);

    v = emit_phi_load(f, b3, phi);
    p = emit_const(f, b3, value_fn(-1));
    args[0] = v;
    (void)emit_call(f, b3, p, args, 1);
    set_ret(f, b3, NULL, 0);
}

static void build_loop(void)
{
    Func *f;
    int b1;
    int b2;
    int b3;
    int sum;
    int ivar;
    int c;
    int l;
    int lt;
    int a;
    int b;
    int p;
    int args[1];

    add_func("main", 0, type_nil());
    f = &funcs[0];
    b1 = new_block(f);
    b2 = new_block(f);
    b3 = new_block(f);
    sum = new_var(f);
    ivar = new_var(f);

    c = emit_const(f, 0, value_int(0));
    emit_var_store(f, 0, sum, c);
    c = emit_const(f, 0, value_int(1));
    emit_var_store(f, 0, ivar, c);
    set_jmp(f, 0, b1);

    l = emit_var_load(f, b1, ivar);
    c = emit_const(f, b1, value_int(11));
    lt = emit_bin(f, b1, I_LT, l, c);
    set_branch(f, b1, lt, b2, b3);

    a = emit_var_load(f, b2, sum);
    b = emit_var_load(f, b2, ivar);
    c = emit_bin(f, b2, I_ADD, a, b);
    emit_var_store(f, b2, sum, c);
    a = emit_var_load(f, b2, ivar);
    c = emit_const(f, b2, value_int(1));
    b = emit_bin(f, b2, I_ADD, a, c);
    emit_var_store(f, b2, ivar, b);
    set_jmp(f, b2, b1);

    a = emit_var_load(f, b3, sum);
    p = emit_const(f, b3, value_fn(-1));
    args[0] = a;
    (void)emit_call(f, b3, p, args, 1);
    set_ret(f, b3, NULL, 0);
}

static void build_call(void)
{
    Func *f;
    int b1;
    int b2;
    int l;
    int c;
    int lt;
    int a;
    int b;
    int fn;
    int res;
    int p;
    int args[1];

    add_func("main", 0, type_nil());
    add_func("fact", 1, type_int());

    f = &funcs[1];
    b1 = new_block(f);
    b2 = new_block(f);

    l = emit_var_load(f, 0, 0);
    c = emit_const(f, 0, value_int(2));
    lt = emit_bin(f, 0, I_LT, l, c);
    set_branch(f, 0, lt, b1, b2);

    c = emit_const(f, b1, value_int(1));
    args[0] = c;
    set_ret(f, b1, args, 1);

    l = emit_var_load(f, b2, 0);
    c = emit_const(f, b2, value_int(1));
    a = emit_bin(f, b2, I_SUB, l, c);
    fn = emit_const(f, b2, value_fn(1));
    args[0] = a;
    b = emit_call(f, b2, fn, args, 1);
    l = emit_var_load(f, b2, 0);
    c = emit_bin(f, b2, I_MUL, l, b);
    args[0] = c;
    set_ret(f, b2, args, 1);

    f = &funcs[0];
    fn = emit_const(f, 0, value_fn(1));
    c = emit_const(f, 0, value_int(5));
    args[0] = c;
    res = emit_call(f, 0, fn, args, 1);
    p = emit_const(f, 0, value_fn(-1));
    args[0] = res;
    (void)emit_call(f, 0, p, args, 1);
    set_ret(f, 0, NULL, 0);
}

static void build_types(void)
{
    Func *f;
    int blk[23];
    int r;
    int m;
    int t;
    int p;
    int a;
    int b;
    int c;
    int v;
    int u;
    int fn;
    int res;
    int args[2];
    int i;

    add_func("main", 0, type_nil());
    add_func("pick", 1, type_dynamic());
    add_func("inc", 2, type_int());

    /* inc: return n + k. Both parameters are dynamic, so the sum has no known type. */
    f = &funcs[2];
    a = emit_var_load(f, 0, 0);
    b = emit_var_load(f, 0, 1);
    v = emit_bin(f, 0, I_ADD, a, b);
    args[0] = v;
    set_ret(f, 0, args, 1);

    f = &funcs[1];
    for (i = 1; i < 23; i++)
        blk[i] = new_block(f);
    r = new_var(f);
    m = new_var(f);
    t = new_var(f);
    p = new_phi(f);

    /* local r = 10; if 2 <= 3 then r = r + 1 else <a dynamic branch> end. The condition folds
     * to bool(true), so the then arm wins and the whole else subtree becomes unreachable,
     * nested branch included. */
    c = emit_const(f, 0, value_int(10));
    emit_var_store(f, 0, r, c);
    a = emit_const(f, 0, value_int(2));
    b = emit_const(f, 0, value_int(3));
    v = emit_bin(f, 0, I_LE, a, b);
    set_branch(f, 0, v, blk[1], blk[2]);

    a = emit_var_load(f, blk[1], r);
    c = emit_const(f, blk[1], value_int(1));
    v = emit_bin(f, blk[1], I_ADD, a, c);
    emit_var_store(f, blk[1], r, v);
    set_jmp(f, blk[1], blk[5]);

    v = emit_var_load(f, blk[2], 0);
    set_branch(f, blk[2], v, blk[3], blk[4]);
    a = emit_var_load(f, blk[3], r);
    c = emit_const(f, blk[3], value_int(100));
    v = emit_bin(f, blk[3], I_ADD, a, c);
    emit_var_store(f, blk[3], r, v);
    set_jmp(f, blk[3], blk[5]);
    a = emit_var_load(f, blk[4], r);
    c = emit_const(f, blk[4], value_int(200));
    v = emit_bin(f, blk[4], I_ADD, a, c);
    emit_var_store(f, blk[4], r, v);
    set_jmp(f, blk[4], blk[5]);

    /* if 3 < 2 then r = r + 1000 end: the condition folds to bool(false), so the body is
     * dropped and the block after the branch becomes the only successor. */
    a = emit_const(f, blk[5], value_int(3));
    b = emit_const(f, blk[5], value_int(2));
    v = emit_bin(f, blk[5], I_LT, a, b);
    set_branch(f, blk[5], v, blk[6], blk[7]);
    a = emit_var_load(f, blk[6], r);
    c = emit_const(f, blk[6], value_int(1000));
    v = emit_bin(f, blk[6], I_ADD, a, c);
    emit_var_store(f, blk[6], r, v);
    set_jmp(f, blk[6], blk[8]);
    set_jmp(f, blk[7], blk[8]);

    /* local m = 1; if a then m = "many" end. The parameter is dynamic, so the branch stays
     * and the join of int and str at the merge makes m dynamic. */
    c = emit_const(f, blk[8], value_int(1));
    emit_var_store(f, blk[8], m, c);
    v = emit_var_load(f, blk[8], 0);
    set_branch(f, blk[8], v, blk[9], blk[10]);
    c = emit_const(f, blk[9], value_str("many"));
    emit_var_store(f, blk[9], m, c);
    set_jmp(f, blk[9], blk[11]);
    set_jmp(f, blk[10], blk[11]);

    v = emit_var_load(f, blk[11], m);
    set_branch(f, blk[11], v, blk[12], blk[13]);
    c = emit_const(f, blk[12], value_int(0));
    a = emit_var_load(f, blk[12], r);
    v = emit_bin(f, blk[12], I_ADD, c, a);
    emit_var_store(f, blk[12], r, v);
    set_jmp(f, blk[12], blk[14]);
    set_jmp(f, blk[13], blk[14]);

    /* local u; local t = 0; if a then u = r; t = inc(4, 1) else u = r - 2 end. u is merged
     * through phi p0, whose store in the then arm comes before the call, so the resumable
     * split has to save the phi across the call. */
    c = emit_const(f, blk[14], value_int(0));
    emit_var_store(f, blk[14], t, c);
    v = emit_var_load(f, blk[14], 0);
    set_branch(f, blk[14], v, blk[15], blk[16]);
    a = emit_var_load(f, blk[15], r);
    emit_phi_store(f, blk[15], p, a);
    fn = emit_const(f, blk[15], value_fn(2));
    c = emit_const(f, blk[15], value_int(4));
    b = emit_const(f, blk[15], value_int(1));
    args[0] = c;
    args[1] = b;
    res = emit_call(f, blk[15], fn, args, 2);
    emit_var_store(f, blk[15], t, res);
    set_jmp(f, blk[15], blk[17]);
    a = emit_var_load(f, blk[16], r);
    c = emit_const(f, blk[16], value_int(2));
    v = emit_bin(f, blk[16], I_SUB, a, c);
    emit_phi_store(f, blk[16], p, v);
    set_jmp(f, blk[16], blk[17]);

    /* local z = nil; if z then u = 99 end. nil is false, so stage_types drops the body. */
    c = emit_const(f, blk[17], value_nil());
    set_branch(f, blk[17], c, blk[18], blk[19]);
    c = emit_const(f, blk[18], value_int(99));
    emit_phi_store(f, blk[18], p, c);
    set_jmp(f, blk[18], blk[20]);
    set_jmp(f, blk[19], blk[20]);

    /* if t then u = u + t end. inc returns int, so t is an int and the body is kept. */
    u = emit_phi_load(f, blk[20], p);
    v = emit_var_load(f, blk[20], t);
    set_branch(f, blk[20], v, blk[21], blk[22]);
    b = emit_phi_load(f, blk[21], p);
    c = emit_var_load(f, blk[21], t);
    v = emit_bin(f, blk[21], I_ADD, b, c);
    args[0] = v;
    set_ret(f, blk[21], args, 1);
    args[0] = u;
    set_ret(f, blk[22], args, 1);

    /* main: print(pick(true)); print(pick(nil)); print(true); print(false); print(nil) */
    f = &funcs[0];
    fn = emit_const(f, 0, value_fn(1));
    c = emit_const(f, 0, value_bool(1));
    args[0] = c;
    res = emit_call(f, 0, fn, args, 1);
    p = emit_const(f, 0, value_fn(-1));
    args[0] = res;
    (void)emit_call(f, 0, p, args, 1);

    fn = emit_const(f, 0, value_fn(1));
    c = emit_const(f, 0, value_nil());
    args[0] = c;
    res = emit_call(f, 0, fn, args, 1);
    p = emit_const(f, 0, value_fn(-1));
    args[0] = res;
    (void)emit_call(f, 0, p, args, 1);

    c = emit_const(f, 0, value_bool(1));
    p = emit_const(f, 0, value_fn(-1));
    args[0] = c;
    (void)emit_call(f, 0, p, args, 1);

    c = emit_const(f, 0, value_bool(0));
    p = emit_const(f, 0, value_fn(-1));
    args[0] = c;
    (void)emit_call(f, 0, p, args, 1);

    c = emit_const(f, 0, value_nil());
    p = emit_const(f, 0, value_fn(-1));
    args[0] = c;
    (void)emit_call(f, 0, p, args, 1);
    set_ret(f, 0, NULL, 0);
}

static void build_coroutine(void)
{
    Func *f;
    int b1;
    int b2;
    int b3;
    int ivar;
    int a;
    int b;
    int v;
    int fn;
    int args[1];

    add_func("main", 0, type_nil());
    add_func("gen", 1, type_nil());

    f = &funcs[1];
    b1 = new_block(f);
    b2 = new_block(f);
    b3 = new_block(f);
    ivar = new_var(f);

    a = emit_const(f, 0, value_int(1));
    emit_var_store(f, 0, ivar, a);
    set_jmp(f, 0, b1);

    a = emit_var_load(f, b1, ivar);
    b = emit_var_load(f, b1, 0);
    v = emit_bin(f, b1, I_LE, a, b);
    set_branch(f, b1, v, b2, b3);

    /* The value loaded for the yield is also what the resumed code adds one to, so it is
     * live across the yield and has to be in the saved frame. */
    a = emit_var_load(f, b2, ivar);
    emit_yield(f, b2, a);
    b = emit_const(f, b2, value_int(1));
    v = emit_bin(f, b2, I_ADD, a, b);
    emit_var_store(f, b2, ivar, v);
    set_jmp(f, b2, b1);

    set_ret(f, b3, NULL, 0);

    f = &funcs[0];
    fn = emit_const(f, 0, value_fn(1));
    a = emit_const(f, 0, value_int(3));
    args[0] = a;
    (void)emit_call(f, 0, fn, args, 1);
    set_ret(f, 0, NULL, 0);
}

/* ---------------------------------------------------------------------------------------- */
/* Stage 1: the IR                                                                          */
/* ---------------------------------------------------------------------------------------- */

static void build_cfg(Func *f)
{
    int b;
    int i;
    int queue[MAX_BLOCKS];
    int head;
    int tail;

    memset(f->nsuccs, 0, sizeof f->nsuccs);
    memset(f->npreds, 0, sizeof f->npreds);
    memset(f->reachable, 0, sizeof f->reachable);

    for (b = 0; b < f->nblocks; b++) {
        Block *blk = &f->blocks[b];
        if (blk->term == TERM_JMP) {
            f->succs[b][0] = blk->target;
            f->nsuccs[b] = 1;
        } else if (blk->term == TERM_BRANCH) {
            f->succs[b][0] = blk->target;
            f->succs[b][1] = blk->target2;
            f->nsuccs[b] = 2;
        }
    }
    for (b = 0; b < f->nblocks; b++) {
        for (i = 0; i < f->nsuccs[b]; i++) {
            int s = f->succs[b][i];
            f->preds[s][f->npreds[s]] = b;
            f->npreds[s]++;
        }
    }

    head = 0;
    tail = 0;
    f->reachable[0] = 1;
    queue[tail++] = 0;
    while (head < tail) {
        b = queue[head++];
        for (i = 0; i < f->nsuccs[b]; i++) {
            int s = f->succs[b][i];
            if (!f->reachable[s]) {
                f->reachable[s] = 1;
                queue[tail++] = s;
            }
        }
    }
}

static void print_const(Value v)
{
    if (v.kind == V_INT) {
        emit("%ld", v.i);
        return;
    }
    if (v.kind == V_STR) {
        emit("\"%s\"", v.s);
        return;
    }
    if (v.kind == V_NIL) {
        emit("nil");
        return;
    }
    if (v.kind == V_BOOL) {
        emit("%s", v.i ? "true" : "false");
        return;
    }
    emit("fn %s", v.fn < 0 ? "print" : funcs[v.fn].name);
}

static const char *binop_symbol(InstrKind kind)
{
    switch (kind) {
    case I_ADD:
        return "+";
    case I_SUB:
        return "-";
    case I_MUL:
        return "*";
    case I_LT:
        return "<";
    default:
        return "<=";
    }
}

static void print_instr(const Instr *in)
{
    int i;

    switch (in->kind) {
    case I_CONST:
        emit("      %%%d = const ", in->dest);
        print_const(in->kon);
        emit("\n");
        break;
    case I_ADD:
    case I_SUB:
    case I_MUL:
    case I_LT:
    case I_LE:
        emit("      %%%d = %s %%%d, %%%d\n", in->dest, binop_symbol(in->kind), in->a, in->b);
        break;
    case I_VARLOAD:
        emit("      %%%d <- v%d\n", in->dest, in->var);
        break;
    case I_VARSTORE:
        emit("      v%d <- %%%d\n", in->var, in->a);
        break;
    case I_PHILOAD:
        emit("      %%%d <- p%d\n", in->dest, in->phi);
        break;
    case I_PHISTORE:
        emit("      p%d <- %%%d\n", in->phi, in->a);
        break;
    case I_CALL:
        emit("      %%%d = call %%%d", in->dest, in->a);
        for (i = 0; i < in->nargs; i++)
            emit(" %%%d", in->args[i]);
        emit("\n");
        break;
    default:
        emit("      yield %%%d\n", in->a);
        break;
    }
}

static void print_terminator(Func *f, int b)
{
    Block *blk = &f->blocks[b];
    int i;

    if (blk->term == TERM_JMP) {
        emit("      jmp b%d\n", blk->target);
        return;
    }
    if (blk->term == TERM_BRANCH) {
        emit("      branch %%%d ? b%d : b%d\n", blk->cond, blk->target, blk->target2);
        return;
    }
    emit("      ret");
    for (i = 0; i < blk->nrets; i++)
        emit(" %%%d", blk->rets[i]);
    emit("\n");
}

static void print_phi_header(Func *f, int b)
{
    int p;
    int i;

    for (p = 0; p < f->nphis; p++) {
        if (!(f->phi_load_blocks[p] & (UINT64_C(1) << b)))
            continue;
        emit("      phi p%d:", p);
        for (i = 0; i < f->npreds[b]; i++) {
            int pred = f->preds[b][i];
            emit(" b%d <- %%%d", pred, f->phi_store_src[p][pred]);
        }
        emit("\n");
    }
}

static void stage_ir(void)
{
    int fi;
    int b;
    int k;
    int s;

    emit("== stage_ir ==\n");
    for (fi = 0; fi < nfuncs; fi++) {
        Func *f = &funcs[fi];
        build_cfg(f);
        emit("function %s (", f->name);
        for (b = 0; b < f->nparams; b++) {
            if (b > 0)
                emit(", ");
            emit("v%d", b);
        }
        emit(")\n");
        for (b = 0; b < f->nblocks; b++) {
            emit("  block b%d: preds", b);
            if (f->npreds[b] == 0) {
                emit(" -");
            } else {
                for (k = 0; k < f->npreds[b]; k++)
                    emit(" b%d", f->preds[b][k]);
            }
            emit("\n");
            print_phi_header(f, b);
            for (k = 0; k < f->blocks[b].nbody; k++)
                print_instr(&f->blocks[b].body[k]);
            print_terminator(f, b);
        }
        emit("  edges:");
        for (b = 0; b < f->nblocks; b++) {
            for (s = 0; s < f->nsuccs[b]; s++)
                emit(" b%d->b%d", b, f->succs[b][s]);
        }
        emit("\n");
    }
}

/* ---------------------------------------------------------------------------------------- */
/* Stage 2: the type fixpoint and branch inlining                                           */
/* ---------------------------------------------------------------------------------------- */

static void print_value_type(Type t)
{
    print_type(t);
}

static void set_val_type(Func *f, int dest, Type t, int *changed)
{
    if (!type_equal(f->val_type[dest], t)) {
        f->val_type[dest] = t;
        *changed = 1;
    }
}

static Type call_result(Type callee)
{
    if (callee.ival < 0)
        return type_nil();
    return funcs[callee.ival].result;
}

static void eval_instr(Func *f, Type *vars, const Instr *in, int *changed)
{
    Type l;
    Type r;
    Type t;

    switch (in->kind) {
    case I_CONST:
        set_val_type(f, in->dest, type_of_const(in->kon), changed);
        break;
    case I_ADD:
    case I_SUB:
    case I_MUL:
    case I_LT:
    case I_LE:
        l = f->val_type[in->a];
        r = f->val_type[in->b];
        set_val_type(f, in->dest, binop_type(in->kind, l, r), changed);
        break;
    case I_VARLOAD:
        set_val_type(f, in->dest, vars[in->var], changed);
        break;
    case I_VARSTORE:
        vars[in->var] = f->val_type[in->a];
        break;
    case I_PHILOAD:
        set_val_type(f, in->dest, f->phi_type[in->phi], changed);
        break;
    case I_PHISTORE:
        l = f->phi_type[in->phi];
        t = type_join(l, f->val_type[in->a]);
        if (!type_equal(l, t)) {
            f->phi_type[in->phi] = t;
            if (merge_trace) {
                emit("    phi p%d = ", in->phi);
                print_type(l);
                emit(" join ");
                print_type(f->val_type[in->a]);
                emit(" = ");
                print_type(t);
                emit("\n");
            }
            *changed = 1;
        }
        break;
    case I_CALL:
        l = f->val_type[in->a];
        set_val_type(f, in->dest, call_result(l), changed);
        break;
    default:
        break;
    }
}

static void analyse_func(Func *f)
{
    int b;
    int v;
    int changed;

    for (b = 0; b < f->nblocks; b++) {
        for (v = 0; v < f->nvars; v++)
            f->var_entry[b][v] = type_bottom();
    }
    for (v = 0; v < f->nvals; v++)
        f->val_type[v] = type_bottom();
    for (v = 0; v < f->nphis; v++)
        f->phi_type[v] = type_bottom();
    for (v = 0; v < f->nparams; v++)
        f->var_entry[0][v] = type_dynamic();

    build_cfg(f);

    do {
        changed = 0;
        for (b = 0; b < f->nblocks; b++) {
            Type cur[MAX_VARS];
            int i;
            int s;

            if (!f->reachable[b])
                continue;
            for (v = 0; v < f->nvars; v++)
                cur[v] = f->var_entry[b][v];
            for (i = 0; i < f->blocks[b].nbody; i++)
                eval_instr(f, cur, &f->blocks[b].body[i], &changed);
            for (s = 0; s < f->nsuccs[b]; s++) {
                int nx = f->succs[b][s];
                for (v = 0; v < f->nvars; v++) {
                    Type nt = type_join(f->var_entry[nx][v], cur[v]);
                    if (!type_equal(nt, f->var_entry[nx][v])) {
                        if (merge_trace) {
                            emit("    merge b%d.v%d: ", nx, v);
                            print_type(f->var_entry[nx][v]);
                            emit(" join b%d ", b);
                            print_type(cur[v]);
                            emit(" = ");
                            print_type(nt);
                            emit("\n");
                        }
                        f->var_entry[nx][v] = nt;
                        changed = 1;
                    }
                }
            }
        }
    } while (changed);
}

static int inline_branches(Func *f)
{
    int b;
    int count = 0;

    for (b = 0; b < f->nblocks; b++) {
        Block *blk = &f->blocks[b];
        if (blk->term != TERM_BRANCH)
            continue;
        if (!f->reachable[b])
            continue;
        {
            Type t = f->val_type[blk->cond];
            int tr = type_truth(t);
            if (tr >= 0) {
                int taken = tr ? blk->target : blk->target2;
                int other = tr ? blk->target2 : blk->target;
                emit("    inline b%d: branch %%%d ", b, blk->cond);
                print_value_type(t);
                emit(" -> b%d (drop b%d)\n", taken, other);
                blk->term = TERM_JMP;
                blk->target = taken;
                blk->target2 = 0;
                blk->cond = 0;
                count++;
                branches_inlined++;
            }
        }
    }
    return count;
}

static void print_block_types(Func *f)
{
    int b;
    int v;
    int i;

    for (b = 0; b < f->nblocks; b++) {
        emit("    block b%d entry:", b);
        if (!f->reachable[b]) {
            emit(" (unreachable)\n");
            continue;
        }
        for (v = 0; v < f->nvars; v++) {
            emit(" v%d=", v);
            print_type(f->var_entry[b][v]);
        }
        emit("\n");
        for (i = 0; i < f->blocks[b].nbody; i++) {
            const Instr *in = &f->blocks[b].body[i];
            int d = -1;
            switch (in->kind) {
            case I_CONST:
            case I_ADD:
            case I_SUB:
            case I_MUL:
            case I_LT:
            case I_LE:
            case I_VARLOAD:
            case I_PHILOAD:
            case I_CALL:
                d = in->dest;
                break;
            default:
                break;
            }
            if (d < 0)
                continue;
            emit("      %%%d : ", d);
            print_type(f->val_type[d]);
            emit("\n");
        }
    }
}

static void stage_types(void)
{
    int round;

    emit("== stage_types ==\n");
    merge_trace = 1;
    for (round = 1;; round++) {
        int inlined = 0;
        int i;

        emit("round %d\n", round);
        for (i = 0; i < nfuncs; i++) {
            Func *f = &funcs[i];
            emit("  function %s\n", f->name);
            analyse_func(f);
            print_block_types(f);
            inlined += inline_branches(f);
        }
        merge_trace = 0;
        if (inlined == 0) {
            emit("fixpoint: round %d inlined no branch\n", round);
            break;
        }
    }
}



/* ---------------------------------------------------------------------------------------- */
/* Stage 3: invoke, resume and the saved frame                                              */
/* ---------------------------------------------------------------------------------------- */

static int val_slot(const Func *f, int v)
{
    return f->nvars + v;
}

static int phi_slot(const Func *f, int p)
{
    return f->nvars + f->nvals + p;
}

static void split_blocks(Func *f)
{
    int i;

    for (i = 0; i < f->nblocks; i++) {
        Block *b = &f->blocks[i];
        int j;
        int cont;
        Block *c;
        int k;

        for (j = 0; j < b->nbody; j++) {
            if (b->body[j].kind == I_CALL || b->body[j].kind == I_YIELD)
                break;
        }
        if (j == b->nbody)
            continue;

        cont = f->nblocks++;
        c = &f->blocks[cont];
        memset(c, 0, sizeof *c);
        c->id = cont;
        c->nbody = b->nbody - (j + 1);
        for (k = 0; k < c->nbody; k++)
            c->body[k] = b->body[j + 1 + k];
        c->term = b->term;
        c->target = b->target;
        c->target2 = b->target2;
        c->cond = b->cond;
        c->nrets = b->nrets;
        for (k = 0; k < b->nrets; k++)
            c->rets[k] = b->rets[k];

        b->nbody = j + 1;
        b->term = TERM_JMP;
        b->target = cont;
        b->target2 = 0;
        b->cond = 0;
        b->nrets = 0;
    }
}

/* Plain backward liveness over slots: a var or val is live at a point if some path from there
 * reads it before writing it. The live set after a suspend point is what the snapshot keeps. */
static void compute_liveness(Func *f, uint64_t *lin, uint64_t *lout)
{
    uint64_t use[MAX_BLOCKS];
    uint64_t def[MAX_BLOCKS];
    int b;
    int i;
    int changed;

    memset(lin, 0, sizeof(uint64_t) * MAX_BLOCKS);
    memset(lout, 0, sizeof(uint64_t) * MAX_BLOCKS);

    for (b = 0; b < f->nblocks; b++) {
        Block *blk = &f->blocks[b];
        uint64_t du = 0;
        uint64_t dd = 0;
        for (i = 0; i < blk->nbody; i++) {
            const Instr *in = &blk->body[i];
            uint64_t iu = 0;
            uint64_t id = 0;
            int k;
            switch (in->kind) {
            case I_CONST:
                id |= UINT64_C(1) << val_slot(f, in->dest);
                break;
            case I_ADD:
            case I_SUB:
            case I_MUL:
            case I_LT:
            case I_LE:
                id |= UINT64_C(1) << val_slot(f, in->dest);
                iu |= UINT64_C(1) << val_slot(f, in->a);
                iu |= UINT64_C(1) << val_slot(f, in->b);
                break;
            case I_VARLOAD:
                id |= UINT64_C(1) << val_slot(f, in->dest);
                iu |= UINT64_C(1) << in->var;
                break;
            case I_VARSTORE:
                iu |= UINT64_C(1) << val_slot(f, in->a);
                id |= UINT64_C(1) << in->var;
                break;
            case I_PHILOAD:
                id |= UINT64_C(1) << val_slot(f, in->dest);
                iu |= UINT64_C(1) << phi_slot(f, in->phi);
                break;
            case I_PHISTORE:
                id |= UINT64_C(1) << phi_slot(f, in->phi);
                iu |= UINT64_C(1) << val_slot(f, in->a);
                break;
            case I_CALL:
                id |= UINT64_C(1) << val_slot(f, in->dest);
                iu |= UINT64_C(1) << val_slot(f, in->a);
                for (k = 0; k < in->nargs; k++)
                    iu |= UINT64_C(1) << val_slot(f, in->args[k]);
                break;
            default:
                iu |= UINT64_C(1) << val_slot(f, in->a);
                break;
            }
            du |= iu & ~dd;
            dd |= id;
        }
        if (blk->term == TERM_BRANCH)
            du |= (UINT64_C(1) << val_slot(f, blk->cond)) & ~dd;
        for (i = 0; i < blk->nrets; i++)
            du |= (UINT64_C(1) << val_slot(f, blk->rets[i])) & ~dd;
        use[b] = du;
        def[b] = dd;
    }

    do {
        changed = 0;
        for (b = 0; b < f->nblocks; b++) {
            uint64_t out = 0;
            uint64_t in;
            int s;
            for (s = 0; s < f->nsuccs[b]; s++)
                out |= lin[f->succs[b][s]];
            in = use[b] | (out & ~def[b]);
            if (in != lin[b] || out != lout[b]) {
                lin[b] = in;
                lout[b] = out;
                changed = 1;
            }
        }
    } while (changed);
}

static void resume_func(Func *f)
{
    uint64_t lin[MAX_BLOCKS];
    uint64_t lout[MAX_BLOCKS];
    int b;
    int i;

    split_blocks(f);
    build_cfg(f);
    compute_liveness(f, lin, lout);

    f->nsusp = 0;
    f->frame_size = 0;
    for (b = 0; b < f->nblocks; b++) {
        Block *blk = &f->blocks[b];
        Susp *s;
        uint64_t live;
        int slot;

        if (blk->nbody == 0)
            continue;
        i = blk->nbody - 1;
        if (blk->body[i].kind != I_CALL && blk->body[i].kind != I_YIELD)
            continue;

        s = &f->susp[f->nsusp];
        s->state = f->nsusp + 1;
        s->block = b;
        s->instr = i;
        s->cont = blk->target;
        s->is_call = blk->body[i].kind == I_CALL;
        blk->body[i].state = s->state;

        live = lout[b];
        if (s->is_call)
            live &= ~(UINT64_C(1) << val_slot(f, blk->body[i].dest));
        s->saved = live;
        s->nsaved = 0;
        for (slot = 0; slot < MAX_SLOTS; slot++) {
            if (live & (UINT64_C(1) << slot))
                s->nsaved++;
        }
        if (s->nsaved > f->frame_size)
            f->frame_size = s->nsaved;
        f->nsusp++;
    }
}

static void print_slot(Func *f, int slot)
{
    if (slot < f->nvars)
        emit("v%d", slot);
    else if (slot < f->nvars + f->nvals)
        emit("%%%d", slot - f->nvars);
    else
        emit("p%d", slot - f->nvars - f->nvals);
}

static void print_saved_frame(Func *f, const Susp *s)
{
    int slot;
    int off = 0;

    emit("      saved frame (%d):", s->nsaved);
    for (slot = 0; slot < MAX_SLOTS; slot++) {
        if (s->saved & (UINT64_C(1) << slot)) {
            emit(" [%d]=", off);
            print_slot(f, slot);
            off++;
        }
    }
    emit("\n");
}

static void stage_resume(void)
{
    int i;
    int b;

    total_blocks = 0;
    total_susp = 0;
    total_saved = 0;
    emit("== stage_resume ==\n");
    for (i = 0; i < nfuncs; i++) {
        Func *f = &funcs[i];
        resume_func(f);
        emit("function %s\n", f->name);
        emit("  invoke: b0");
        if (f->nparams > 0) {
            emit(" (");
            for (b = 0; b < f->nparams; b++) {
                if (b > 0)
                    emit(", ");
                emit("v%d", b);
            }
            emit(")");
        }
        emit("\n");
        for (b = 0; b < f->nsusp; b++) {
            Susp *s = &f->susp[b];
            emit("  state %d: b%d ", s->state, s->block);
            if (s->is_call) {
                Block *blk = &f->blocks[s->block];
                emit("call %%%d = %%%d", blk->body[s->instr].dest, blk->body[s->instr].a);
            } else {
                emit("yield %%%d", f->blocks[s->block].body[s->instr].a);
            }
            emit(" -> resume b%d\n", s->cont);
            print_saved_frame(f, s);
        }
        emit("  resume switch:");
        emit(" 0 -> b0");
        for (b = 0; b < f->nsusp; b++)
            emit(" %d -> b%d", f->susp[b].state, f->susp[b].cont);
        emit("\n");
        emit("  frame size: %d\n", f->frame_size);

        total_blocks += f->nblocks;
        total_susp += f->nsusp;
        for (b = 0; b < f->nsusp; b++)
            total_saved += f->susp[b].nsaved;
    }
}

/* ---------------------------------------------------------------------------------------- */
/* Stage 4: invoke and resume with a scheduler                                              */
/* ---------------------------------------------------------------------------------------- */

typedef struct {
    Func *fn;
    int block;
    int pc;
    int state;
    int dest;
    Value slot[MAX_SLOTS];
    Value saved[MAX_SLOTS];
} Frame;

static Frame frames[MAX_FRAMES];
static int nframes;
static Value yielded_value;
static long resumes;

static int value_truth(Value v)
{
    if (v.kind == V_NIL)
        return 0;
    if (v.kind == V_BOOL)
        return (int)v.i;
    return 1;
}

static void print_value(Value v)
{
    switch (v.kind) {
    case V_NIL:
        fputs("nil", stdout);
        break;
    case V_BOOL:
        fputs(v.i ? "true" : "false", stdout);
        break;
    case V_INT:
        printf("%ld", v.i);
        break;
    default:
        fputs(v.s, stdout);
        break;
    }
    fputc('\n', stdout);
}

static void push_frame(Func *fn, int dest, const Value *args)
{
    Frame *fr = &frames[nframes];
    int i;

    memset(fr, 0, sizeof *fr);
    fr->fn = fn;
    fr->dest = dest;
    for (i = 0; i < fn->nparams; i++)
        fr->slot[i] = args[i];
    nframes++;
}

static void save_frames(void)
{
    int i;
    int slot;

    for (i = 0; i < nframes; i++) {
        Frame *fr = &frames[i];
        Susp *s = &fr->fn->susp[fr->state - 1];
        for (slot = 0; slot < MAX_SLOTS; slot++) {
            if (s->saved & (UINT64_C(1) << slot))
                fr->saved[slot] = fr->slot[slot];
        }
    }
}

static void restore_frames(void)
{
    int i;
    int slot;

    for (i = 0; i < nframes; i++) {
        Frame *fr = &frames[i];
        Susp *s = &fr->fn->susp[fr->state - 1];
        fr->block = s->cont;
        fr->pc = 0;
        for (slot = 0; slot < MAX_SLOTS; slot++) {
            if (s->saved & (UINT64_C(1) << slot))
                fr->slot[slot] = fr->saved[slot];
        }
    }
}

/* Run until the top frame yields or the whole stack returns. A call to a compiled function pushes
 * its frame; its return writes the result into the caller's destination slot. */
static int exec(void)
{
    while (nframes > 0) {
        Frame *fr = &frames[nframes - 1];
        Block *blk = &fr->fn->blocks[fr->block];

        if (fr->pc < blk->nbody) {
            Instr *in = &blk->body[fr->pc];
            fr->pc++;
            switch (in->kind) {
            case I_CONST:
                fr->slot[val_slot(fr->fn, in->dest)] = in->kon;
                break;
            case I_ADD:
            case I_SUB:
            case I_MUL:
            case I_LT:
            case I_LE: {
                Value l = fr->slot[val_slot(fr->fn, in->a)];
                Value r = fr->slot[val_slot(fr->fn, in->b)];
                Value res;
                if (in->kind == I_ADD)
                    res = value_int(l.i + r.i);
                else if (in->kind == I_SUB)
                    res = value_int(l.i - r.i);
                else if (in->kind == I_MUL)
                    res = value_int(l.i * r.i);
                else if (in->kind == I_LT)
                    res = value_bool(l.i < r.i);
                else
                    res = value_bool(l.i <= r.i);
                fr->slot[val_slot(fr->fn, in->dest)] = res;
                break;
            }
            case I_VARLOAD:
                fr->slot[val_slot(fr->fn, in->dest)] = fr->slot[in->var];
                break;
            case I_VARSTORE:
                fr->slot[in->var] = fr->slot[val_slot(fr->fn, in->a)];
                break;
            case I_PHILOAD:
                fr->slot[val_slot(fr->fn, in->dest)] = fr->slot[phi_slot(fr->fn, in->phi)];
                break;
            case I_PHISTORE:
                fr->slot[phi_slot(fr->fn, in->phi)] = fr->slot[val_slot(fr->fn, in->a)];
                break;
            case I_CALL: {
                Value fv = fr->slot[val_slot(fr->fn, in->a)];
                if (fv.fn < 0) {
                    print_value(fr->slot[val_slot(fr->fn, in->args[0])]);
                    fr->slot[val_slot(fr->fn, in->dest)] = value_nil();
                } else {
                    Value args[MAX_ARGS];
                    int i;
                    int d = val_slot(fr->fn, in->dest);
                    int callee = fv.fn;
                    for (i = 0; i < in->nargs; i++)
                        args[i] = fr->slot[val_slot(fr->fn, in->args[i])];
                    fr->state = in->state;
                    push_frame(&funcs[callee], d, args);
                }
                break;
            }
            default:
                fr->state = in->state;
                yielded_value = fr->slot[val_slot(fr->fn, in->a)];
                save_frames();
                return 1;
            }
            continue;
        }

        if (blk->term == TERM_JMP) {
            fr->block = blk->target;
            fr->pc = 0;
            continue;
        }
        if (blk->term == TERM_BRANCH) {
            int tr = value_truth(fr->slot[val_slot(fr->fn, blk->cond)]);
            fr->block = tr ? blk->target : blk->target2;
            fr->pc = 0;
            continue;
        }
        {
            Value rv = value_nil();
            int d = fr->dest;
            if (blk->nrets > 0)
                rv = fr->slot[val_slot(fr->fn, blk->rets[0])];
            nframes--;
            if (nframes > 0)
                frames[nframes - 1].slot[d] = rv;
        }
    }
    return 0;
}

static void stage_run(void)
{
    emit("== stage_run ==\n");
    nframes = 0;
    resumes = 0;
    push_frame(&funcs[0], -1, NULL);
    for (;;) {
        if (!exec())
            break;
        print_value(yielded_value);
        emit("  suspend: resume %ld\n", resumes + 1);
        resumes++;
        restore_frames();
    }
    emit("  counters: blocks %d, branches inlined %ld, suspend points %d, resumes %ld, "
         "saved slots %d\n",
         total_blocks, branches_inlined, total_susp, resumes, total_saved);
}

/* ---------------------------------------------------------------------------------------- */
/* The driver                                                                               */
/* ---------------------------------------------------------------------------------------- */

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
    {"types", build_types},
    {"coroutine", build_coroutine},
};

int main(int argc, char **argv)
{
    size_t i;

    if (argc < 2) {
        fprintf(stderr, "usage: a.out <example> [code.bin]\n");
        return 2;
    }
    for (i = 0; i < sizeof examples / sizeof examples[0]; i++) {
        if (strcmp(examples[i].name, argv[1]) == 0)
            break;
    }
    if (i == sizeof examples / sizeof examples[0]) {
        fprintf(stderr, "unknown example: %s\n", argv[1]);
        return 2;
    }

    nfuncs = 0;
    branches_inlined = 0;
    examples[i].build();

    stage_ir();
    stage_types();
    stage_resume();
    stage_run();
    return 0;
}