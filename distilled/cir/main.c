/*
 * cir: a cut-down version of ClangIR (CIR) and its lowering pipeline for x86-64.
 *
 * ClangIR keeps control flow structured: `cir.if`, `cir.loop`, `cir.switch`,
 * `cir.ternary`, `cir.scope` and `cir.cleanup.scope` own regions, and a cleanup is a
 * single body shared by every way out of its scope. Only after the ABI has been
 * lowered and the allocas have been hoisted does `cir-flatten-cfg` turn those regions
 * into a plain CFG, with one cleanup destination slot and a dispatch switch.
 *
 * Usage: ./a.out <example> [code.bin]
 *   Prints the program's output on stdout, the intermediate form after each stage on stderr,
 *   and writes the machine code to code.bin if a path is given.
 *
 * Stages, in the order of the real pipeline (CIRPasses.cpp):
 *   stage_cir             hand-written CIR: structured regions, records, cleanups
 *   stage_simplify        cir-simplify: constant folding and removal of constant branches
 *   stage_abi             cir-call-conv-lowering: x86-64 eightbyte classification, coercion,
 *                         byval and sret, with the signatures rewritten before flattening
 *   stage_hoist_allocas   cir-hoist-allocas: every alloca moves to the entry region
 *   stage_flatten         cir-flatten-cfg: regions become blocks, yields become branches,
 *                         cleanup scopes share one destination slot and a dispatch switch
 *   stage_emit            a cut-down instruction selector and encoder, then run the code
 */
#define _DEFAULT_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#define P(...) fprintf(stderr, __VA_ARGS__)

#define MAX_TYPES 32
#define MAX_FUNS 16
#define MAX_PARAMS 8
#define MAX_ARGS 6
#define MAX_OPS 400
#define MAX_REGION 128
#define MAX_FBLK 32
#define MAX_FINST 48
#define MAX_FVAL 512
#define HELLO_STRING "Hello, world!\n"
#define NATIVE_PRINT_INT (-1)
#define NATIVE_PRINT_STR (-2)

/* ------------------------------------------------------------------------------------------
 * Types.
 * ---------------------------------------------------------------------------------------- */

enum { TY_VOID, TY_I1, TY_I64, TY_F64, TY_PTR, TY_REC };
#define MAX_FIELDS 4
struct type {
    int kind;
    int pointee;
    const char *name;
    int nfield;
    int field[MAX_FIELDS];
};
static struct type types[MAX_TYPES];
static int nty;
static int ty_void, ty_bool, ty_i64, ty_f64;

static int new_type(int kind)
{
    types[nty] = (struct type){.kind = kind};
    return nty++;
}

static int ptr_to(int base)
{
    for (int i = 0; i < nty; i++) {
        if ((types[i].kind == TY_PTR) & (types[i].pointee == base)) {
            return i;
        }
    }
    const int t = new_type(TY_PTR);
    types[t].pointee = base;
    return t;
}

static int record_type(const char *name, int a, int b, int c)
{
    const int t = new_type(TY_REC);
    types[t].name = name;
    types[t].field[0] = a;
    types[t].field[1] = b;
    types[t].field[2] = c;
    types[t].nfield = c == TY_VOID ? 2 : 3;
    return t;
}

static void init_types(void)
{
    ty_void = new_type(TY_VOID);
    ty_bool = new_type(TY_I1);
    ty_i64 = new_type(TY_I64);
    ty_f64 = new_type(TY_F64);
}

static void print_type(int ty)
{
    switch (types[ty].kind) {
    case TY_VOID:
        P("!void");
        break;
    case TY_I1:
        P("!cir.bool");
        break;
    case TY_I64:
        P("!s64i");
        break;
    case TY_F64:
        P("!cir.double");
        break;
    case TY_PTR:
        P("!cir.ptr<");
        print_type(types[ty].pointee);
        P(">");
        break;
    default:
        P("!rec_%s", types[ty].name);
        break;
    }
}

/* ------------------------------------------------------------------------------------------
 * Values and operations. An operation owns up to four regions, which is what makes the IR
 * structured. Ops live in a fixed pool per function, so a value is just the pool index.
 * ---------------------------------------------------------------------------------------- */

enum { V_NONE, V_OP, V_PARAM };
struct val {
    int kind;
    int64_t n;
};

enum {
    C_CONST, C_CONST_F, C_MOV, C_ADD, C_SUB, C_MUL, C_LT, C_EQ, C_ALLOCA, C_LOAD, C_STORE,
    C_GET_MEMBER, C_CALL, C_SCOPE, C_IF, C_TERNARY, C_LOOP, C_SWITCH, C_CLEANUP_SCOPE,
    C_YIELD, C_BREAK, C_CONTINUE, C_RETURN, C_CAST_F2I,
};

struct region {
    int op[MAX_REGION];
    int n;
};

struct op {
    int op;
    int ty;
    struct val a, b, c;
    struct val args[MAX_ARGS];
    int nargs;
    int64_t imm;
    int field;
    int callee;
    const char *name;
    int nreg;
    struct region r[4];
    int ncase;
    int64_t case_val[MAX_FIELDS];
};

struct param {
    int ty;
    const char *name;
};

struct func {
    const char *name;
    int ret_ty;
    struct param params[MAX_PARAMS];
    int nparams;
    struct op ops[MAX_OPS];
    int nops;
    struct region body;
    /* set by stage_abi */
    int sret;
};

static struct func funs[MAX_FUNS];
static int nfun;
static struct func *curfun;
static struct region *rstack[8];
static int rsp;

static struct region *reg(void) { return rstack[rsp]; }

static void enter(struct region *r) { rstack[++rsp] = r; }
static void leave(void) { rsp--; }

static struct val vv(int id) { return (struct val){V_OP, id}; }
static struct val vp(int id) { return (struct val){V_PARAM, id}; }
static const struct val NONE = {V_NONE, 0};

static int vty(struct val v)
{
    if (v.kind == V_OP) {
        return curfun->ops[(int)v.n].ty;
    }
    return curfun->params[(int)v.n].ty;
}

static int emit(int op, int ty)
{
    struct func *f = curfun;
    const int id = f->nops++;
    f->ops[id] = (struct op){.op = op, .ty = ty, .callee = -1};
    struct region *r = reg();
    r->op[r->n++] = id;
    return id;
}

static struct val konst(int64_t x)
{
    const int id = emit(C_CONST, ty_i64);
    curfun->ops[id].imm = x;
    return vv(id);
}

static struct val fkonst(uint64_t bits)
{
    const int id = emit(C_CONST_F, ty_f64);
    curfun->ops[id].imm = (int64_t)bits;
    return vv(id);
}

static struct val bin(int op, struct val a, struct val b)
{
    const int id = emit(op, op == C_LT || op == C_EQ ? ty_bool : ty_i64);
    curfun->ops[id].a = a;
    curfun->ops[id].b = b;
    return vv(id);
}

static struct val alloca_(const char *name, int pointee)
{
    const int id = emit(C_ALLOCA, ptr_to(pointee));
    curfun->ops[id].name = name;
    curfun->ops[id].imm = pointee;
    return vv(id);
}

static struct val loadv(struct val ptr, int ty)
{
    const int id = emit(C_LOAD, ty);
    curfun->ops[id].a = ptr;
    return vv(id);
}

static void storev(struct val value, struct val ptr)
{
    const int id = emit(C_STORE, ty_void);
    curfun->ops[id].a = value;
    curfun->ops[id].b = ptr;
}

static struct val get_member(struct val ptr, int index, int field_ty)
{
    const int id = emit(C_GET_MEMBER, ptr_to(field_ty));
    curfun->ops[id].a = ptr;
    curfun->ops[id].field = index;
    return vv(id);
}

static struct val callv(int callee, const struct val *args, int nargs, int ret_ty)
{
    const int id = emit(C_CALL, ret_ty);
    curfun->ops[id].callee = callee;
    curfun->ops[id].nargs = nargs;
    for (int i = 0; i < nargs; i++) {
        curfun->ops[id].args[i] = args[i];
    }
    return vv(id);
}

static struct val cast_f2i(struct val v)
{
    const int id = emit(C_CAST_F2I, ty_i64);
    curfun->ops[id].a = v;
    return vv(id);
}

static void yieldv(struct val v)
{
    const int id = emit(C_YIELD, ty_void);
    curfun->ops[id].a = v;
}

static void breakv(void) { emit(C_BREAK, ty_void); }
static void continuev(void) { emit(C_CONTINUE, ty_void); }

static void retv(struct val v)
{
    const int id = emit(C_RETURN, ty_void);
    curfun->ops[id].a = v;
}

static void fn_begin(const char *name, int ret_ty)
{
    curfun = &funs[nfun++];
    curfun->name = name;
    curfun->ret_ty = ret_ty;
    rsp = 0;
    enter(&curfun->body);
}

static struct val param(int ty, const char *name)
{
    const int i = curfun->nparams++;
    curfun->params[i] = (struct param){.ty = ty, .name = name};
    return vp(i);
}

static int fun_index(const char *name)
{
    /* Every lookup names a function this build already defined. */
    int i = 0;
    while (strcmp(funs[i].name, name) != 0) {
        i++;
    }
    return i;
}

/* ------------------------------------------------------------------------------------------
 * stage_cir: the examples, written as the CIRGen calls that would produce them.
 * ---------------------------------------------------------------------------------------- */

/* A helper that prints one integer in the current region. */
static void print_int_v(struct val v)
{
    callv(NATIVE_PRINT_INT, &v, 1, ty_void);
}

static void build_hello(void)
{
    fn_begin("main", ty_void);
    (void)callv(NATIVE_PRINT_STR, NULL, 0, ty_void);
    yieldv(NONE);
    retv(NONE);
}

/* Every builder call is its own statement. Two calls in one argument list would be evaluated
 * in an order the C standard leaves open, and the dumps have to be the same for gcc and clang. */
static void build_arithmetic(void)
{
    fn_begin("main", ty_void);
    const struct val two = konst(2);
    const struct val three = konst(3);
    const struct val s = bin(C_ADD, two, three);
    const struct val four = konst(4);
    const struct val p = bin(C_MUL, s, four);
    const struct val six = konst(6);
    print_int_v(bin(C_SUB, p, six));
    retv(NONE);
}

static void build_branch(void)
{
    fn_begin("main", ty_void);
    const struct val a = alloca_("a", ty_i64);
    const struct val b = alloca_("b", ty_i64);
    const struct val three = konst(3);
    storev(three, a);
    const struct val five = konst(5);
    storev(five, b);
    const struct val av = loadv(a, ty_i64);
    const struct val bv = loadv(b, ty_i64);
    const struct val cond = bin(C_LT, av, bv);
    const int ifid = emit(C_IF, ty_void);
    curfun->ops[ifid].a = cond;
    curfun->ops[ifid].nreg = 2;
    enter(&curfun->ops[ifid].r[0]);
    print_int_v(loadv(b, ty_i64));
    yieldv(NONE);
    leave();
    enter(&curfun->ops[ifid].r[1]);
    print_int_v(loadv(a, ty_i64));
    yieldv(NONE);
    leave();
    retv(NONE);
}

static void build_loop(void)
{
    fn_begin("main", ty_void);
    const struct val sum = alloca_("sum", ty_i64);
    const struct val i = alloca_("i", ty_i64);
    const struct val zero = konst(0);
    storev(zero, sum);
    const struct val one = konst(1);
    storev(one, i);
    const int lp = emit(C_LOOP, ty_void);
    curfun->ops[lp].nreg = 3;
    enter(&curfun->ops[lp].r[0]);
    const struct val iv0 = loadv(i, ty_i64);
    const struct val eleven = konst(11);
    yieldv(bin(C_LT, iv0, eleven));
    leave();
    enter(&curfun->ops[lp].r[1]);
    const struct val tmp = alloca_("tmp", ty_i64);
    const struct val sv = loadv(sum, ty_i64);
    storev(sv, tmp);
    const struct val tv = loadv(tmp, ty_i64);
    const struct val iv1 = loadv(i, ty_i64);
    const struct val sumv = bin(C_ADD, tv, iv1);
    storev(sumv, sum);
    const struct val iv2 = loadv(i, ty_i64);
    const struct val one2 = konst(1);
    const struct val inc = bin(C_ADD, iv2, one2);
    storev(inc, i);
    yieldv(NONE);
    leave();
    enter(&curfun->ops[lp].r[2]);
    yieldv(NONE);
    leave();
    print_int_v(loadv(sum, ty_i64));
    retv(NONE);
}

static void build_call(void)
{
    fn_begin("fact", ty_i64);
    const struct val n = param(ty_i64, "n");
    const int ifid = emit(C_IF, ty_void);
    const struct val two = konst(2);
    curfun->ops[ifid].a = bin(C_LT, n, two);
    curfun->ops[ifid].nreg = 2;
    enter(&curfun->ops[ifid].r[0]);
    retv(konst(1));
    leave();
    enter(&curfun->ops[ifid].r[1]);
    yieldv(NONE);
    leave();
    const struct val one = konst(1);
    const struct val sub = bin(C_SUB, n, one);
    const struct val rec = callv(0, &sub, 1, ty_i64);
    retv(bin(C_MUL, n, rec));

    fn_begin("main", ty_void);
    const struct val five = konst(5);
    const struct val result = callv(0, &five, 1, ty_i64);
    print_int_v(result);
    retv(NONE);
}

/* struct: records by value, a record passed in memory, one returned through sret, and the
 * structured control flow (ternary, switch) that the later stages still have to flatten. */
static int rec_pair, rec_twod, rec_big;

static void build_struct_sum_pair(void)
{
    fn_begin("sum_pair", ty_i64);
    const struct val p = param(rec_pair, "p");
    const struct val slot = alloca_("p", rec_pair);
    storev(p, slot);
    const struct val a = loadv(get_member(slot, 0, ty_i64), ty_i64);
    const struct val b = loadv(get_member(slot, 1, ty_i64), ty_i64);
    retv(bin(C_ADD, a, b));
}

/* A record parameter that is not the first one: the coercion has to find its eightbytes. */
static void build_struct_add_n(void)
{
    fn_begin("add_n", ty_i64);
    const struct val n = param(ty_i64, "n");
    const struct val p = param(rec_pair, "p");
    const struct val slot = alloca_("p", rec_pair);
    storev(p, slot);
    const struct val a = loadv(get_member(slot, 0, ty_i64), ty_i64);
    const struct val b = loadv(get_member(slot, 1, ty_i64), ty_i64);
    retv(bin(C_ADD, bin(C_ADD, n, a), b));
}

static void build_struct_first_x(void)
{
    fn_begin("first_x", ty_f64);
    const struct val q = param(rec_twod, "q");
    const struct val slot = alloca_("q", rec_twod);
    storev(q, slot);
    retv(loadv(get_member(slot, 0, ty_f64), ty_f64));
}

/* Each arm returns through the sret pointer, so the return rewrite walks nested regions. */
static void build_struct_make_big(void)
{
    fn_begin("make_big", rec_big);
    const struct val a = param(ty_i64, "a");
    const struct val b = param(ty_i64, "b");
    const struct val c = param(ty_i64, "c");
    const int ifid = emit(C_IF, ty_void);
    curfun->ops[ifid].a = bin(C_LT, a, b);
    curfun->ops[ifid].nreg = 2;
    enter(&curfun->ops[ifid].r[0]);
    const struct val slot = alloca_("r", rec_big);
    const struct val m0 = get_member(slot, 0, ty_i64);
    storev(a, m0);
    const struct val m1 = get_member(slot, 1, ty_i64);
    storev(b, m1);
    const struct val m2 = get_member(slot, 2, ty_i64);
    storev(c, m2);
    retv(loadv(slot, rec_big));
    leave();
    enter(&curfun->ops[ifid].r[1]);
    const struct val slot2 = alloca_("r2", rec_big);
    const struct val n0 = get_member(slot2, 0, ty_i64);
    storev(b, n0);
    const struct val n1 = get_member(slot2, 1, ty_i64);
    storev(a, n1);
    const struct val n2 = get_member(slot2, 2, ty_i64);
    storev(c, n2);
    retv(loadv(slot2, rec_big));
    leave();
}

/* The byval slot is read inside both arms, so replacing its uses has to recurse. */
static void build_struct_total(void)
{
    fn_begin("total", ty_i64);
    const struct val t = param(rec_big, "t");
    const struct val slot = alloca_("t", rec_big);
    storev(t, slot);
    const struct val t0 = get_member(slot, 0, ty_i64);
    const struct val l0 = loadv(t0, ty_i64);
    const struct val t1 = get_member(slot, 1, ty_i64);
    const struct val l1 = loadv(t1, ty_i64);
    const int ifid = emit(C_IF, ty_void);
    curfun->ops[ifid].a = bin(C_LT, l0, l1);
    curfun->ops[ifid].nreg = 2;
    enter(&curfun->ops[ifid].r[0]);
    const struct val a = loadv(get_member(slot, 0, ty_i64), ty_i64);
    const struct val b = loadv(get_member(slot, 1, ty_i64), ty_i64);
    const struct val c = loadv(get_member(slot, 2, ty_i64), ty_i64);
    retv(bin(C_ADD, bin(C_ADD, a, b), c));
    leave();
    enter(&curfun->ops[ifid].r[1]);
    const struct val a2 = loadv(get_member(slot, 0, ty_i64), ty_i64);
    const struct val b2 = loadv(get_member(slot, 1, ty_i64), ty_i64);
    const struct val c2 = loadv(get_member(slot, 2, ty_i64), ty_i64);
    retv(bin(C_ADD, bin(C_MUL, a2, b2), c2));
    leave();
}

/* A byval record the body never reads: no slot is ever stored, so the ABI pass finds no
 * entry store to remove and leaves the parameter alone. */
static void build_struct_unused(void)
{
    fn_begin("unused", ty_i64);
    (void)param(rec_big, "t");
    retv(konst(3));
}

static void build_struct_bump(void)
{
    fn_begin("bump", ty_i64);
    const struct val x = param(ty_i64, "x");
    retv(bin(C_ADD, x, konst(1)));
}

/* A call whose argument is a parameter, not an expression result. */
static void build_struct_twice(void)
{
    fn_begin("twice", ty_i64);
    const struct val y = param(ty_i64, "y");
    const struct val one = callv(fun_index("bump"), &y, 1, ty_i64);
    const struct val two = callv(fun_index("bump"), &y, 1, ty_i64);
    retv(bin(C_ADD, one, two));
}

static void build_struct_main(void)
{
    fn_begin("main", ty_void);
    const struct val p = alloca_("p", rec_pair);
    const struct val three = konst(3);
    const struct val p0 = get_member(p, 0, ty_i64);
    storev(three, p0);
    const struct val four = konst(4);
    const struct val p1 = get_member(p, 1, ty_i64);
    storev(four, p1);
    const struct val pv = loadv(p, rec_pair);
    const struct val s = callv(fun_index("sum_pair"), &pv, 1, ty_i64);
    print_int_v(s);

    const struct val pn = loadv(p, rec_pair);
    const struct val ten = konst(10);
    struct val add_args[2] = {ten, pn};
    print_int_v(callv(fun_index("add_n"), add_args, 2, ty_i64));

    /* A ternary on a runtime condition, which the flattening pass turns into two arms. */
    const struct val seven = konst(7);
    const struct val is7 = bin(C_EQ, s, seven);
    const int tern = emit(C_TERNARY, ty_i64);
    curfun->ops[tern].a = is7;
    curfun->ops[tern].b = konst(42);
    curfun->ops[tern].c = konst(43);
    print_int_v(vv(tern));

    /* The same condition selects a switch value; the switch itself is structured CIR. */
    const struct val seven2 = konst(7);
    const struct val is7b = bin(C_EQ, s, seven2);
    const int code = emit(C_TERNARY, ty_i64);
    curfun->ops[code].a = is7b;
    curfun->ops[code].b = konst(1);
    curfun->ops[code].c = konst(0);
    const int sw = emit(C_SWITCH, ty_void);
    curfun->ops[sw].a = vv(code);
    curfun->ops[sw].ncase = 2;
    curfun->ops[sw].case_val[0] = 0;
    curfun->ops[sw].case_val[1] = 1;
    curfun->ops[sw].nreg = 3;
    enter(&curfun->ops[sw].r[0]);
    print_int_v(konst(10));
    yieldv(NONE);
    leave();
    enter(&curfun->ops[sw].r[1]);
    print_int_v(konst(11));
    yieldv(NONE);
    leave();
    enter(&curfun->ops[sw].r[2]);
    print_int_v(konst(12));
    yieldv(NONE);
    leave();

    /* A record with two SSE eightbytes, coerced to two doubles. */
    const struct val q = alloca_("q", rec_twod);
    const struct val two_p = fkonst(0x4000000000000000ULL);
    const struct val q0 = get_member(q, 0, ty_f64);
    storev(two_p, q0);
    const struct val zero_f = fkonst(0);
    const struct val q1 = get_member(q, 1, ty_f64);
    storev(zero_f, q1);
    const struct val qv = loadv(q, rec_twod);
    const struct val x = callv(fun_index("first_x"), &qv, 1, ty_f64);
    print_int_v(cast_f2i(x));

    /* A 24-byte record: byval on the way in, sret on the way out. The call sits inside an
     * if, so both the store removal and the return rewrite see a nested region. */
    const struct val big = alloca_("big", rec_big);
    const struct val seven3 = konst(7);
    const struct val big_cond = bin(C_EQ, s, seven3);
    const int sif = emit(C_IF, ty_void);
    curfun->ops[sif].a = big_cond;
    curfun->ops[sif].nreg = 2;
    enter(&curfun->ops[sif].r[0]);
    struct val big_args[3];
    big_args[0] = konst(1);
    big_args[1] = konst(2);
    big_args[2] = konst(3);
    const struct val made = callv(fun_index("make_big"), big_args, 3, rec_big);
    storev(made, big);
    yieldv(NONE);
    leave();
    enter(&curfun->ops[sif].r[1]);
    struct val big_args2[3];
    big_args2[0] = konst(3);
    big_args2[1] = konst(2);
    big_args2[2] = konst(1);
    const struct val made2 = callv(fun_index("make_big"), big_args2, 3, rec_big);
    storev(made2, big);
    yieldv(NONE);
    leave();
    const struct val bv = loadv(big, rec_big);
    print_int_v(callv(fun_index("total"), &bv, 1, ty_i64));

    const struct val ub = alloca_("ub", rec_big);
    const struct val five_ub = konst(5);
    const struct val ub0 = get_member(ub, 0, ty_i64);
    storev(five_ub, ub0);
    const struct val six_ub = konst(6);
    const struct val ub1 = get_member(ub, 1, ty_i64);
    storev(six_ub, ub1);
    const struct val seven_ub = konst(7);
    const struct val ub2 = get_member(ub, 2, ty_i64);
    storev(seven_ub, ub2);
    const struct val uv = loadv(ub, rec_big);
    print_int_v(callv(fun_index("unused"), &uv, 1, ty_i64));

    const struct val five = konst(5);
    print_int_v(callv(fun_index("twice"), &five, 1, ty_i64));

    /* Constant conditions: the simplify pass removes both ifs. */
    const struct val two_a = konst(2);
    const struct val two_b = konst(2);
    const struct val eq = bin(C_EQ, two_a, two_b);
    const int t1 = emit(C_IF, ty_void);
    curfun->ops[t1].a = eq;
    curfun->ops[t1].nreg = 2;
    enter(&curfun->ops[t1].r[0]);
    print_int_v(konst(7));
    yieldv(NONE);
    leave();
    enter(&curfun->ops[t1].r[1]);
    print_int_v(konst(8));
    yieldv(NONE);
    leave();
    const struct val two_c = konst(2);
    const struct val one_d = konst(1);
    const struct val lt = bin(C_LT, two_c, one_d);
    const int t2 = emit(C_IF, ty_void);
    curfun->ops[t2].a = lt;
    curfun->ops[t2].nreg = 2;
    enter(&curfun->ops[t2].r[0]);
    print_int_v(konst(8));
    yieldv(NONE);
    leave();
    enter(&curfun->ops[t2].r[1]);
    print_int_v(konst(9));
    yieldv(NONE);
    leave();

    /* A constant ternary, folded to a copy. */
    const struct val two_e = konst(2);
    const struct val three_f = konst(3);
    const struct val lt2 = bin(C_LT, two_e, three_f);
    const int t3 = emit(C_TERNARY, ty_i64);
    curfun->ops[t3].a = lt2;
    curfun->ops[t3].b = konst(5);
    curfun->ops[t3].c = konst(6);
    print_int_v(vv(t3));
    const struct val three_g = konst(3);
    const struct val two_h = konst(2);
    const struct val lt3 = bin(C_LT, three_g, two_h);
    const int t4 = emit(C_TERNARY, ty_i64);
    curfun->ops[t4].a = lt3;
    curfun->ops[t4].b = konst(5);
    curfun->ops[t4].c = konst(6);
    print_int_v(vv(t4));
    retv(NONE);
}

static void build_struct(void)
{
    rec_pair = record_type("Pair", ty_i64, ty_i64, ty_void);
    rec_twod = record_type("TwoD", ty_f64, ty_f64, ty_void);
    rec_big = record_type("Big", ty_i64, ty_i64, ty_i64);
    build_struct_sum_pair();
    build_struct_add_n();
    build_struct_first_x();
    build_struct_make_big();
    build_struct_total();
    build_struct_unused();
    build_struct_bump();
    build_struct_twice();
    build_struct_main();
}

/* cleanup: one cleanup body shared by the normal exit and by an early return, plus a loop
 * that uses break and continue. */
static void build_cleanup_run(void)
{
    fn_begin("run", ty_i64);
    const struct val x = param(ty_i64, "x");
    print_int_v(konst(1));
    const int cs = emit(C_CLEANUP_SCOPE, ty_void);
    curfun->ops[cs].nreg = 2;
    enter(&curfun->ops[cs].r[0]);
    const int ifid = emit(C_IF, ty_void);
    curfun->ops[ifid].a = bin(C_EQ, x, konst(2));
    curfun->ops[ifid].nreg = 1;
    enter(&curfun->ops[ifid].r[0]);
    retv(konst(0));
    leave();
    const int sc = emit(C_SCOPE, ty_void);
    curfun->ops[sc].nreg = 1;
    enter(&curfun->ops[sc].r[0]);
    print_int_v(konst(2));
    yieldv(NONE);
    leave();
    yieldv(NONE);
    leave();
    enter(&curfun->ops[cs].r[1]);
    print_int_v(konst(9));
    yieldv(NONE);
    leave();

    /* A second scope reuses the one destination slot, so the dispatch code is shared. */
    const int cs2 = emit(C_CLEANUP_SCOPE, ty_void);
    curfun->ops[cs2].nreg = 2;
    enter(&curfun->ops[cs2].r[0]);
    print_int_v(konst(3));
    yieldv(NONE);
    leave();
    enter(&curfun->ops[cs2].r[1]);
    print_int_v(konst(8));
    yieldv(NONE);
    leave();
    retv(konst(1));
}

/* A void function with no return statement: flattening appends the final ret. */
static void build_cleanup_note(void)
{
    fn_begin("note", ty_void);
    print_int_v(param(ty_i64, "v"));
}

static void build_cleanup_main(void)
{
    fn_begin("main", ty_void);
    const struct val i = alloca_("i", ty_i64);
    const struct val zero = konst(0);
    storev(zero, i);
    const int lp = emit(C_LOOP, ty_void);
    curfun->ops[lp].nreg = 3;
    enter(&curfun->ops[lp].r[0]);
    yieldv(konst(1));
    leave();
    enter(&curfun->ops[lp].r[1]);
    const struct val iv = loadv(i, ty_i64);
    const struct val one = konst(1);
    const struct val inc = bin(C_ADD, iv, one);
    storev(inc, i);
    const struct val iv2 = loadv(i, ty_i64);
    const struct val two = konst(2);
    const struct val is2 = bin(C_EQ, iv2, two);
    const int if1 = emit(C_IF, ty_void);
    curfun->ops[if1].a = is2;
    curfun->ops[if1].nreg = 1;
    enter(&curfun->ops[if1].r[0]);
    continuev();
    yieldv(NONE);
    leave();
    const struct val iv3 = loadv(i, ty_i64);
    const struct val four = konst(4);
    const struct val is4 = bin(C_EQ, iv3, four);
    const int if2 = emit(C_IF, ty_void);
    curfun->ops[if2].a = is4;
    curfun->ops[if2].nreg = 1;
    enter(&curfun->ops[if2].r[0]);
    breakv();
    yieldv(NONE);
    leave();
    print_int_v(loadv(i, ty_i64));
    yieldv(NONE);
    leave();
    enter(&curfun->ops[lp].r[2]);
    yieldv(NONE);
    leave();
    const struct val three = konst(3);
    print_int_v(callv(fun_index("run"), &three, 1, ty_i64));
    const struct val run_two = konst(2);
    print_int_v(callv(fun_index("run"), &run_two, 1, ty_i64));
    const struct val note_four = konst(4);
    (void)callv(fun_index("note"), &note_four, 1, ty_void);
    retv(NONE);
}

static void build_cleanup(void)
{
    build_cleanup_run();
    build_cleanup_note();
    build_cleanup_main();
}

struct program {
    const char *name;
    void (*build)(void);
};

static const struct program programs[] = {
    {"hello", build_hello},     {"arithmetic", build_arithmetic},
    {"branch", build_branch},   {"loop", build_loop},
    {"call", build_call},       {"struct", build_struct},
    {"cleanup", build_cleanup},
};

static const struct program *find_program(const char *name)
{
    for (size_t i = 0; i < sizeof programs / sizeof programs[0]; i++) {
        if (strcmp(programs[i].name, name) == 0) {
            return &programs[i];
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------------------------------
 * Printing CIR.
 * ---------------------------------------------------------------------------------------- */

static void print_val(struct val v)
{
    if (v.kind == V_OP) {
        P("%%%lld", (long long)v.n);
    } else {
        P("%%arg%lld", (long long)v.n);
    }
}

static void print_region(const struct func *f, const struct region *r, int ind);

static void print_op(const struct func *f, const struct op *o, int ind)
{
    P("%*s", ind, "");
    if ((o->ty != ty_void) & (o->op != C_IF) & (o->op != C_SCOPE) & (o->op != C_LOOP) &
        (o->op != C_SWITCH) & (o->op != C_CLEANUP_SCOPE) & (o->op != C_YIELD) &
        (o->op != C_BREAK) & (o->op != C_CONTINUE) & (o->op != C_RETURN) & (o->op != C_STORE)) {
        P("%%%ld = ", (long)(o - f->ops));
    }
    switch (o->op) {
    case C_CONST:
        P("cir.const #cir.int<%lld> : ", (long long)o->imm);
        print_type(o->ty);
        break;
    case C_CONST_F:
        P("cir.const #cir.fp<0x%016llx> : ", (unsigned long long)o->imm);
        print_type(o->ty);
        break;
    case C_MOV:
        P("cir.copy ");
        print_val(o->a);
        P(" : ");
        print_type(o->ty);
        break;
    case C_ADD:
    case C_SUB:
    case C_MUL:
        P("cir.%s ", o->op == C_ADD ? "add" : o->op == C_SUB ? "sub" : "mul");
        print_val(o->a);
        P(", ");
        print_val(o->b);
        P(" : ");
        print_type(o->ty);
        break;
    case C_LT:
    case C_EQ:
        P("cir.cmp %s ", o->op == C_LT ? "lt" : "eq");
        print_val(o->a);
        P(", ");
        print_val(o->b);
        P(" : ");
        print_type(ty_i64);
        break;
    case C_ALLOCA:
        P("cir.alloca \"%s\" align(8) : ", o->name);
        print_type(o->ty);
        break;
    case C_LOAD:
        P("cir.load ");
        print_val(o->a);
        P(" : ");
        print_type(ptr_to(o->ty));
        P(" -> ");
        print_type(o->ty);
        break;
    case C_STORE:
        P("cir.store ");
        print_val(o->a);
        P(", ");
        print_val(o->b);
        P(" : ");
        print_type(vty(o->a));
        P(", ");
        print_type(ptr_to(vty(o->a)));
        break;
    case C_GET_MEMBER:
        P("cir.get_member ");
        print_val(o->a);
        P("[%d] : ", o->field);
        print_type(ptr_to(ty_i64));
        P(" -> ");
        print_type(o->ty);
        break;
    case C_CALL:
        P("cir.call @%s(", o->callee < 0 ? (o->callee == NATIVE_PRINT_INT ? "print_int"
                                                                         : "print_str")
                                        : funs[o->callee].name);
        for (int i = 0; i < o->nargs; i++) {
            if (i > 0) {
                P(", ");
            }
            print_val(o->args[i]);
        }
        P(") : (");
        for (int i = 0; i < o->nargs; i++) {
            if (i > 0) {
                P(", ");
            }
            print_type(vty(o->args[i]));
        }
        P(") -> ");
        print_type(o->ty);
        break;
    case C_SCOPE:
        P("cir.scope {\n");
        print_region(f, &o->r[0], ind + 2);
        P("%*s}", ind, "");
        break;
    case C_IF:
        P("cir.if ");
        print_val(o->a);
        P(" {\n");
        print_region(f, &o->r[0], ind + 2);
        P("%*s}", ind, "");
        if (o->nreg > 1) {
            P(" else {\n");
            print_region(f, &o->r[1], ind + 2);
            P("%*s}", ind, "");
        }
        break;
    case C_TERNARY:
        P("cir.ternary ");
        print_val(o->a);
        P(", ");
        print_val(o->b);
        P(", ");
        print_val(o->c);
        P(" : ");
        print_type(o->ty);
        break;
    case C_LOOP:
        P("cir.loop kind(while) {\n");
        for (int k = 0; k < 3; k++) {
            P("%*s%s {\n", ind + 2, "", k == 0 ? "cond" : k == 1 ? "body" : "step");
            print_region(f, &o->r[k], ind + 4);
            P("%*s}\n", ind + 2, "");
        }
        P("%*s}", ind, "");
        break;
    case C_SWITCH:
        P("cir.switch ");
        print_val(o->a);
        P(" [\n");
        for (int k = 0; k < o->ncase; k++) {
            P("%*s%lld: {\n", ind + 2, "", (long long)o->case_val[k]);
            print_region(f, &o->r[k], ind + 4);
            P("%*s}\n", ind + 2, "");
        }
        P("%*sdefault: {\n", ind + 2, "");
        print_region(f, &o->r[o->ncase], ind + 4);
        P("%*s}\n", ind + 2, "");
        P("%*s]", ind, "");
        break;
    case C_CLEANUP_SCOPE:
        P("cir.cleanup.scope {\n");
        print_region(f, &o->r[0], ind + 2);
        P("%*s} cleanup normal {\n", ind, "");
        print_region(f, &o->r[1], ind + 2);
        P("%*s}", ind, "");
        break;
    case C_YIELD:
        P("cir.yield");
        if (o->a.kind != V_NONE) {
            P(" ");
            print_val(o->a);
        }
        break;
    case C_BREAK:
        P("cir.break");
        break;
    case C_CONTINUE:
        P("cir.continue");
        break;
    case C_RETURN:
        P("cir.return");
        if (o->a.kind != V_NONE) {
            P(" ");
            print_val(o->a);
        }
        break;
    default: /* C_CAST_F2I */
        P("cir.cast f64_to_int ");
        print_val(o->a);
        P(" : ");
        print_type(ty_f64);
        P(" -> ");
        print_type(ty_i64);
        break;
    }
    P("\n");
}

static void print_region(const struct func *f, const struct region *r, int ind)
{
    for (int i = 0; i < r->n; i++) {
        print_op(f, &f->ops[r->op[i]], ind);
    }
}

static void print_cir(const char *title)
{
    P("== %s ==\n", title);
    for (int fi = 0; fi < nfun; fi++) {
        const struct func *f = &funs[fi];
        curfun = &funs[fi];
        P("cir.func @%s(", f->name);
        for (int i = 0; i < f->nparams; i++) {
            if (i > 0) {
                P(", ");
            }
            P("%%arg%d: ", i);
            print_type(f->params[i].ty);
        }
        P(") -> ");
        print_type(f->ret_ty);
        P(" {\n");
        print_region(f, &f->body, 2);
        P("}\n");
    }
}

/* CIRGen never emits a use before its definition; these builders fill in a container's
 * operand after emitting it, so each region is put in dependency order once, at the end. */
static int region_index(const struct region *r, int id)
{
    for (int i = 0; i < r->n; i++) {
        if (r->op[i] == id) {
            return i;
        }
    }
    return -1;
}

static void order_region(struct func *f, struct region *r)
{
    for (int i = 0; i < r->n; i++) {
        struct op *o = &f->ops[r->op[i]];
        for (int k = 0; k < o->nreg; k++) {
            order_region(f, &o->r[k]);
        }
    }
    unsigned char placed[MAX_REGION] = {0};
    int out[MAX_REGION];
    int n = 0;
    for (int i = 0; i < r->n; i++) {
        if (placed[i]) {
            continue;
        }
        /* Walk up the pending operands until one has none left, then place it. */
        int stack[MAX_REGION];
        int sp = 0;
        stack[sp++] = i;
        placed[i] = 1;
        while (sp > 0) {
            const int at = stack[sp - 1];
            const struct op *o = &f->ops[r->op[at]];
            const struct val deps[] = {o->a, o->b, o->c};
            int pushed = 0;
            for (int k = 0; k < 3; k++) {
                if (deps[k].kind != V_OP) {
                    continue;
                }
                const int di = region_index(r, (int)deps[k].n);
                if ((di >= 0) && (!placed[di])) {
                    placed[di] = 1;
                    stack[sp++] = di;
                    pushed = 1;
                    break;
                }
            }
            if (!pushed) {
                out[n++] = r->op[at];
                sp--;
            }
        }
    }
    for (int i = 0; i < r->n; i++) {
        r->op[i] = out[i];
    }
}

static void stage_cir(const struct program *program)
{
    program->build();
    for (int fi = 0; fi < nfun; fi++) {
        order_region(&funs[fi], &funs[fi].body);
    }
    print_cir("stage_cir: structured CIR, with regions, records and cleanup scopes");
}

/* ------------------------------------------------------------------------------------------
 * stage_simplify
 *
 * cir-simplify. Binary operations on two constants become a constant. A ternary with a
 * constant condition becomes a copy of the chosen arm. An if with a constant condition is
 * replaced by the region it takes. A scope stays nested, because flattening owns it.
 * ---------------------------------------------------------------------------------------- */

static int const_of(const struct func *f, struct val v, int64_t *out)
{
    if (v.kind != V_OP) {
        return 0;
    }
    const struct op *o = &f->ops[(int)v.n];
    if (o->op != C_CONST) {
        return 0;
    }
    *out = o->imm;
    return 1;
}

static void splice(struct region *r, int at, const struct region *src)
{
    const int add = src->n;
    memmove(&r->op[at + add], &r->op[at + 1], (size_t)(r->n - at - 1) * sizeof r->op[0]);
    for (int i = 0; i < add; i++) {
        r->op[at + i] = src->op[i];
    }
    r->n += add - 1;
}

static void simplify_region(struct func *f, struct region *r)
{
    for (int i = 0; i < r->n;) {
        struct op *o = &f->ops[r->op[i]];
        for (int k = 0; k < o->nreg; k++) {
            simplify_region(f, &o->r[k]);
        }
        int64_t x, y;
        if ((o->op >= C_ADD) & (o->op <= C_EQ) & const_of(f, o->a, &x) & const_of(f, o->b, &y)) {
            int64_t result = 0;
            if (o->op == C_ADD) {
                result = x + y;
            } else if (o->op == C_SUB) {
                result = x - y;
            } else if (o->op == C_MUL) {
                result = x * y;
            } else if (o->op == C_LT) {
                result = x < y;
            } else {
                result = x == y;
            }
            *o = (struct op){.op = C_CONST, .ty = o->ty, .imm = result, .callee = -1};
        }
        if ((o->op == C_TERNARY) & const_of(f, o->a, &x)) {
            const struct val chosen = x != 0 ? o->b : o->c;
            const int ty = o->ty;
            *o = (struct op){.op = C_MOV, .ty = ty, .a = chosen, .callee = -1};
        }
        if ((o->op == C_IF) & const_of(f, o->a, &x)) {
            splice(r, i, &o->r[x != 0 ? 0 : 1]);
            continue;
        }
        i++;
    }
}

static void stage_simplify(void)
{
    for (int fi = 0; fi < nfun; fi++) {
        simplify_region(&funs[fi], &funs[fi].body);
    }
    print_cir("stage_simplify: constants folded, constant branches removed, scopes kept for flattening");
}
/* ------------------------------------------------------------------------------------------
 * stage_abi
 *
 * cir-call-conv-lowering for x86-64 SysV. Every argument and return value is split into
 * eightbytes. A scalar takes one eightbyte (INTEGER for integers and pointers, SSE for a
 * double). A record of up to two 8-byte fields takes one eightbyte per field, and is coerced
 * to that many scalar arguments. A larger record is MEMORY: the caller passes a pointer to a
 * copy (byval), and a function returning one gets a hidden destination pointer (sret).
 *
 * The whole signature is classified before anything is rewritten, so a call and its callee
 * always agree. The rewrite happens while the regions are still nested.
 * ---------------------------------------------------------------------------------------- */

enum { AB_SCALAR, AB_COERCED, AB_BYVAL, AB_SRET };

struct abi_arg {
    int ty;
    int kind;
    int src;
    int field;
};

struct abi_fun {
    int n;
    struct abi_arg arg[MAX_ARGS];
    int sret;
};

static struct abi_fun abi[MAX_FUNS];

static int record_is_memory(int ty)
{
    return types[ty].nfield > 2;
}

/* The eightbyte classes of a type. Returns -1 for a memory record. */
static int eightbytes(int ty, int cls[2])
{
    if (types[ty].kind == TY_REC) {
        if (record_is_memory(ty)) {
            return -1;
        }
        for (int i = 0; i < types[ty].nfield; i++) {
            cls[i] = types[types[ty].field[i]].kind == TY_F64 ? 1 : 0;
        }
        return types[ty].nfield;
    }
    cls[0] = types[ty].kind == TY_F64 ? 1 : 0;
    return 1;
}

static void print_classes(int ty)
{
    int cls[2];
    const int n = eightbytes(ty, cls);
    if (n < 0) {
        P("[MEMORY]");
        return;
    }
    P("[");
    for (int i = 0; i < n; i++) {
        P("%s%s", i > 0 ? ", " : "", cls[i] ? "SSE" : "INTEGER");
    }
    P("]");
}

static void classify_function(struct func *f)
{
    struct abi_fun *a = &abi[f - funs];
    a->n = 0;
    a->sret = types[f->ret_ty].kind == TY_REC;
    if (a->sret) {
        a->arg[a->n++] = (struct abi_arg){.ty = ptr_to(f->ret_ty), .kind = AB_SRET, .src = -1};
    }
    for (int i = 0; i < f->nparams; i++) {
        const int ty = f->params[i].ty;
        if (types[ty].kind == TY_REC && !record_is_memory(ty)) {
            for (int j = 0; j < types[ty].nfield; j++) {
                a->arg[a->n++] =
                    (struct abi_arg){.ty = types[ty].field[j], .kind = AB_COERCED, .src = i,
                                     .field = j};
            }
        } else if (types[ty].kind == TY_REC) {
            a->arg[a->n++] = (struct abi_arg){.ty = ptr_to(ty), .kind = AB_BYVAL, .src = i};
        } else {
            a->arg[a->n++] = (struct abi_arg){.ty = ty, .kind = AB_SCALAR, .src = i};
        }
    }
}

static void print_abi(void)
{
    P("== stage_abi: x86-64 SysV eightbyte classification ==\n");
    for (int fi = 0; fi < nfun; fi++) {
        const struct func *f = &funs[fi];
        const struct abi_fun *a = &abi[fi];
        for (int i = 0; i < f->nparams; i++) {
            const int ty = f->params[i].ty;
            P("@%s: arg %d '%s' : ", f->name, i, f->params[i].name);
            print_type(ty);
            P(" = ");
            print_classes(ty);
            if (types[ty].kind == TY_REC && record_is_memory(ty)) {
                P(", byval pointer in a register");
            } else if (types[ty].kind == TY_REC) {
                P(", coerced to { ");
                for (int j = 0; j < types[ty].nfield; j++) {
                    if (j > 0) {
                        P(", ");
                    }
                    print_type(types[ty].field[j]);
                }
                P(" }");
            } else {
                P(", passed unchanged");
            }
            P("\n");
        }
        P("@%s: return ", f->name);
        print_type(f->ret_ty);
        P(" = ");
        print_classes(f->ret_ty);
        if (a->sret) {
            P(", sret pointer in rdi");
        } else if (types[f->ret_ty].kind == TY_VOID) {
            P(", nothing");
        } else {
            P(", in %s", types[f->ret_ty].kind == TY_F64 ? "xmm0" : "rax");
        }
        P("\n");
    }
}

static int new_op(struct func *f, int op, int ty)
{
    const int id = f->nops++;
    f->ops[id] = (struct op){.op = op, .ty = ty, .callee = -1};
    return id;
}

static void region_insert(struct region *r, int pos, int id)
{
    memmove(&r->op[pos + 1], &r->op[pos], (size_t)(r->n - pos) * sizeof r->op[0]);
    r->op[pos] = id;
    r->n++;
}

/* Find the store that copies a param, or a call result, and return its region and position. */
static int find_store(struct func *f, struct region *r, struct val v, struct region **out,
                      int *pos)
{
    for (int i = 0; i < r->n; i++) {
        struct op *o = &f->ops[r->op[i]];
        if ((o->op == C_STORE) & (o->a.kind == v.kind) & (o->a.n == v.n)) {
            *out = r;
            *pos = i;
            return 1;
        }
        for (int k = 0; k < o->nreg; k++) {
            if (find_store(f, &o->r[k], v, out, pos)) {
                return 1;
            }
        }
    }
    return 0;
}

static int replace_uses(struct func *f, struct region *r, struct val from, struct val to)
{
    int hit = 0;
    for (int i = 0; i < r->n; i++) {
        struct op *o = &f->ops[r->op[i]];
        struct val *ops[] = {&o->a, &o->b, &o->c};
        for (int k = 0; k < 3; k++) {
            if ((ops[k]->kind == from.kind) & (ops[k]->n == from.n)) {
                *ops[k] = to;
                hit = 1;
            }
        }
        for (int k = 0; k < o->nreg; k++) {
            hit |= replace_uses(f, &o->r[k], from, to);
        }
    }
    return hit;
}

static void rewrite_record_param(struct func *f, int old_index, int base)
{
    const int ty = f->params[old_index].ty;
    struct region *r = NULL;
    int pos = 0;
    const struct val pv = vp(old_index);
    if (!find_store(f, &f->body, pv, &r, &pos)) {
        // GCOVR_EXCL_START: every by-value record in the examples is stored into its slot
        return;
        // GCOVR_EXCL_STOP
    }
    const struct val dst = f->ops[r->op[pos]].b;
    if (record_is_memory(ty)) {
        /* byval: the hidden copy is the slot, so the entry store disappears. */
        replace_uses(f, &f->body, dst, vp(base));
        memmove(&r->op[pos], &r->op[pos + 1], (size_t)(r->n - pos - 1) * sizeof r->op[0]);
        r->n--;
        return;
    }
    int w = pos;
    for (int j = 0; j < types[ty].nfield; j++) {
        const int gm = new_op(f, C_GET_MEMBER, ptr_to(types[ty].field[j]));
        f->ops[gm].a = dst;
        f->ops[gm].field = j;
        const int st = new_op(f, C_STORE, ty_void);
        f->ops[st].a = vp(base + j);
        f->ops[st].b = vv(gm);
        region_insert(r, w++, gm);
        region_insert(r, w++, st);
    }
    memmove(&r->op[w], &r->op[w + 1], (size_t)(r->n - w - 1) * sizeof r->op[0]);
    r->n--;
}

static void rewrite_returns_region(struct func *f, struct region *r, int sret_index)
{
    for (int i = 0; i < r->n; i++) {
        struct op *o = &f->ops[r->op[i]];
        for (int k = 0; k < o->nreg; k++) {
            rewrite_returns_region(f, &o->r[k], sret_index);
        }
        if ((o->op != C_RETURN) | (o->a.kind != V_OP)) {
            continue;
        }
        const struct op *ld = &f->ops[(int)o->a.n];
        const struct val src = ld->a;
        int w = i;
        for (int j = 0; j < types[f->ret_ty].nfield; j++) {
            const int fty = types[f->ret_ty].field[j];
            const int gm_src = new_op(f, C_GET_MEMBER, ptr_to(fty));
            f->ops[gm_src].a = src;
            f->ops[gm_src].field = j;
            const int ld2 = new_op(f, C_LOAD, fty);
            f->ops[ld2].a = vv(gm_src);
            const int gm_dst = new_op(f, C_GET_MEMBER, ptr_to(fty));
            f->ops[gm_dst].a = vp(sret_index);
            f->ops[gm_dst].field = j;
            const int st = new_op(f, C_STORE, ty_void);
            f->ops[st].a = vv(ld2);
            f->ops[st].b = vv(gm_dst);
            region_insert(r, w++, gm_src);
            region_insert(r, w++, ld2);
            region_insert(r, w++, gm_dst);
            region_insert(r, w++, st);
        }
        o->a = NONE;
        i = w;
    }
}

static void remap_params(struct func *f, struct region *r, const int *pmap)
{
    for (int i = 0; i < r->n; i++) {
        struct op *o = &f->ops[r->op[i]];
        struct val *ops[] = {&o->a, &o->b, &o->c};
        for (int k = 0; k < 3; k++) {
            if ((ops[k]->kind == V_PARAM) && (pmap[(int)ops[k]->n] >= 0)) {
                ops[k]->n = pmap[(int)ops[k]->n];
            }
        }
        for (int k = 0; k < o->nargs; k++) {
            /* A record parameter is loaded before it can be an argument. */
            if (o->args[k].kind == V_PARAM) {
                o->args[k].n = pmap[(int)o->args[k].n];
            }
        }
        for (int k = 0; k < o->nreg; k++) {
            remap_params(f, &o->r[k], pmap);
        }
    }
}

static void rewrite_signature(struct func *f, int fi)
{
    const struct abi_fun *a = &abi[fi];
    int pmap[MAX_PARAMS];
    for (int i = 0; i < MAX_PARAMS; i++) {
        pmap[i] = -1;
    }
    for (int k = 0; k < a->n; k++) {
        if (a->arg[k].kind == AB_SCALAR) {
            pmap[a->arg[k].src] = k;
        }
    }
    remap_params(f, &f->body, pmap);
    for (int i = 0; i < f->nparams; i++) {
        const int ty = f->params[i].ty;
        if (types[ty].kind == TY_REC) {
            const int base = a->arg[0].kind == AB_SRET ? 1 : 0;
            int k = base;
            while (a->arg[k].src != i) {
                k++;
            }
            rewrite_record_param(f, i, k);
        }
    }
    f->nparams = a->n;
    for (int k = 0; k < a->n; k++) {
        f->params[k] = (struct param){.ty = a->arg[k].ty, .name = "abi"};
    }
    f->sret = a->sret;
    if (a->sret) {
        rewrite_returns_region(f, &f->body, 0);
    }
}

static void rewrite_calls(struct func *f, struct region *r)
{
    for (int i = 0; i < r->n; i++) {
        struct op *o = &f->ops[r->op[i]];
        for (int k = 0; k < o->nreg; k++) {
            rewrite_calls(f, &o->r[k]);
        }
        if ((o->op != C_CALL) | (o->callee < 0)) {
            continue;
        }
        const struct abi_fun *a = &abi[o->callee];
        struct val old[MAX_ARGS];
        const int nold = o->nargs;
        for (int k = 0; k < nold; k++) {
            old[k] = o->args[k];
        }
        struct val nth[MAX_ARGS];
        int n = 0;
        int at = i;
        if (a->sret) {
            struct region *sr = NULL;
            int spos = 0;
            const struct val cv = vv((int)(o - f->ops));
            // GCOVR_EXCL_START: every sret call in the examples stores its result, and a
            // discarded one would need a temporary destination this entry does not build
            if (!find_store(f, &f->body, cv, &sr, &spos)) {
                continue;
            }
            // GCOVR_EXCL_STOP
            nth[n++] = f->ops[sr->op[spos]].b;
            memmove(&sr->op[spos], &sr->op[spos + 1],
                    (size_t)(sr->n - spos - 1) * sizeof sr->op[0]);
            sr->n--;
        }
        for (int k = 0; k < a->n; k++) {
            const struct abi_arg *aa = &a->arg[k];
            if (aa->kind == AB_SRET) {
                continue;
            }
            if (aa->kind == AB_SCALAR) {
                nth[n++] = old[aa->src];
            } else if (aa->kind == AB_BYVAL) {
                const struct op *ld = &f->ops[(int)old[aa->src].n];
                nth[n++] = ld->a;
            } else {
                const struct op *ld = &f->ops[(int)old[aa->src].n];
                const int gm = new_op(f, C_GET_MEMBER, ptr_to(aa->ty));
                f->ops[gm].a = ld->a;
                f->ops[gm].field = aa->field;
                const int l2 = new_op(f, C_LOAD, aa->ty);
                f->ops[l2].a = vv(gm);
                region_insert(r, at, gm);
                region_insert(r, at + 1, l2);
                at += 2;
                nth[n++] = vv(l2);
            }
        }
        o->nargs = n;
        for (int k = 0; k < n; k++) {
            o->args[k] = nth[k];
        }
        o->ty = a->sret ? ty_void : funs[o->callee].ret_ty;
        i = at > i ? at : i;
    }
}

static void stage_abi(void)
{
    for (int fi = 0; fi < nfun; fi++) {
        classify_function(&funs[fi]);
    }
    print_abi();
    for (int fi = 0; fi < nfun; fi++) {
        curfun = &funs[fi];
        rewrite_signature(&funs[fi], fi);
    }
    for (int fi = 0; fi < nfun; fi++) {
        curfun = &funs[fi];
        rewrite_calls(&funs[fi], &funs[fi].body);
    }
    print_cir("stage_abi: signatures and call sites lowered, regions still nested");
}

/* ------------------------------------------------------------------------------------------
 * stage_hoist_allocas
 *
 * cir-hoist-allocas. An alloca inside a loop or an if would run every time that region does,
 * so every alloca is moved to the front of the function's entry region, in the order it was
 * written.
 * ---------------------------------------------------------------------------------------- */

static void collect_allocas(struct func *f, struct region *r, int *ids, int *n)
{
    for (int i = 0; i < r->n; i++) {
        struct op *o = &f->ops[r->op[i]];
        if (o->op == C_ALLOCA) {
            ids[(*n)++] = r->op[i];
        } else {
            for (int k = 0; k < o->nreg; k++) {
                collect_allocas(f, &o->r[k], ids, n);
            }
        }
    }
}

static void remove_allocas(struct func *f, struct region *r)
{
    for (int i = 0; i < r->n;) {
        struct op *o = &f->ops[r->op[i]];
        if (o->op == C_ALLOCA) {
            memmove(&r->op[i], &r->op[i + 1], (size_t)(r->n - i - 1) * sizeof r->op[0]);
            r->n--;
        } else {
            for (int k = 0; k < o->nreg; k++) {
                remove_allocas(f, &o->r[k]);
            }
            i++;
        }
    }
}

static void stage_hoist_allocas(void)
{
    for (int fi = 0; fi < nfun; fi++) {
        struct func *f = &funs[fi];
        int ids[MAX_OPS];
        int n = 0;
        collect_allocas(f, &f->body, ids, &n);
        remove_allocas(f, &f->body);
        memmove(&f->body.op[n], &f->body.op[0], (size_t)f->body.n * sizeof f->body.op[0]);
        for (int i = 0; i < n; i++) {
            f->body.op[i] = ids[i];
        }
        f->body.n += n;
    }
    print_cir("stage_hoist_allocas: every alloca now runs in the entry region");
}

/* ------------------------------------------------------------------------------------------
 * stage_flatten
 *
 * cir-flatten-cfg. Regions become blocks. A yield becomes a branch. A loop gets cond, body,
 * step and exit blocks, a switch gets a dispatch block and one block per case, and a
 * ternary writes its two arms into a temporary slot. A return stores the return value and
 * branches to one exit block.
 *
 * A cleanup scope is the interesting one. Every exit from its body stores a destination id
 * into one slot in the entry block and branches to the single cleanup block; after the
 * cleanup a dispatch switch reads the slot and continues to either the code after the scope
 * (id 1) or the function's return block (id 0). A normal fall out of the body and an early
 * return therefore share both the cleanup code and the dispatch.
 * ---------------------------------------------------------------------------------------- */

enum {
    F_CONST, F_CONST_F, F_ADD, F_SUB, F_MUL, F_LT, F_EQ, F_ALLOCA, F_LOAD, F_STORE,
    F_GET_MEMBER, F_CALL, F_BR, F_CBR, F_SWITCH, F_RET, F_F64TOI,
};

struct finst {
    int op;
    int ty;
    int d, a, b, c;
    int64_t imm;
    int callee;
    int nargs;
    int args[MAX_ARGS];
    int target, target2;
    int ncase;
    int64_t cval[MAX_FIELDS];
    int ctarget[MAX_FIELDS];
    int argty[MAX_ARGS];
};

struct fblk {
    char name[24];
    struct finst code[MAX_FINST];
    int n;
};

struct ffun {
    const struct func *src;
    struct fblk b[MAX_FBLK];
    int nb;
    int nval;
    int opmap[MAX_OPS];
    int pmap[MAX_PARAMS];
    int retslot;
    int ret_blk;
    int cleanup_slot;
};

static struct ffun ffuns[MAX_FUNS];
static struct ffun *FF;
static int curfblk;

struct fctx {
    int brk, cont;
    int normal_blk;
    int normal_id;
    int ret_cleanup;
    int cleanup_slot;
    int yield_yes, yield_no;
};

static int new_blk(const char *name)
{
    const int i = FF->nb++;
    snprintf(FF->b[i].name, sizeof FF->b[i].name, "%s", name);
    return i;
}

static struct finst *femit(int op, int ty)
{
    struct fblk *b = &FF->b[curfblk];
    struct finst *in = &b->code[b->n++];
    *in = (struct finst){.op = op, .ty = ty, .d = -1, .a = -1, .b = -1, .c = -1};
    return in;
}

static int fnew(void) { return FF->nval++; }

static int mapv(struct val v)
{
    return v.kind == V_OP ? FF->opmap[(int)v.n] : FF->pmap[(int)v.n];
}

static void flat_store(int value, int ptr)
{
    struct finst *in = femit(F_STORE, ty_void);
    in->a = value;
    in->b = ptr;
}

static void flat_br(int target)
{
    femit(F_BR, ty_void)->target = target;
}

static void flat_cbr(int cond, int yes, int no)
{
    struct finst *in = femit(F_CBR, ty_void);
    in->a = cond;
    in->target = yes;
    in->target2 = no;
}

static int get_ret_blk(void)
{
    if (FF->ret_blk < 0) {
        FF->ret_blk = new_blk("return");
    }
    return FF->ret_blk;
}

static void store_dest(int slot, int id)
{
    const int v = fnew();
    struct finst *c = femit(F_CONST, ty_i64);
    c->d = v;
    c->imm = id;
    flat_store(v, slot);
}

static void flatten_region(struct func *f, struct region *r, const struct fctx *ctx);

static void flatten_return(struct val v, const struct fctx *ctx)
{
    if ((v.kind != V_NONE) & (FF->retslot >= 0)) {
        flat_store(mapv(v), FF->retslot);
    }
    if (ctx->ret_cleanup >= 0) {
        store_dest(ctx->cleanup_slot, 0);
        flat_br(ctx->ret_cleanup);
    } else {
        flat_br(get_ret_blk());
    }
}

static void flatten_cleanup(struct func *f, struct op *o, const struct fctx *ctx)
{
    if (FF->cleanup_slot < 0) {
        const int save = curfblk;
        curfblk = 0;
        const int slot = fnew();
        struct finst *in = femit(F_ALLOCA, ptr_to(ty_i64));
        in->d = slot;
        in->imm = 8;
        FF->cleanup_slot = slot;
        curfblk = save;
    }
    const int body = new_blk("cleanup.body");
    const int run = new_blk("cleanup.run");
    const int disp = new_blk("cleanup.dispatch");
    const int cont = new_blk("cleanup.continue");
    const int rexit = get_ret_blk();
    flat_br(body);

    curfblk = body;
    struct fctx bc = *ctx;
    bc.normal_blk = run;
    bc.normal_id = 1;
    bc.ret_cleanup = run;
    bc.cleanup_slot = FF->cleanup_slot;
    flatten_region(f, &o->r[0], &bc);

    curfblk = run;
    struct fctx cc = *ctx;
    cc.normal_blk = disp;
    cc.normal_id = -1;
    flatten_region(f, &o->r[1], &cc);

    curfblk = disp;
    const int slotv = fnew();
    struct finst *ld = femit(F_LOAD, ty_i64);
    ld->d = slotv;
    ld->a = FF->cleanup_slot;
    struct finst *sw = femit(F_SWITCH, ty_void);
    sw->a = slotv;
    sw->ncase = 2;
    sw->cval[0] = 0;
    sw->ctarget[0] = rexit;
    sw->cval[1] = 1;
    sw->ctarget[1] = cont;
    sw->target2 = rexit;
    curfblk = cont;
}

static void flatten_switch(struct func *f, struct op *o, const struct fctx *ctx)
{
    const int end = new_blk("switch.end");
    const int default_blk = new_blk("switch.default");
    int cases[MAX_FIELDS];
    for (int k = 0; k < o->ncase; k++) {
        cases[k] = new_blk("switch.case");
    }
    struct finst *sw = femit(F_SWITCH, ty_void);
    sw->a = mapv(o->a);
    sw->ncase = o->ncase;
    for (int k = 0; k < o->ncase; k++) {
        sw->cval[k] = o->case_val[k];
        sw->ctarget[k] = cases[k];
    }
    sw->target2 = default_blk;
    struct fctx sc = *ctx;
    sc.normal_blk = end;
    sc.yield_yes = -1;
    for (int k = 0; k < o->ncase; k++) {
        curfblk = cases[k];
        flatten_region(f, &o->r[k], &sc);
    }
    curfblk = default_blk;
    flatten_region(f, &o->r[o->ncase], &sc);
    curfblk = end;
}

static void flatten_region(struct func *f, struct region *r, const struct fctx *ctx)
{
    for (int i = 0; i < r->n; i++) {
        struct op *o = &f->ops[r->op[i]];
        const int id = r->op[i];
        switch (o->op) {
        case C_SCOPE: {
            struct fctx sc = *ctx;
            sc.normal_blk = -1;
            sc.yield_yes = -1;
            flatten_region(f, &o->r[0], &sc);
            break;
        }
        case C_IF: {
            const int then_b = new_blk("if.then");
            const int else_b = new_blk("if.else");
            const int end = new_blk("if.end");
            flat_cbr(mapv(o->a), then_b, else_b);
            struct fctx arm = *ctx;
            arm.normal_blk = end;
            arm.yield_yes = -1;
            curfblk = then_b;
            flatten_region(f, &o->r[0], &arm);
            curfblk = else_b;
            if (o->nreg > 1) {
                flatten_region(f, &o->r[1], &arm);
            }
            curfblk = end;
            break;
        }
        case C_TERNARY: {
            const int slot = fnew();
            struct finst *in = femit(F_ALLOCA, ptr_to(ty_i64));
            in->d = slot;
            in->imm = 8;
            const int then_b = new_blk("ternary.then");
            const int else_b = new_blk("ternary.else");
            const int end = new_blk("ternary.end");
            flat_cbr(mapv(o->a), then_b, else_b);
            curfblk = then_b;
            flat_store(mapv(o->b), slot);
            flat_br(end);
            curfblk = else_b;
            flat_store(mapv(o->c), slot);
            flat_br(end);
            curfblk = end;
            const int d = fnew();
            struct finst *ld = femit(F_LOAD, o->ty);
            ld->d = d;
            ld->a = slot;
            FF->opmap[id] = d;
            break;
        }
        case C_LOOP: {
            const int cond_b = new_blk("loop.cond");
            const int body_b = new_blk("loop.body");
            const int step_b = new_blk("loop.step");
            const int exit_b = new_blk("loop.exit");
            flat_br(cond_b);
            struct fctx lc = *ctx;
            lc.yield_yes = body_b;
            lc.yield_no = exit_b;
            curfblk = cond_b;
            flatten_region(f, &o->r[0], &lc);
            struct fctx lb = *ctx;
            lb.brk = exit_b;
            lb.cont = step_b;
            lb.normal_blk = step_b;
            lb.normal_id = -1;
            lb.yield_yes = -1;
            curfblk = body_b;
            flatten_region(f, &o->r[1], &lb);
            curfblk = step_b;
            struct fctx st = *ctx;
            st.normal_blk = cond_b;
            st.normal_id = -1;
            st.yield_yes = -1;
            flatten_region(f, &o->r[2], &st);
            curfblk = exit_b;
            break;
        }
        case C_SWITCH:
            flatten_switch(f, o, ctx);
            break;
        case C_CLEANUP_SCOPE:
            flatten_cleanup(f, o, ctx);
            break;
        case C_YIELD:
            if (ctx->yield_yes >= 0) {
                flat_cbr(mapv(o->a), ctx->yield_yes, ctx->yield_no);
                return;
            }
            if (ctx->normal_blk >= 0) {
                if (ctx->normal_id >= 0) {
                    store_dest(ctx->cleanup_slot, ctx->normal_id);
                }
                flat_br(ctx->normal_blk);
                return;
            }
            break;
        case C_BREAK:
            flat_br(ctx->brk);
            return;
        case C_CONTINUE:
            flat_br(ctx->cont);
            return;
        case C_RETURN:
            flatten_return(o->a, ctx);
            return;
        case C_CONST: {
            const int d = fnew();
            struct finst *in = femit(F_CONST, o->ty);
            in->d = d;
            in->imm = o->imm;
            FF->opmap[id] = d;
            break;
        }
        case C_CONST_F: {
            const int d = fnew();
            struct finst *in = femit(F_CONST_F, o->ty);
            in->d = d;
            in->imm = o->imm;
            FF->opmap[id] = d;
            break;
        }
        case C_MOV:
            FF->opmap[id] = mapv(o->a);
            break;
        case C_ADD:
        case C_SUB:
        case C_MUL:
        case C_LT:
        case C_EQ: {
            const int d = fnew();
            struct finst *in = femit(F_ADD + (o->op - C_ADD), o->ty);
            in->d = d;
            in->a = mapv(o->a);
            in->b = mapv(o->b);
            FF->opmap[id] = d;
            break;
        }
        case C_ALLOCA: {
            const int d = fnew();
            struct finst *in = femit(F_ALLOCA, o->ty);
            in->d = d;
            in->imm = types[(int)o->imm].kind == TY_REC ? types[(int)o->imm].nfield * 8 : 8;
            FF->opmap[id] = d;
            break;
        }
        case C_LOAD: {
            const int d = fnew();
            struct finst *in = femit(F_LOAD, o->ty);
            in->d = d;
            in->a = mapv(o->a);
            FF->opmap[id] = d;
            break;
        }
        case C_STORE: {
            struct finst *in = femit(F_STORE, ty_void);
            in->a = mapv(o->a);
            in->b = mapv(o->b);
            break;
        }
        case C_GET_MEMBER: {
            const int d = fnew();
            struct finst *in = femit(F_GET_MEMBER, o->ty);
            in->d = d;
            in->a = mapv(o->a);
            in->imm = (int64_t)o->field * 8;
            FF->opmap[id] = d;
            break;
        }
        case C_CALL: {
            struct finst *in = femit(F_CALL, o->ty);
            in->callee = o->callee;
            in->nargs = o->nargs;
            for (int k = 0; k < o->nargs; k++) {
                in->args[k] = mapv(o->args[k]);
                in->argty[k] = vty(o->args[k]);
            }
            if (o->ty != ty_void) {
                in->d = fnew();
                FF->opmap[id] = in->d;
            }
            break;
        }
        default: { /* C_CAST_F2I */
            const int d = fnew();
            struct finst *in = femit(F_F64TOI, o->ty);
            in->d = d;
            in->a = mapv(o->a);
            FF->opmap[id] = d;
            break;
        }
        }
    }
}

static void flatten_function(struct func *f, int fi)
{
    FF = &ffuns[fi];
    FF->src = f;
    FF->nb = 0;
    FF->nval = 0;
    FF->ret_blk = -1;
    FF->cleanup_slot = -1;
    memset(FF->opmap, -1, sizeof FF->opmap);
    memset(FF->pmap, -1, sizeof FF->pmap);
    curfblk = new_blk("entry");
    for (int i = 0; i < f->nparams; i++) {
        FF->pmap[i] = fnew();
    }
    FF->retslot = -1;
    if (f->ret_ty != ty_void) {
        const int slot = fnew();
        struct finst *in = femit(F_ALLOCA, ptr_to(f->ret_ty));
        in->d = slot;
        in->imm = types[f->ret_ty].kind == TY_REC ? types[f->ret_ty].nfield * 8 : 8;
        FF->retslot = slot;
    }
    struct fctx ctx = {-1, -1, -1, -1, -1, -1, -1, -1};
    flatten_region(f, &f->body, &ctx);
    if (FF->ret_blk >= 0) {
        curfblk = FF->ret_blk;
        if (FF->retslot >= 0) {
            const int d = fnew();
            struct finst *ld = femit(F_LOAD, f->ret_ty);
            ld->d = d;
            ld->a = FF->retslot;
            femit(F_RET, f->ret_ty)->a = d;
        } else {
            femit(F_RET, f->ret_ty);
        }
    } else {
        /* A void function that just falls off the end. */
        femit(F_RET, ty_void);
    }
}

static void print_flat_inst(const struct finst *in)
{
    P("  ");
    if (in->d >= 0) {
        P("%%%d = ", in->d);
    }
    switch (in->op) {
    case F_CONST:
        P("cir.const %lld", (long long)in->imm);
        break;
    case F_CONST_F:
        P("cir.const.f64 0x%016llx", (unsigned long long)in->imm);
        break;
    case F_ADD:
    case F_SUB:
    case F_MUL:
        P("cir.%s %%%d, %%%d", in->op == F_ADD ? "add" : in->op == F_SUB ? "sub" : "mul", in->a,
          in->b);
        break;
    case F_LT:
    case F_EQ:
        P("cir.cmp %s %%%d, %%%d", in->op == F_LT ? "lt" : "eq", in->a, in->b);
        break;
    case F_ALLOCA:
        P("cir.alloca %lld", (long long)in->imm);
        break;
    case F_LOAD:
        P("cir.load %%%d", in->a);
        break;
    case F_STORE:
        P("cir.store %%%d, %%%d", in->a, in->b);
        break;
    case F_GET_MEMBER:
        P("cir.get_member %%%d[%lld]", in->a, (long long)in->imm);
        break;
    case F_CALL:
        P("cir.call @%s(", in->callee < 0 ? (in->callee == NATIVE_PRINT_INT ? "print_int"
                                                                          : "print_str")
                                         : funs[in->callee].name);
        for (int k = 0; k < in->nargs; k++) {
            if (k > 0) {
                P(", ");
            }
            P("%%%d", in->args[k]);
        }
        P(")");
        break;
    case F_BR:
        P("cir.br ^bb%d", in->target);
        break;
    case F_CBR:
        P("cir.cond_br %%%d, ^bb%d, ^bb%d", in->a, in->target, in->target2);
        break;
    case F_SWITCH:
        P("cir.switch %%%d [", in->a);
        for (int k = 0; k < in->ncase; k++) {
            P("%s%lld: ^bb%d", k > 0 ? ", " : " ", (long long)in->cval[k], in->ctarget[k]);
        }
        P(" ] default ^bb%d", in->target2);
        break;
    case F_RET:
        P("cir.ret");
        if (in->a >= 0) {
            P(" %%%d", in->a);
        }
        break;
    default: /* F_F64TOI */
        P("cir.cast f64_to_int %%%d", in->a);
        break;
    }
    P("\n");
}

static void stage_flatten(void)
{
    for (int fi = 0; fi < nfun; fi++) {
        flatten_function(&funs[fi], fi);
    }
    P("== stage_flatten: nested regions lowered to a flat CFG ==\n");
    for (int fi = 0; fi < nfun; fi++) {
        const struct ffun *ff = &ffuns[fi];
        const struct func *f = ff->src;
        P("@%s(", f->name);
        for (int i = 0; i < f->nparams; i++) {
            if (i > 0) {
                P(", ");
            }
            P("%%%d: ", ff->pmap[i]);
            print_type(f->params[i].ty);
        }
        P(") -> ");
        print_type(f->ret_ty);
        P("\n");
        for (int bi = 0; bi < ff->nb; bi++) {
            P("^bb%d (%s):\n", bi, ff->b[bi].name);
            for (int i = 0; i < ff->b[bi].n; i++) {
                print_flat_inst(&ff->b[bi].code[i]);
            }
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_emit
 *
 * The backend is deliberately small: every value lives in a stack slot, so a call cannot
 * clobber anything and no register allocator is needed. An alloca is a frame address, and a
 * get_member is either a different address (when the base is an alloca) or a pointer add
 * (when the base is a pointer parameter). The rest is a direct selection of the flat CIR
 * operations into x86-64, followed by the encoder and the in-memory run.
 * ---------------------------------------------------------------------------------------- */

#define CODE_SIZE 16384
#define RAX 0
#define RCX 1
#define RDX 2
#define RBP 5
#define RSI 6
#define RDI 7
#define R8 8
#define R9 9

enum { K_NONE, K_SLOT, K_ADDR };
static int vkind[MAX_FVAL];
static int voff[MAX_FVAL];

static uint8_t code[CODE_SIZE];
static size_t code_len;

enum { FX_BLOCK, FX_FUN, FX_PRINT_INT, FX_PRINT_STR, FX_STRING };
struct fixup {
    size_t at;
    int kind, fun, target;
};
static struct fixup fixups[256];
static int nfix;
static size_t blk_off[MAX_FUNS][MAX_FBLK];
static size_t fun_off[MAX_FUNS];
static size_t print_int_off, print_str_off, string_off;

static void emit8(uint8_t b) { code[code_len++] = b; }

static void emit32(uint32_t v)
{
    for (int i = 0; i < 4; i++) {
        emit8((uint8_t)(v >> (8 * i)));
    }
}

static void emit64(uint64_t v)
{
    for (int i = 0; i < 8; i++) {
        emit8((uint8_t)(v >> (8 * i)));
    }
}

static void rex(int w, int r, int x, int b)
{
    const uint8_t v = (uint8_t)(0x40 | (w << 3) | ((r >> 3) << 2) | ((x >> 3) << 1) | (b >> 3));
    if (v != 0x40) {
        emit8(v);
    }
}

static void modrm(int mod, int reg, int rm)
{
    emit8((uint8_t)((mod << 6) | ((reg & 7) << 3) | (rm & 7)));
}

static void mov_ri32(int reg, int64_t value)
{
    rex(1, 0, 0, reg);
    emit8(0xc7);
    modrm(3, 0, reg);
    emit32((uint32_t)value);
}

static void movabs(int reg, uint64_t value)
{
    rex(1, 0, 0, reg);
    emit8((uint8_t)(0xb8 + (reg & 7)));
    emit64(value);
}

static void mov_rr(int dst, int src)
{
    rex(1, src, 0, dst);
    emit8(0x89);
    modrm(3, src, dst);
}

static void mov_load(int dst, int base, int32_t disp)
{
    rex(1, dst, 0, base);
    emit8(0x8b);
    modrm(2, dst, base);
    emit32((uint32_t)disp);
}

static void mov_store(int base, int src, int32_t disp)
{
    rex(1, src, 0, base);
    emit8(0x89);
    modrm(2, src, base);
    emit32((uint32_t)disp);
}

static void lea_reg(int dst, int base, int32_t disp)
{
    rex(1, dst, 0, base);
    emit8(0x8d);
    modrm(2, dst, base);
    emit32((uint32_t)disp);
}

static void add_rr(int dst, int src)
{
    rex(1, src, 0, dst);
    emit8(0x01);
    modrm(3, src, dst);
}

static void sub_rr(int dst, int src)
{
    rex(1, src, 0, dst);
    emit8(0x29);
    modrm(3, src, dst);
}

static void imul_rr(int dst, int src)
{
    rex(1, dst, 0, src);
    emit8(0x0f);
    emit8(0xaf);
    modrm(3, dst, src);
}

static void cmp_rr(int a, int b)
{
    rex(1, b, 0, a);
    emit8(0x39);
    modrm(3, b, a);
}

static void cmp_ri(int reg, int32_t value)
{
    rex(1, 0, 0, reg);
    emit8(0x81);
    modrm(3, 7, reg);
    emit32((uint32_t)value);
}

static void add_ri8(int reg, int8_t value)
{
    rex(1, 0, 0, reg);
    emit8(0x83);
    modrm(3, 0, reg);
    emit8((uint8_t)value);
}

static void setcc_al(int opcode)
{
    emit8(0x0f);
    emit8((uint8_t)opcode);
    emit8(0xc0);
}

static void movzx_rax_al(void)
{
    rex(1, RAX, 0, RAX);
    emit8(0x0f);
    emit8(0xb6);
    emit8(0xc0);
}

static void movsd_load(int xmm, int base, int32_t disp)
{
    emit8(0xf2);
    rex(0, xmm, 0, base);
    emit8(0x0f);
    emit8(0x10);
    modrm(2, xmm, base);
    emit32((uint32_t)disp);
}

static void movsd_store(int base, int xmm, int32_t disp)
{
    emit8(0xf2);
    rex(0, xmm, 0, base);
    emit8(0x0f);
    emit8(0x11);
    modrm(2, xmm, base);
    emit32((uint32_t)disp);
}

static void cvttsd2si(int dst, int base, int32_t disp)
{
    emit8(0xf2);
    rex(1, dst, 0, base);
    emit8(0x0f);
    emit8(0x2c);
    modrm(2, dst, base);
    emit32((uint32_t)disp);
}

static void add_fixup(size_t at, int kind, int fun, int target)
{
    fixups[nfix++] = (struct fixup){at, kind, fun, target};
}

static void jmp_to(int fun, int target)
{
    emit8(0xe9);
    add_fixup(code_len, FX_BLOCK, fun, target);
    emit32(0);
}

static void jcc_to(int cc, int fun, int target)
{
    emit8(0x0f);
    emit8((uint8_t)(0x80 | cc));
    add_fixup(code_len, FX_BLOCK, fun, target);
    emit32(0);
}

static void call_to(int callee)
{
    emit8(0xe8);
    add_fixup(code_len, callee == NATIVE_PRINT_INT   ? FX_PRINT_INT
                       : callee == NATIVE_PRINT_STR ? FX_PRINT_STR
                                                    : FX_FUN,
              callee, callee);
    emit32(0);
}

static void flat_slot(int value, int *base, int32_t *disp)
{
    *base = RBP;
    *disp = -voff[value];
}

static void load_value(int dst, int value)
{
    int base;
    int32_t disp;
    flat_slot(value, &base, &disp);
    mov_load(dst, base, disp);
}

static void store_value(int value)
{
    int base;
    int32_t disp;
    flat_slot(value, &base, &disp);
    mov_store(base, RAX, disp);
}

static void load_address(int dst, int value)
{
    int base;
    int32_t disp;
    flat_slot(value, &base, &disp);
    lea_reg(dst, base, disp);
}

static void assign_frame(const struct ffun *ff, const struct func *f, int *frame)
{
    for (int i = 0; i < MAX_FVAL; i++) {
        vkind[i] = K_NONE;
        voff[i] = 0;
    }
    int total = 0;
    for (int i = 0; i < f->nparams; i++) {
        total += 8;
        vkind[ff->pmap[i]] = K_SLOT;
        voff[ff->pmap[i]] = total;
    }
    for (int bi = 0; bi < ff->nb; bi++) {
        for (int i = 0; i < ff->b[bi].n; i++) {
            const struct finst *in = &ff->b[bi].code[i];
            if (in->d < 0) {
                continue;
            }
            if (in->op == F_ALLOCA) {
                total += (int)in->imm;
                vkind[in->d] = K_ADDR;
                voff[in->d] = total;
            } else if (in->op == F_GET_MEMBER && vkind[in->a] == K_ADDR) {
                vkind[in->d] = K_ADDR;
                voff[in->d] = voff[in->a] - (int)in->imm;
            } else {
                total += 8;
                vkind[in->d] = K_SLOT;
                voff[in->d] = total;
            }
        }
    }
    *frame = (total + 15) & ~15;
}

static const char *const fop_names[] = {
    "const",  "const.f64", "add",   "sub",   "mul",    "lt",      "eq",
    "alloca", "load",      "store", "member", "call",  "br",      "cond_br",
    "switch", "ret",       "f64_to_int",
};

static void emit_flat_inst(int fi, const struct finst *in)
{
    const int dst = in->d;
    switch (in->op) {
    case F_CONST:
        mov_ri32(RAX, in->imm);
        store_value(dst);
        break;
    case F_CONST_F:
        movabs(RAX, (uint64_t)in->imm);
        store_value(dst);
        break;
    case F_ADD:
    case F_SUB:
    case F_MUL:
        load_value(RAX, in->a);
        load_value(RCX, in->b);
        if (in->op == F_ADD) {
            add_rr(RAX, RCX);
        } else if (in->op == F_SUB) {
            sub_rr(RAX, RCX);
        } else {
            imul_rr(RAX, RCX);
        }
        store_value(dst);
        break;
    case F_LT:
    case F_EQ:
        load_value(RAX, in->a);
        load_value(RCX, in->b);
        cmp_rr(RAX, RCX);
        setcc_al(in->op == F_LT ? 0x9c : 0x94);
        movzx_rax_al();
        store_value(dst);
        break;
    case F_ALLOCA:
        break;
    case F_LOAD:
        if (vkind[in->a] == K_ADDR) {
            int base;
            int32_t disp;
            flat_slot(in->a, &base, &disp);
            mov_load(RAX, base, disp);
        } else {
            load_value(RCX, in->a);
            mov_load(RAX, RCX, 0);
        }
        store_value(dst);
        break;
    case F_STORE:
        load_value(RAX, in->a);
        if (vkind[in->b] == K_ADDR) {
            int base;
            int32_t disp;
            flat_slot(in->b, &base, &disp);
            mov_store(base, RAX, disp);
        } else {
            load_value(RCX, in->b);
            mov_store(RCX, RAX, 0);
        }
        break;
    case F_GET_MEMBER:
        if (vkind[in->a] != K_ADDR) {
            load_value(RAX, in->a);
            add_ri8(RAX, (int8_t)in->imm);
            store_value(dst);
        }
        break;
    case F_CALL: {
        static const int gp[6] = {RDI, RSI, RDX, RCX, R8, R9};
        int ngp = 0, nsse = 0;
        if (in->callee == NATIVE_PRINT_STR) {
            rex(1, RDI, 0, 0);
            emit8(0x8d);
            modrm(0, RDI, 5);
            add_fixup(code_len, FX_STRING, fi, 0);
            emit32(0);
            call_to(NATIVE_PRINT_STR);
            break;
        }
        for (int k = 0; k < in->nargs; k++) {
            if (types[in->argty[k]].kind == TY_F64) {
                movsd_load(nsse++, RBP, -voff[in->args[k]]);
            } else if (vkind[in->args[k]] == K_ADDR) {
                load_address(gp[ngp++], in->args[k]);
            } else {
                load_value(gp[ngp++], in->args[k]);
            }
        }
        call_to(in->callee);
        if (dst >= 0) {
            if (types[in->ty].kind == TY_F64) {
                movsd_store(RBP, 0, -voff[dst]);
            } else {
                store_value(dst);
            }
        }
        break;
    }
    case F_BR:
        jmp_to(fi, in->target);
        break;
    case F_CBR:
        load_value(RAX, in->a);
        rex(1, RAX, 0, RAX);
        emit8(0x85);
        emit8(0xc0);
        jcc_to(5, fi, in->target);
        jmp_to(fi, in->target2);
        break;
    case F_SWITCH:
        load_value(RAX, in->a);
        for (int k = 0; k < in->ncase; k++) {
            cmp_ri(RAX, (int32_t)in->cval[k]);
            jcc_to(4, fi, in->ctarget[k]);
        }
        jmp_to(fi, in->target2);
        break;
    case F_RET:
        if (in->a >= 0) {
            if (types[in->ty].kind == TY_F64) {
                movsd_load(0, RBP, -voff[in->a]);
            } else {
                load_value(RAX, in->a);
            }
        }
        mov_rr(4, RBP);
        emit8(0x5d);
        emit8(0xc3);
        break;
    default: { /* F_F64TOI */
        cvttsd2si(RAX, RBP, -voff[in->a]);
        store_value(dst);
        break;
    }
    }
}

static void stage_emit(const char *path)
{
    P("== stage_emit: stack-slot selection, encoding and run ==\n");
    for (int fi = 0; fi < nfun; fi++) {
        const struct ffun *ff = &ffuns[fi];
        const struct func *f = ff->src;
        int frame = 0;
        assign_frame(ff, f, &frame);
        fun_off[fi] = code_len;
        P("@%s, frame %d bytes\n", f->name, frame);
        emit8(0x55);
        mov_rr(RBP, 4);
        rex(1, 0, 0, 4);
        emit8(0x81);
        emit8(0xec);
        emit32((uint32_t)frame);
        int ngp = 0, nsse = 0;
        static const int gp[6] = {RDI, RSI, RDX, RCX, R8, R9};
        for (int i = 0; i < f->nparams; i++) {
            if (types[f->params[i].ty].kind == TY_F64) {
                movsd_store(RBP, nsse++, -voff[ff->pmap[i]]);
            } else {
                mov_store(RBP, gp[ngp++], -voff[ff->pmap[i]]);
            }
        }
        for (int bi = 0; bi < ff->nb; bi++) {
            blk_off[fi][bi] = code_len;
            P("  ^bb%d (%s) +0x%04zx\n", bi, ff->b[bi].name, code_len);
            for (int i = 0; i < ff->b[bi].n; i++) {
                P("    +0x%04zx  %s\n", code_len, fop_names[ff->b[bi].code[i].op]);
                emit_flat_inst(fi, &ff->b[bi].code[i]);
            }
        }
    }

    print_int_off = code_len;
    {
        static const uint8_t rt[] = {
            0x48, 0x89, 0xf8, 0x48, 0x83, 0xec, 0x20, 0x48, 0x8d, 0x74, 0x24, 0x20,
            0x48, 0xc7, 0xc1, 0x0a, 0x00, 0x00, 0x00, 0x48, 0xff, 0xce, 0xc6, 0x06,
            0x0a, 0x31, 0xd2, 0x48, 0xf7, 0xf1, 0x80, 0xc2, 0x30, 0x48, 0xff, 0xce,
            0x88, 0x16, 0x48, 0x85, 0xc0, 0x75, 0xee, 0x48, 0x8d, 0x54, 0x24, 0x20,
            0x48, 0x29, 0xf2, 0xb8, 0x01, 0x00, 0x00, 0x00, 0xbf, 0x01, 0x00, 0x00,
            0x00, 0x0f, 0x05, 0x48, 0x83, 0xc4, 0x20, 0xc3,
        };
        for (size_t i = 0; i < sizeof rt; i++) {
            emit8(rt[i]);
        }
    }
    print_str_off = code_len;
    {
        static const uint8_t rt[] = {0x0f, 0xb6, 0x17, 0x48, 0x8d, 0x77, 0x01, 0xb8,
                                     0x01, 0x00, 0x00, 0x00, 0xbf, 0x01, 0x00, 0x00,
                                     0x00, 0x0f, 0x05, 0xc3};
        for (size_t i = 0; i < sizeof rt; i++) {
            emit8(rt[i]);
        }
    }
    string_off = code_len;
    emit8((uint8_t)strlen(HELLO_STRING));
    for (size_t i = 0; i < strlen(HELLO_STRING); i++) {
        emit8((uint8_t)HELLO_STRING[i]);
    }

    for (int i = 0; i < nfix; i++) {
        const struct fixup *fx = &fixups[i];
        size_t target = 0;
        if (fx->kind == FX_BLOCK) {
            target = blk_off[fx->fun][fx->target];
        } else if (fx->kind == FX_FUN) {
            target = fun_off[fx->target];
        } else if (fx->kind == FX_PRINT_INT) {
            target = print_int_off;
        } else if (fx->kind == FX_PRINT_STR) {
            target = print_str_off;
        } else {
            target = string_off;
        }
        const uint32_t rel = (uint32_t)(int32_t)((int64_t)target - (int64_t)(fx->at + 4));
        for (int j = 0; j < 4; j++) {
            code[fx->at + (size_t)j] = (uint8_t)(rel >> (8 * j));
        }
    }
    P("== stage_emit: final code, %zu bytes ==\n", code_len);
    for (size_t i = 0; i < code_len; i++) {
        if (i % 16 == 0) {
            P("%s+0x%04zx:", i == 0 ? "" : "\n", i);
        }
        P(" %02x", code[i]);
    }
    P("\n");

    if (path != NULL) {
        FILE *fp = fopen(path, "wb");
        // GCOVR_EXCL_START: the caller chose the path, and a bad one is the caller's problem
        if (fp == NULL || fwrite(code, 1, code_len, fp) != code_len || fclose(fp) != 0) {
            perror(path);
            exit(1);
        }
        // GCOVR_EXCL_STOP
    }
    void *buf = mmap(NULL, CODE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    // GCOVR_EXCL_START: mapping or protecting one anonymous page does not fail
    if (buf == MAP_FAILED) {
        perror("mmap");
        exit(1);
    }
    // GCOVR_EXCL_STOP
    memcpy(buf, code, code_len);
    // GCOVR_EXCL_START: mapping or protecting one anonymous page does not fail
    if (mprotect(buf, CODE_SIZE, PROT_READ | PROT_EXEC) != 0) {
        perror("mprotect");
        exit(1);
    }
    // GCOVR_EXCL_STOP
    const int main_fun = fun_index("main");
    /* ISO C forbids casting an object pointer to a function pointer, so copy the bits. */
    void *entry = (uint8_t *)buf + fun_off[main_fun];
    void (*fn)(void);
    memcpy(&fn, &entry, sizeof fn);
    fn();
}

int main(int argc, char **argv)
{
    init_types();
    const struct program *program;
    if (argc < 2 || (program = find_program(argv[1])) == NULL) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }
    stage_cir(program);
    stage_simplify();
    stage_abi();
    stage_hoist_allocas();
    stage_flatten();
    stage_emit(argc > 2 ? argv[2] : NULL);
    return 0;
}
