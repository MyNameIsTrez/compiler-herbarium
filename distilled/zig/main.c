/*
 * zig: a cut-down version of Zig's semantic analysis, from untyped ZIR to typed AIR.
 *
 * Real Zig's AstGen emits untyped ZIR for a whole file. Sema (src/Sema.zig) then walks
 * that instruction stream, checks types, evaluates whatever is comptime-known, and
 * lowers each function to typed AIR (src/Air.zig). Types and values live in the
 * InternPool (src/InternPool.zig), which gives every distinct one a stable index, so a
 * type or a generic function instance that is asked for twice comes back with the same
 * id. This entry hardcodes the ZIR, runs a Sema that lowers it to AIR, and interprets
 * the AIR. It generates no machine code, so the code.bin argument is ignored.
 *
 * Usage: ./a.out <example> [code.bin]
 *   stdout is the program's output, stderr the dump after each stage.
 *
 * Stages:
 *   stage_zir   build and print the untyped ZIR: bodies, blocks, params, locals,
 *               arithmetic, comparisons, condbr, calls, comptime blocks and ret
 *   stage_sema  type-check the ZIR and lower it to AIR; iterate comptime loops and
 *               calls, skip the dead side of a comptime condbr, instantiate generics
 *   stage_air   print the typed AIR of every analyzed function
 *   stage_run   interpret the AIR and print the program's output
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------------------------------
 * InternPool: types and values, each distinct one with a stable index.
 * ---------------------------------------------------------------------------------------- */

#define MAX_TYPES 64
#define MAX_VALS 512
#define MAX_STRINGS 8
#define MAX_PARAMS 4

enum ty_kind {
    TY_VOID,
    TY_BOOL,
    TY_COMPTIME_INT,
    TY_INT,
    TY_STR,
    TY_TYPE,
    TY_PTR,
    TY_FN,
};

struct ip_type {
    enum ty_kind kind;
    int bits;      /* TY_INT: 8 or 64 */
    int is_signed; /* TY_INT */
    int child;     /* TY_PTR */
    int ret;       /* TY_FN */
    int nparams;   /* TY_FN */
    int params[MAX_PARAMS];
    int generic; /* TY_FN has an anytype parameter */
};

enum val_kind {
    V_VOID,
    V_BOOL,
    V_INT,
    V_STR,
    V_TYPE,
    V_FUNC,
};

struct ip_val {
    enum val_kind kind;
    int ty;
    uint64_t bits;
    int str;
    int type_id;
    int decl;
    int fn_inst; /* index into fn_insts, or -1 for a function declaration */
};

struct fn_inst {
    int decl;
    int sig;                  /* interned `fn` type */
    int ret;                  /* interned return type */
    int nargs;                /* comptime arguments, one per type parameter */
    int args[MAX_PARAMS];     /* interned values */
    int value;                /* interned V_FUNC value */
    int air_fn;               /* index into air_fns, or -1 until analyzed */
    int analyzing;
};

static struct ip_type ip_types[MAX_TYPES];
static int ip_ntypes;
static struct ip_val ip_vals[MAX_VALS];
static int ip_nvals;
static struct fn_inst fn_insts[MAX_PARAMS * 4];
static int ip_nfn_insts;
static const char *ip_strings[MAX_STRINGS];
static int ip_nstrings;

/* Append to a fixed buffer without a branch that no example can take. */
static void buf_add(char *buf, size_t cap, const char *s)
{
    strncat(buf, s, cap - strlen(buf) - 1);
}

static void buf_add_uint(char *buf, size_t cap, uint64_t v)
{
    char tmp[32];
    sprintf(tmp, "%llu", (unsigned long long)v);
    buf_add(buf, cap, tmp);
}

static void type_str(int ty, char *buf, size_t cap)
{
    const struct ip_type *t = &ip_types[ty];
    char inner[80];
    buf[0] = '\0';
    switch (t->kind) { // GCOVR_EXCL_BR_LINE: every type kind has a case
    case TY_VOID:
        buf_add(buf, cap, "void");
        break;
    case TY_BOOL:
        buf_add(buf, cap, "bool");
        break;
    case TY_COMPTIME_INT:
        buf_add(buf, cap, "comptime_int");
        break;
    case TY_INT:
        buf_add(buf, cap, t->is_signed ? "i" : "u");
        buf_add_uint(buf, cap, (uint64_t)t->bits);
        break;
    case TY_STR:
        buf_add(buf, cap, "str");
        break;
    case TY_TYPE:
        buf_add(buf, cap, "type");
        break;
    case TY_PTR:
        type_str(t->child, inner, sizeof inner);
        buf_add(buf, cap, "*");
        buf_add(buf, cap, inner);
        break;
    case TY_FN:
        buf_add(buf, cap, "fn");
        break;
    }
}

static int ip_type_void;
static int ip_type_bool;
static int ip_type_comptime_int;
static int ip_type_i64;
static int ip_type_str;
static int ip_type_type;
static int ip_type_fn;

static int same_type(const struct ip_type *a, const struct ip_type *b)
{
    return memcmp(a, b, sizeof *a) == 0;
}

/* Intern a type. A repeat returns the existing index, so two identical generic
 * instantiations are the same type. */
static int ip_intern_type(const struct ip_type *want)
{
    for (int i = 0; i < ip_ntypes; i++) {
        if (same_type(&ip_types[i], want))
            return i;
    }
    int id = ip_ntypes;
    ip_ntypes++;
    ip_types[id] = *want;
    char name[80];
    type_str(id, name, sizeof name);
    fprintf(stderr, "intern_pool: type %s -> type #%d\n", name, id);
    return id;
}

static int ip_ptr_type(int child)
{
    struct ip_type t;
    memset(&t, 0, sizeof t);
    t.kind = TY_PTR;
    t.child = child;
    t.bits = 0;
    t.is_signed = 0;
    t.ret = 0;
    t.nparams = 0;
    t.generic = 0;
    return ip_intern_type(&t);
}

/* Intern a value. A repeat returns the existing index; the pool is searched linearly. */
static int ip_intern_val(const struct ip_val *want)
{
    for (int i = 0; i < ip_nvals; i++)
        if (memcmp(&ip_vals[i], want, sizeof *want) == 0)
            return i;
    int id = ip_nvals;
    ip_nvals++;
    ip_vals[id] = *want;
    return id;
}

static int ip_int_val(int ty, uint64_t bits)
{
    struct ip_val v;
    memset(&v, 0, sizeof v);
    v.kind = V_INT;
    v.ty = ty;
    v.bits = bits;
    v.type_id = 0;
    v.decl = -1;
    v.fn_inst = -1;
    return ip_intern_val(&v);
}

static int ip_bool_val(int b)
{
    struct ip_val v;
    memset(&v, 0, sizeof v);
    v.kind = V_BOOL;
    v.ty = ip_type_bool;
    v.bits = (uint64_t)(b != 0);
    v.type_id = 0;
    v.decl = -1;
    v.fn_inst = -1;
    return ip_intern_val(&v);
}

static int ip_str_val(int str)
{
    struct ip_val v;
    memset(&v, 0, sizeof v);
    v.kind = V_STR;
    v.ty = ip_type_str;
    v.str = str;
    v.type_id = 0;
    v.decl = -1;
    v.fn_inst = -1;
    return ip_intern_val(&v);
}

static int ip_type_val(int ty)
{
    struct ip_val v;
    memset(&v, 0, sizeof v);
    v.kind = V_TYPE;
    v.ty = ip_type_type;
    v.type_id = ty;
    v.str = 0;
    v.decl = -1;
    v.fn_inst = -1;
    return ip_intern_val(&v);
}

static int ip_void_val(int ty)
{
    struct ip_val v;
    memset(&v, 0, sizeof v);
    v.kind = V_VOID;
    v.ty = ty;
    v.type_id = 0;
    v.decl = -1;
    v.fn_inst = -1;
    return ip_intern_val(&v);
}

static int ip_func_val(int decl, int inst, int sig)
{
    struct ip_val v;
    memset(&v, 0, sizeof v);
    v.kind = V_FUNC;
    v.ty = sig;
    v.type_id = 0;
    v.decl = decl;
    v.fn_inst = inst;
    return ip_intern_val(&v);
}

static const char *decl_name(int decl);

static void val_str(int val, char *buf, size_t cap)
{
    const struct ip_val *v = &ip_vals[val];
    char tn[80];
    buf[0] = '\0';
    switch (v->kind) { // GCOVR_EXCL_BR_LINE: every value kind has a case
    case V_VOID:
        buf_add(buf, cap, "void");
        break;
    case V_BOOL:
        buf_add(buf, cap, v->bits ? "true" : "false");
        break;
    case V_INT: {
        char digits[32];
        if (ip_types[v->ty].is_signed)
            sprintf(digits, "%lld", (long long)(int64_t)v->bits);
        else
            sprintf(digits, "%llu", (unsigned long long)v->bits);
        type_str(v->ty, tn, sizeof tn);
        buf_add(buf, cap, tn);
        buf_add(buf, cap, "(");
        buf_add(buf, cap, digits);
        buf_add(buf, cap, ")");
        break;
    }
    case V_STR:
        buf_add(buf, cap, "\"");
        buf_add(buf, cap, ip_strings[v->str]);
        buf_add(buf, cap, "\"");
        break;
    case V_TYPE:
        type_str(v->type_id, tn, sizeof tn);
        buf_add(buf, cap, tn);
        break;
    case V_FUNC:
        buf_add(buf, cap, "@");
        buf_add(buf, cap, decl_name(v->decl));
        break;
    }
}

static int intern_str(const char *s)
{
    int id = ip_nstrings;
    ip_nstrings++;
    ip_strings[id] = s;
    return id;
}

/* ------------------------------------------------------------------------------------------
 * ZIR: the untyped front-end IR. Instructions produce values, and a block, a condbr or a
 * loop carries its bodies as index lists, as Zir.zig stores a body slice in `extra`.
 * ---------------------------------------------------------------------------------------- */

#define MAX_DECLS 8
#define MAX_INSTS 512
#define MAX_BODIES 32
#define MAX_BODY_LEN 96

enum zir_tag {
    ZIR_INT_TYPE, /* imm = bits, imm2 = signedness; value of type `type` */
    ZIR_STR,      /* imm = string index; value of type str */
    ZIR_INT,      /* imm = literals, comptime_int */
    ZIR_PARAM,    /* imm = parameter index; lives in the declaration's param body */
    ZIR_FUNC,     /* imm = declaration index */
    ZIR_ALLOC,    /* ref = type; result is a pointer to it, a local */
    ZIR_STORE,    /* ref = pointer, ref2 = value */
    ZIR_LOAD,     /* ref = pointer */
    ZIR_ADD,
    ZIR_SUB,
    ZIR_MUL,
    ZIR_CMP_LT,
    ZIR_CMP_EQ,
    ZIR_COND_BR,       /* ref = condition, body = then, body2 = else */
    ZIR_BLOCK,         /* body; exited with break */
    ZIR_BLOCK_COMPTIME,/* body; evaluated while Sema runs, exited with break */
    ZIR_BREAK,         /* imm = target block instruction, ref = value or -1 */
    ZIR_LOOP,          /* body; repeat goes back to its start */
    ZIR_REPEAT,
    ZIR_CALL, /* ref = callee, body = argument instructions */
    ZIR_RET,  /* ref = value, or -1 for void */
};

struct zir_inst {
    enum zir_tag tag;
    int ref;
    int ref2;
    int body;
    int body2;
    int imm;
    int imm2;
};

struct zir_body {
    int len;
    int insts[MAX_BODY_LEN];
};

struct zir_param {
    const char *name;
    int ty_ref; /* type instruction, or -1 for anytype */
    int is_type;
};

struct zir_decl {
    const char *name;
    int nparams;
    struct zir_param params[MAX_PARAMS];
    int param_refs[MAX_PARAMS];
    int ret_ref; /* type instruction, -1 for void, -2 for parameter 0 */
    int param_body;
    int body;
    int builtin; /* 1 for print, which has no ZIR body */
};

static struct zir_inst zir_insts[MAX_INSTS];
static int zir_ninsts;
static struct zir_body zir_bodies[MAX_BODIES];
static int zir_nbodies;
static struct zir_decl zir_decls[MAX_DECLS];
static int zir_ndecls;
static int zir_main;
static int zir_print;

static int znew(enum zir_tag tag)
{
    int id = zir_ninsts;
    zir_ninsts++;
    memset(&zir_insts[id], 0, sizeof zir_insts[id]);
    zir_insts[id].tag = tag;
    zir_insts[id].ref = -1;
    zir_insts[id].ref2 = -1;
    zir_insts[id].body = -1;
    zir_insts[id].body2 = -1;
    zir_insts[id].imm = -1;
    zir_insts[id].imm2 = -1;
    return id;
}

static int zbody_new(void)
{
    int id = zir_nbodies;
    zir_nbodies++;
    zir_bodies[id].len = 0;
    return id;
}

static void zbody_push(int body, int inst)
{
    struct zir_body *b = &zir_bodies[body];
    b->insts[b->len] = inst;
    b->len++;
}

static int zdecl_new(const char *name)
{
    int id = zir_ndecls;
    zir_ndecls++;
    memset(&zir_decls[id], 0, sizeof zir_decls[id]);
    zir_decls[id].name = name;
    zir_decls[id].ret_ref = -1;
    zir_decls[id].param_body = zbody_new();
    zir_decls[id].body = zbody_new();
    for (int i = 0; i < MAX_PARAMS; i++) {
        zir_decls[id].param_refs[i] = -1;
        zir_decls[id].params[i].ty_ref = -1;
    }
    return id;
}

static void zdecl_param(int decl, int idx, const char *name, int ty_ref, int is_type)
{
    struct zir_decl *d = &zir_decls[decl];
    d->nparams = idx + 1;
    d->params[idx].name = name;
    d->params[idx].ty_ref = ty_ref;
    d->params[idx].is_type = is_type;
    int p = znew(ZIR_PARAM);
    zir_insts[p].imm = idx;
    d->param_refs[idx] = p;
    zbody_push(d->param_body, p);
}

static const char *decl_name(int decl)
{
    return zir_decls[decl].name;
}

static int zstr(const char *s)
{
    return intern_str(s);
}

/* A literal in a body, so that every example reads the same way. */
static int zint(int body, uint64_t v)
{
    int id = znew(ZIR_INT);
    zir_insts[id].imm = (int)v;
    zbody_push(body, id);
    return id;
}

static int zbin(int body, enum zir_tag tag, int lhs, int rhs)
{
    int id = znew(tag);
    zir_insts[id].ref = lhs;
    zir_insts[id].ref2 = rhs;
    zbody_push(body, id);
    return id;
}

static int zcall(int body, int callee, int args_body)
{
    int id = znew(ZIR_CALL);
    zir_insts[id].ref = callee;
    zir_insts[id].body = args_body;
    zbody_push(body, id);
    return id;
}

static int zret(int body, int value)
{
    int id = znew(ZIR_RET);
    zir_insts[id].ref = value;
    zbody_push(body, id);
    return id;
}

/* ------------------------------------------------------------------------------------------
 * Stage 1: the ZIR for each example, built by hand.
 * ---------------------------------------------------------------------------------------- */

/* An integer type instruction, living in the body that names it, as AstGen puts a type
 * instruction in the scope that uses it. Sema interns the repeats to one type. */
static int ztype(int body, int bits, int is_signed)
{
    int id = znew(ZIR_INT_TYPE);
    zir_insts[id].imm = bits;
    zir_insts[id].imm2 = is_signed;
    zbody_push(body, id);
    return id;
}

static void build_print_decl(void)
{
    zir_print = zdecl_new("print");
    zdecl_param(zir_print, 0, "value", -1, 0);
    zir_decls[zir_print].builtin = 1;
}

static void build_main_decl(void)
{
    zir_main = zdecl_new("main");
}

static int zfunc(int body, int decl)
{
    int id = znew(ZIR_FUNC);
    zir_insts[id].imm = decl;
    zbody_push(body, id);
    return id;
}

/* print("Hello, world!") */
static void build_hello(void)
{
    int b = zir_decls[zir_main].body;
    int s = znew(ZIR_STR);
    zir_insts[s].imm = zstr("Hello, world!");
    zbody_push(b, s);
    int args = zbody_new();
    zbody_push(args, s);
    int p = zfunc(b, zir_print);
    zcall(b, p, args);
}

/* print((2 + 3) * 4 - 6) */
static void build_arithmetic(void)
{
    int b = zir_decls[zir_main].body;
    int two = zint(b, 2);
    int three = zint(b, 3);
    int add = zbin(b, ZIR_ADD, two, three);
    int four = zint(b, 4);
    int mul = zbin(b, ZIR_MUL, add, four);
    int six = zint(b, 6);
    int sub = zbin(b, ZIR_SUB, mul, six);
    int p = zfunc(b, zir_print);
    int args = zbody_new();
    zbody_push(args, sub);
    zcall(b, p, args);
}

/* local a = 3; local b = 5; if a < b then print(b) else print(a) end */
static void build_branch(void)
{
    int b = zir_decls[zir_main].body;
    int ti64 = ztype(b, 64, 1);
    int a_ptr = znew(ZIR_ALLOC);
    zir_insts[a_ptr].ref = ti64;
    zbody_push(b, a_ptr);
    int a_three = zint(b, 3);
    int a_store = znew(ZIR_STORE);
    zir_insts[a_store].ref = a_ptr;
    zir_insts[a_store].ref2 = a_three;
    zbody_push(b, a_store);
    int b_ptr = znew(ZIR_ALLOC);
    zir_insts[b_ptr].ref = ti64;
    zbody_push(b, b_ptr);
    int b_five = zint(b, 5);
    int b_store = znew(ZIR_STORE);
    zir_insts[b_store].ref = b_ptr;
    zir_insts[b_store].ref2 = b_five;
    zbody_push(b, b_store);
    int a_load = znew(ZIR_LOAD);
    zir_insts[a_load].ref = a_ptr;
    zbody_push(b, a_load);
    int b_load = znew(ZIR_LOAD);
    zir_insts[b_load].ref = b_ptr;
    zbody_push(b, b_load);
    int cond = zbin(b, ZIR_CMP_LT, a_load, b_load);
    int then_body = zbody_new();
    int b_load2 = znew(ZIR_LOAD);
    zir_insts[b_load2].ref = b_ptr;
    zbody_push(then_body, b_load2);
    int p = zfunc(then_body, zir_print);
    int args = zbody_new();
    zbody_push(args, b_load2);
    zcall(then_body, p, args);
    zret(then_body, -1);
    int else_body = zbody_new();
    int a_load2 = znew(ZIR_LOAD);
    zir_insts[a_load2].ref = a_ptr;
    zbody_push(else_body, a_load2);
    int p2 = zfunc(else_body, zir_print);
    int args2 = zbody_new();
    zbody_push(args2, a_load2);
    zcall(else_body, p2, args2);
    zret(else_body, -1);
    int br = znew(ZIR_COND_BR);
    zir_insts[br].ref = cond;
    zir_insts[br].body = then_body;
    zir_insts[br].body2 = else_body;
    zbody_push(b, br);
}

/* fn fact(n: i64) i64: if n < 2 then return 1 else return n * fact(n - 1) */
static void build_call(void)
{
    int fact = zdecl_new("fact");
    int ti64 = ztype(zir_decls[fact].param_body, 64, 1);
    zdecl_param(fact, 0, "n", ti64, 0);
    zir_decls[fact].ret_ref = ti64;
    int fb = zir_decls[fact].body;
    int n = zir_decls[fact].param_refs[0];
    int two = zint(fb, 2);
    int cond = zbin(fb, ZIR_CMP_LT, n, two);
    int then_body = zbody_new();
    int one = zint(then_body, 1);
    zret(then_body, one);
    int else_body = zbody_new();
    int one2 = zint(else_body, 1);
    int nm1 = zbin(else_body, ZIR_SUB, n, one2);
    int f = zfunc(else_body, fact);
    int fargs = zbody_new();
    zbody_push(fargs, nm1);
    int rec = zcall(else_body, f, fargs);
    int prod = zbin(else_body, ZIR_MUL, n, rec);
    zret(else_body, prod);
    int br = znew(ZIR_COND_BR);
    zir_insts[br].ref = cond;
    zir_insts[br].body = then_body;
    zir_insts[br].body2 = else_body;
    zbody_push(fb, br);

    int b = zir_decls[zir_main].body;
    int five = zint(b, 5);
    int f2 = zfunc(b, fact);
    int args = zbody_new();
    zbody_push(args, five);
    int r = zcall(b, f2, args);
    int p = zfunc(b, zir_print);
    int pargs = zbody_new();
    zbody_push(pargs, r);
    zcall(b, p, pargs);
    zret(b, -1);
}

/* local sum = 0; local i = 1; while i < 11 do sum = sum + i; i = i + 1 end; print(sum) */
static void build_loop(void)
{
    int b = zir_decls[zir_main].body;
    int ti64 = ztype(b, 64, 1);
    int sum_ptr = znew(ZIR_ALLOC);
    zir_insts[sum_ptr].ref = ti64;
    zbody_push(b, sum_ptr);
    int zero = zint(b, 0);
    int sum_init = znew(ZIR_STORE);
    zir_insts[sum_init].ref = sum_ptr;
    zir_insts[sum_init].ref2 = zero;
    zbody_push(b, sum_init);
    int i_ptr = znew(ZIR_ALLOC);
    zir_insts[i_ptr].ref = ti64;
    zbody_push(b, i_ptr);
    int one = zint(b, 1);
    int i_init = znew(ZIR_STORE);
    zir_insts[i_init].ref = i_ptr;
    zir_insts[i_init].ref2 = one;
    zbody_push(b, i_init);

    int blk = znew(ZIR_BLOCK);
    int bb = zbody_new();
    zir_insts[blk].body = bb;
    zbody_push(b, blk);
    int loop = znew(ZIR_LOOP);
    int lb = zbody_new();
    zir_insts[loop].body = lb;
    zbody_push(bb, loop);

    int i_load = znew(ZIR_LOAD);
    zir_insts[i_load].ref = i_ptr;
    zbody_push(lb, i_load);
    int eleven = zint(lb, 11);
    int cond = zbin(lb, ZIR_CMP_LT, i_load, eleven);
    int then_body = zbody_new();
    int sum_load = znew(ZIR_LOAD);
    zir_insts[sum_load].ref = sum_ptr;
    zbody_push(then_body, sum_load);
    int i_load2 = znew(ZIR_LOAD);
    zir_insts[i_load2].ref = i_ptr;
    zbody_push(then_body, i_load2);
    int sum = zbin(then_body, ZIR_ADD, sum_load, i_load2);
    int sum_store = znew(ZIR_STORE);
    zir_insts[sum_store].ref = sum_ptr;
    zir_insts[sum_store].ref2 = sum;
    zbody_push(then_body, sum_store);
    int one2 = zint(then_body, 1);
    int i_load3 = znew(ZIR_LOAD);
    zir_insts[i_load3].ref = i_ptr;
    zbody_push(then_body, i_load3);
    int i_next = zbin(then_body, ZIR_ADD, i_load3, one2);
    int i_store = znew(ZIR_STORE);
    zir_insts[i_store].ref = i_ptr;
    zir_insts[i_store].ref2 = i_next;
    zbody_push(then_body, i_store);
    int rep = znew(ZIR_REPEAT);
    zbody_push(then_body, rep);
    int else_body = zbody_new();
    int brk = znew(ZIR_BREAK);
    zir_insts[brk].imm = loop;
    zbody_push(else_body, brk);
    int cbr = znew(ZIR_COND_BR);
    zir_insts[cbr].ref = cond;
    zir_insts[cbr].body = then_body;
    zir_insts[cbr].body2 = else_body;
    zbody_push(lb, cbr);
    int sum_load2 = znew(ZIR_LOAD);
    zir_insts[sum_load2].ref = sum_ptr;
    zbody_push(b, sum_load2);
    int p = zfunc(b, zir_print);
    int pargs = zbody_new();
    zbody_push(pargs, sum_load2);
    zcall(b, p, pargs);
    zret(b, -1);
}

/* fn sumTo(n: i64) i64: a comptime loop with a comptime var and a backward branch. */
static void build_sum_to(void)
{
    int sum_to = zdecl_new("sumTo");
    int ti64 = ztype(zir_decls[sum_to].param_body, 64, 1);
    zdecl_param(sum_to, 0, "n", ti64, 0);
    zir_decls[sum_to].ret_ref = ti64;
    int fb = zir_decls[sum_to].body;
    int n = zir_decls[sum_to].param_refs[0];
    int acc_ptr = znew(ZIR_ALLOC);
    zir_insts[acc_ptr].ref = ti64;
    zbody_push(fb, acc_ptr);
    int zero = zint(fb, 0);
    int acc_init = znew(ZIR_STORE);
    zir_insts[acc_init].ref = acc_ptr;
    zir_insts[acc_init].ref2 = zero;
    zbody_push(fb, acc_init);
    int i_ptr = znew(ZIR_ALLOC);
    zir_insts[i_ptr].ref = ti64;
    zbody_push(fb, i_ptr);
    int one = zint(fb, 1);
    int i_init = znew(ZIR_STORE);
    zir_insts[i_init].ref = i_ptr;
    zir_insts[i_init].ref2 = one;
    zbody_push(fb, i_init);

    int loop = znew(ZIR_LOOP);
    int lb = zbody_new();
    zir_insts[loop].body = lb;
    zbody_push(fb, loop);
    int i_load = znew(ZIR_LOAD);
    zir_insts[i_load].ref = i_ptr;
    zbody_push(lb, i_load);
    int cond = zbin(lb, ZIR_CMP_LT, i_load, n);
    int then_body = zbody_new();
    int acc_load = znew(ZIR_LOAD);
    zir_insts[acc_load].ref = acc_ptr;
    zbody_push(then_body, acc_load);
    int i_load2 = znew(ZIR_LOAD);
    zir_insts[i_load2].ref = i_ptr;
    zbody_push(then_body, i_load2);
    int acc = zbin(then_body, ZIR_ADD, acc_load, i_load2);
    int acc_store = znew(ZIR_STORE);
    zir_insts[acc_store].ref = acc_ptr;
    zir_insts[acc_store].ref2 = acc;
    zbody_push(then_body, acc_store);
    int one2 = zint(then_body, 1);
    int i_load3 = znew(ZIR_LOAD);
    zir_insts[i_load3].ref = i_ptr;
    zbody_push(then_body, i_load3);
    int i_next = zbin(then_body, ZIR_ADD, i_load3, one2);
    int i_store = znew(ZIR_STORE);
    zir_insts[i_store].ref = i_ptr;
    zir_insts[i_store].ref2 = i_next;
    zbody_push(then_body, i_store);
    int rep = znew(ZIR_REPEAT);
    zbody_push(then_body, rep);
    int else_body = zbody_new();
    int brk = znew(ZIR_BREAK);
    zir_insts[brk].imm = loop;
    zbody_push(else_body, brk);
    int cbr = znew(ZIR_COND_BR);
    zir_insts[cbr].ref = cond;
    zir_insts[cbr].body = then_body;
    zir_insts[cbr].body2 = else_body;
    zbody_push(lb, cbr);
    int acc_done = znew(ZIR_LOAD);
    zir_insts[acc_done].ref = acc_ptr;
    zbody_push(fb, acc_done);
    zret(fb, acc_done);
}

/* A comptime block whose body calls a function and breaks with the result, which is the
 * shape AstGen gives `comptime f(x)`. */
static int zcomptime_call(int body, int decl, int arg)
{
    int blk = znew(ZIR_BLOCK_COMPTIME);
    int bb = zbody_new();
    zir_insts[blk].body = bb;
    zbody_push(body, blk);
    int f = zfunc(bb, decl);
    int args = zbody_new();
    zbody_push(args, arg);
    int call = zcall(bb, f, args);
    int brk = znew(ZIR_BREAK);
    zir_insts[brk].imm = blk;
    zir_insts[brk].ref = call;
    zbody_push(bb, brk);
    return blk;
}

/* comptime sums 1..10 and 1..4, memoizes the repeated call, branches on the result (the
 * dead side would not type check), then runs a runtime loop whose bound is the constant
 * that Sema computed. */
static void build_comptime(void)
{
    build_sum_to();
    int sum_to_decl = zir_ndecls - 1;
    int b = zir_decls[zir_main].body;
    int ti64 = ztype(b, 64, 1);

    int eleven_in = zint(b, 11);
    int total = zcomptime_call(b, sum_to_decl, eleven_in);

    /* The same comptime call again: the cache answers instead of running the body. */
    int eleven2 = zint(b, 11);
    int again = zcomptime_call(b, sum_to_decl, eleven2);

    int five_in = zint(b, 5);
    int five_sum = zcomptime_call(b, sum_to_decl, five_in);

    int same = zbin(b, ZIR_CMP_EQ, total, again);
    int p_eq = zfunc(b, zir_print);
    int p_eq_args = zbody_new();
    zbody_push(p_eq_args, same);
    zcall(b, p_eq, p_eq_args);

    /* if total == 5 * 11 then print(total + 45) else <never analyzed> end */
    int five = zint(b, 5);
    int eleven = zint(b, 11);
    int fifty_five = zbin(b, ZIR_MUL, five, eleven);
    int eq = zbin(b, ZIR_CMP_EQ, total, fifty_five);
    int if_blk = znew(ZIR_BLOCK);
    int ifb = zbody_new();
    zir_insts[if_blk].body = ifb;
    zbody_push(b, if_blk);
    int then_body = zbody_new();
    int forty_five = zint(then_body, 45);
    int hundred = zbin(then_body, ZIR_ADD, total, forty_five);
    int p = zfunc(then_body, zir_print);
    int pargs = zbody_new();
    zbody_push(pargs, hundred);
    zcall(then_body, p, pargs);
    int then_brk = znew(ZIR_BREAK);
    zir_insts[then_brk].imm = if_blk;
    zir_insts[then_brk].ref = hundred;
    zbody_push(then_body, then_brk);
    int else_body = zbody_new();
    int dead_str = znew(ZIR_STR);
    zir_insts[dead_str].imm = zstr("this side would not type check");
    zbody_push(else_body, dead_str);
    int dead_one = zint(else_body, 1);
    zbin(else_body, ZIR_ADD, dead_str, dead_one);
    zret(else_body, -1);
    int cbr = znew(ZIR_COND_BR);
    zir_insts[cbr].ref = eq;
    zir_insts[cbr].body = then_body;
    zir_insts[cbr].body2 = else_body;
    zbody_push(ifb, cbr);

    /* local step = total - 45; while i < step do sum = sum + i; i = i + 1 end */
    int forty_five2 = zint(b, 45);
    int step = zbin(b, ZIR_SUB, total, forty_five2);
    int sum_ptr = znew(ZIR_ALLOC);
    zir_insts[sum_ptr].ref = ti64;
    zbody_push(b, sum_ptr);
    int zero = zint(b, 0);
    int sum_init = znew(ZIR_STORE);
    zir_insts[sum_init].ref = sum_ptr;
    zir_insts[sum_init].ref2 = zero;
    zbody_push(b, sum_init);
    int i_ptr = znew(ZIR_ALLOC);
    zir_insts[i_ptr].ref = ti64;
    zbody_push(b, i_ptr);
    int i_init = znew(ZIR_STORE);
    zir_insts[i_init].ref = i_ptr;
    zir_insts[i_init].ref2 = step;
    zbody_push(b, i_init);

    int blk = znew(ZIR_BLOCK);
    int bb = zbody_new();
    zir_insts[blk].body = bb;
    zbody_push(b, blk);
    int loop = znew(ZIR_LOOP);
    int lb = zbody_new();
    zir_insts[loop].body = lb;
    zbody_push(bb, loop);
    int i_load = znew(ZIR_LOAD);
    zir_insts[i_load].ref = i_ptr;
    zbody_push(lb, i_load);
    int zero2 = zint(lb, 0);
    int cond = zbin(lb, ZIR_CMP_LT, zero2, i_load);
    int then_body2 = zbody_new();
    int sum_load = znew(ZIR_LOAD);
    zir_insts[sum_load].ref = sum_ptr;
    zbody_push(then_body2, sum_load);
    int i_load2 = znew(ZIR_LOAD);
    zir_insts[i_load2].ref = i_ptr;
    zbody_push(then_body2, i_load2);
    int one = zint(then_body2, 1);
    int minus_one = zbin(then_body2, ZIR_SUB, i_load2, one);
    int sum = zbin(then_body2, ZIR_ADD, sum_load, minus_one);
    int sum_store = znew(ZIR_STORE);
    zir_insts[sum_store].ref = sum_ptr;
    zir_insts[sum_store].ref2 = sum;
    zbody_push(then_body2, sum_store);
    int one2 = zint(then_body2, 1);
    int i_load3 = znew(ZIR_LOAD);
    zir_insts[i_load3].ref = i_ptr;
    zbody_push(then_body2, i_load3);
    int i_next = zbin(then_body2, ZIR_SUB, i_load3, one2);
    int i_store = znew(ZIR_STORE);
    zir_insts[i_store].ref = i_ptr;
    zir_insts[i_store].ref2 = i_next;
    zbody_push(then_body2, i_store);
    int rep = znew(ZIR_REPEAT);
    zbody_push(then_body2, rep);
    int else_body2 = zbody_new();
    int loop_brk = znew(ZIR_BREAK);
    zir_insts[loop_brk].imm = blk;
    zbody_push(else_body2, loop_brk);
    int cbr2 = znew(ZIR_COND_BR);
    zir_insts[cbr2].ref = cond;
    zir_insts[cbr2].body = then_body2;
    zir_insts[cbr2].body2 = else_body2;
    zbody_push(lb, cbr2);

    /* print(total - 100) folds to i64(-45), so the dump shows a negative constant. */
    int hundred_neg = zint(b, 100);
    int negative = zbin(b, ZIR_SUB, total, hundred_neg);
    int p3 = zfunc(b, zir_print);
    int pargs3 = zbody_new();
    zbody_push(pargs3, negative);
    zcall(b, p3, pargs3);

    int sum_load2 = znew(ZIR_LOAD);
    zir_insts[sum_load2].ref = sum_ptr;
    zbody_push(b, sum_load2);
    int p2 = zfunc(b, zir_print);
    int pargs2 = zbody_new();
    zbody_push(pargs2, sum_load2);
    zcall(b, p2, pargs2);

    int p4 = zfunc(b, zir_print);
    int pargs4 = zbody_new();
    zbody_push(pargs4, five_sum);
    zcall(b, p4, pargs4);
}

/* fn scale(comptime T: type, x: T, k: T) T, called at i64 twice and at u8 once. */
static void build_generic(void)
{
    int scale = zdecl_new("scale");
    zdecl_param(scale, 0, "T", -1, 1);
    int t_param = zir_decls[scale].param_refs[0];
    zdecl_param(scale, 1, "x", t_param, 0);
    zdecl_param(scale, 2, "k", t_param, 0);
    zir_decls[scale].ret_ref = -2;
    int fb = zir_decls[scale].body;
    int x = zir_decls[scale].param_refs[1];
    int k = zir_decls[scale].param_refs[2];
    int prod = zbin(fb, ZIR_MUL, x, k);
    zret(fb, prod);

    int b = zir_decls[zir_main].body;
    int ti64 = ztype(b, 64, 1);
    int tu8 = ztype(b, 8, 0);
    int a_ptr = znew(ZIR_ALLOC);
    zir_insts[a_ptr].ref = ti64;
    zbody_push(b, a_ptr);
    int three = zint(b, 3);
    int a_store = znew(ZIR_STORE);
    zir_insts[a_store].ref = a_ptr;
    zir_insts[a_store].ref2 = three;
    zbody_push(b, a_store);
    int b_ptr = znew(ZIR_ALLOC);
    zir_insts[b_ptr].ref = tu8;
    zbody_push(b, b_ptr);
    int twenty = zint(b, 20);
    int b_store = znew(ZIR_STORE);
    zir_insts[b_store].ref = b_ptr;
    zir_insts[b_store].ref2 = twenty;
    zbody_push(b, b_store);

    int a_load = znew(ZIR_LOAD);
    zir_insts[a_load].ref = a_ptr;
    zbody_push(b, a_load);
    int four = zint(b, 4);
    int s = zfunc(b, scale);
    int args = zbody_new();
    zbody_push(args, ti64);
    zbody_push(args, a_load);
    zbody_push(args, four);
    int r = zcall(b, s, args);
    int p = zfunc(b, zir_print);
    int pargs = zbody_new();
    zbody_push(pargs, r);
    zcall(b, p, pargs);

    int a_load2 = znew(ZIR_LOAD);
    zir_insts[a_load2].ref = a_ptr;
    zbody_push(b, a_load2);
    int four2 = zint(b, 4);
    int s2 = zfunc(b, scale);
    int args2 = zbody_new();
    zbody_push(args2, ti64);
    zbody_push(args2, a_load2);
    zbody_push(args2, four2);
    int r2 = zcall(b, s2, args2);
    int p2 = zfunc(b, zir_print);
    int pargs2 = zbody_new();
    zbody_push(pargs2, r2);
    zcall(b, p2, pargs2);

    int b_load = znew(ZIR_LOAD);
    zir_insts[b_load].ref = b_ptr;
    zbody_push(b, b_load);
    int twenty2 = zint(b, 20);
    int cond = zbin(b, ZIR_CMP_EQ, b_load, twenty2);
    int then_body = zbody_new();
    int b_load2 = znew(ZIR_LOAD);
    zir_insts[b_load2].ref = b_ptr;
    zbody_push(then_body, b_load2);
    int two = zint(then_body, 2);
    int s3 = zfunc(then_body, scale);
    int args3 = zbody_new();
    zbody_push(args3, tu8);
    zbody_push(args3, b_load2);
    zbody_push(args3, two);
    int r3 = zcall(then_body, s3, args3);
    int p3 = zfunc(then_body, zir_print);
    int pargs3 = zbody_new();
    zbody_push(pargs3, r3);
    zcall(then_body, p3, pargs3);
    zret(then_body, -1);
    int else_body = zbody_new();
    int zero = zint(else_body, 0);
    int p4 = zfunc(else_body, zir_print);
    int pargs4 = zbody_new();
    zbody_push(pargs4, zero);
    zcall(else_body, p4, pargs4);
    zret(else_body, -1);
    int cbr = znew(ZIR_COND_BR);
    zir_insts[cbr].ref = cond;
    zir_insts[cbr].body = then_body;
    zir_insts[cbr].body2 = else_body;
    zbody_push(b, cbr);
}

/* ------------------------------------------------------------------------------------------
 * Stage 1 output: the untyped ZIR.
 * ---------------------------------------------------------------------------------------- */

static void zir_print_body(int body, int depth);

static void indent(int depth)
{
    for (int i = 0; i < depth; i++)
        fprintf(stderr, "  ");
}

static void zir_print_inst(int inst, int depth)
{
    const struct zir_inst *z = &zir_insts[inst];
    indent(depth);
    switch (z->tag) { // GCOVR_EXCL_BR_LINE: every ZIR tag has a case
    case ZIR_INT_TYPE:
        fprintf(stderr, "%%%d = int_type %s %d\n", inst, z->imm2 ? "signed" : "unsigned", z->imm);
        break;
    case ZIR_STR:
        fprintf(stderr, "%%%d = str \"%s\"\n", inst, ip_strings[z->imm]);
        break;
    case ZIR_INT:
        fprintf(stderr, "%%%d = int %d\n", inst, z->imm);
        break;
    case ZIR_PARAM:
        fprintf(stderr, "%%%d = param %s\n", inst, zir_decls[z->imm].params[0].name);
        break;
    case ZIR_FUNC:
        fprintf(stderr, "%%%d = func @%s\n", inst, zir_decls[z->imm].name);
        break;
    case ZIR_ALLOC:
        fprintf(stderr, "%%%d = alloc %%%d\n", inst, z->ref);
        break;
    case ZIR_STORE:
        fprintf(stderr, "%%%d = store %%%d, %%%d\n", inst, z->ref, z->ref2);
        break;
    case ZIR_LOAD:
        fprintf(stderr, "%%%d = load %%%d\n", inst, z->ref);
        break;
    case ZIR_ADD:
        fprintf(stderr, "%%%d = add %%%d, %%%d\n", inst, z->ref, z->ref2);
        break;
    case ZIR_SUB:
        fprintf(stderr, "%%%d = sub %%%d, %%%d\n", inst, z->ref, z->ref2);
        break;
    case ZIR_MUL:
        fprintf(stderr, "%%%d = mul %%%d, %%%d\n", inst, z->ref, z->ref2);
        break;
    case ZIR_CMP_LT:
        fprintf(stderr, "%%%d = cmp_lt %%%d, %%%d\n", inst, z->ref, z->ref2);
        break;
    case ZIR_CMP_EQ:
        fprintf(stderr, "%%%d = cmp_eq %%%d, %%%d\n", inst, z->ref, z->ref2);
        break;
    case ZIR_COND_BR:
        fprintf(stderr, "%%%d = condbr %%%d\n", inst, z->ref);
        indent(depth + 1);
        fprintf(stderr, "then:\n");
        zir_print_body(z->body, depth + 2);
        indent(depth + 1);
        fprintf(stderr, "else:\n");
        zir_print_body(z->body2, depth + 2);
        break;
    case ZIR_BLOCK:
    case ZIR_BLOCK_COMPTIME:
        fprintf(stderr, "%%%d = %s\n", inst, z->tag == ZIR_BLOCK ? "block" : "block_comptime");
        zir_print_body(z->body, depth + 1);
        break;
    case ZIR_BREAK:
        if (z->ref < 0)
            fprintf(stderr, "%%%d = break %%%d\n", inst, z->imm);
        else
            fprintf(stderr, "%%%d = break %%%d, %%%d\n", inst, z->imm, z->ref);
        break;
    case ZIR_LOOP:
        fprintf(stderr, "%%%d = loop\n", inst);
        zir_print_body(z->body, depth + 1);
        break;
    case ZIR_REPEAT:
        fprintf(stderr, "%%%d = repeat\n", inst);
        break;
    case ZIR_CALL:
        fprintf(stderr, "%%%d = call %%%d", inst, z->ref);
        fprintf(stderr, " [");
        for (int i = 0; i < zir_bodies[z->body].len; i++) {
            if (i != 0)
                fprintf(stderr, ", ");
            fprintf(stderr, "%%%d", zir_bodies[z->body].insts[i]);
        }
        fprintf(stderr, "]\n");
        break;
    case ZIR_RET:
        if (z->ref < 0)
            fprintf(stderr, "%%%d = ret\n", inst);
        else
            fprintf(stderr, "%%%d = ret %%%d\n", inst, z->ref);
        break;
    }
}

static void zir_print_body(int body, int depth)
{
    for (int i = 0; i < zir_bodies[body].len; i++)
        zir_print_inst(zir_bodies[body].insts[i], depth);
}

static void zir_print_decl(int decl)
{
    const struct zir_decl *d = &zir_decls[decl];
    char ret[80];
    ret[0] = '\0';
    if (d->ret_ref == -2)
        buf_add(ret, sizeof ret, "T");
    else if (d->ret_ref < 0)
        buf_add(ret, sizeof ret, "void");
    else {
        buf_add(ret, sizeof ret, "type instruction #");
        buf_add_uint(ret, sizeof ret, (uint64_t)d->ret_ref);
    }
    fprintf(stderr, "\nfn %s(", d->name);
    for (int i = 0; i < d->nparams; i++) {
        if (i != 0)
            fprintf(stderr, ", ");
        if (d->params[i].is_type)
            fprintf(stderr, "comptime ");
        fprintf(stderr, "%s: ", d->params[i].name);
        if (d->params[i].ty_ref < 0)
            fprintf(stderr, "anytype");
        else
            fprintf(stderr, "type #%d", d->params[i].ty_ref);
    }
    if (d->builtin)
        fprintf(stderr, ") %s  (builtin, no body)\n", ret);
    else
        fprintf(stderr, ") %s\n", ret);
    if (d->builtin)
        return;
    indent(1);
    fprintf(stderr, "params:\n");
    zir_print_body(d->param_body, 2);
    indent(1);
    fprintf(stderr, "body:\n");
    zir_print_body(d->body, 2);
}

static void stage_zir(void)
{
    fprintf(stderr, "== stage_zir: untyped ZIR, values carry no type ====\n");
    for (int i = 0; i < zir_ndecls; i++) {
        if (i != zir_main)
            zir_print_decl(i);
    }
    zir_print_decl(zir_main);
}

/* ------------------------------------------------------------------------------------------
 * AIR: the typed, lowered IR. Every instruction has a type from the InternPool, and its
 * operands are either other AIR instructions or interned constants, as Air.Inst.Ref is.
 * ---------------------------------------------------------------------------------------- */

#define MAX_AIR_INSTS 1024
#define MAX_AIR_FNS 16
#define MAX_AIR_ALLOCS 16

enum air_tag {
    AIR_ARG,
    AIR_ALLOC,
    AIR_STORE,
    AIR_LOAD,
    AIR_ADD,
    AIR_SUB,
    AIR_MUL,
    AIR_CMP_LT,
    AIR_CMP_EQ,
    AIR_BLOCK,
    AIR_LOOP,
    AIR_REPEAT,
    AIR_BR,
    AIR_COND_BR,
    AIR_CALL,
    AIR_RET,
};

struct ref {
    int is_val; /* 1: interned value, 0: AIR instruction */
    int idx;
};

struct air_inst {
    enum air_tag tag;
    int type;
    int imm;   /* ARG: parameter index; ALLOC: frame slot; BR: target block;
                  CALL: declaration; BLOCK: value type, or -1 */
    int imm2;  /* ALLOC: element type; CALL: function instance, or -1 */
    int body;  /* BLOCK/LOOP: body; COND_BR: then body; CALL: argument list */
    int body2; /* COND_BR: else body */
    struct ref a;
    struct ref b;
    struct ref args[8];
    int nargs;
};

struct air_body {
    int len;
    int insts[64];
};

struct air_fn {
    int decl;
    int fn_inst;
    int ret;
    int nparams;
    int param_types[MAX_PARAMS];
    int body;
    int nallocs;
    int allocs[MAX_AIR_ALLOCS]; /* AIR_ALLOC instruction ids, in frame order */
};

static struct air_inst air_insts[MAX_AIR_INSTS];
static int air_ninsts;
static struct air_body air_bodies[MAX_BODIES * 2];
static int air_nbodies;
static struct air_fn air_fns[MAX_AIR_FNS];
static int air_nfns;

static int air_body_new(void)
{
    int id = air_nbodies;
    air_nbodies++;
    air_bodies[id].len = 0;
    return id;
}

static int air_emit(int body, enum air_tag tag, int type)
{
    int id = air_ninsts;
    air_ninsts++;
    memset(&air_insts[id], 0, sizeof air_insts[id]);
    air_insts[id].tag = tag;
    air_insts[id].type = type;
    air_insts[id].imm = -1;
    air_insts[id].imm2 = -1;
    air_insts[id].body = -1;
    air_insts[id].body2 = -1;
    air_insts[id].a.is_val = 0;
    air_insts[id].a.idx = -1;
    air_insts[id].b.is_val = 0;
    air_insts[id].b.idx = -1;
    air_bodies[body].insts[air_bodies[body].len] = id;
    air_bodies[body].len++;
    return id;
}

static struct ref val_ref(int val)
{
    struct ref r;
    r.is_val = 1;
    r.idx = val;
    return r;
}

static struct ref inst_ref(int inst)
{
    struct ref r;
    r.is_val = 0;
    r.idx = inst;
    return r;
}

static int ref_type(struct ref r)
{
    if (r.is_val)
        return ip_vals[r.idx].ty;
    return air_insts[r.idx].type;
}

/* ------------------------------------------------------------------------------------------
 * Stage 2: Sema. Walks the ZIR, checks types, evaluates whatever is comptime-known, and
 * emits typed AIR. A runtime condbr becomes one AIR cond_br with two bodies; a condbr on a
 * comptime-known condition analyzes only the taken body, so the other one is never looked
 * at. A comptime call runs the callee's body now and is replaced by its value.
 * ---------------------------------------------------------------------------------------- */

#define MAX_SEMA_DEPTH 8
#define MAX_MEMO 16

enum flow { FLOW_NORMAL, FLOW_RET, FLOW_BREAK, FLOW_REPEAT, FLOW_NORETURN };

struct sema_result {
    enum flow flow;
    struct ref value;
    int target; /* the ZIR block or loop a break targets */
};

static struct ref sema_refs[MAX_INSTS];
static int sema_block_target[MAX_INSTS]; /* ZIR block or loop -> AIR block */
static int sema_block_value[MAX_INSTS];  /* ZIR block -> type of its break value, or -1 */
static int sema_alloc_type[MAX_INSTS];   /* ZIR alloc -> type of the pointed-to value */
static int sema_slot[MAX_INSTS];         /* comptime alloc -> interned value in its slot */
static int sema_cur_fn;                  /* air_fns index being analyzed, or -1 */
static int sema_cur_decl;                /* zir_decls index being analyzed */
static int sema_argno;                   /* runtime parameter counter */
static int sema_loop_stack[MAX_SEMA_DEPTH];
static int sema_loop_top;

struct memo_entry {
    int decl;
    int nargs;
    int args[MAX_PARAMS];
    int result;
};

static struct memo_entry sema_memo[MAX_MEMO];
static int sema_memo_len;

static struct sema_result sema_body(int zir_body, int dst, int comptime, int cur_fn);

static void sema_bind(int zir_inst, struct ref r)
{
    sema_refs[zir_inst] = r;
}

static struct ref sema_resolve(int zir_inst)
{
    /* Every ZIR instruction is bound before the body lists a use of it. */
    return sema_refs[zir_inst];
}

static int sema_generic_count(int decl)
{
    int n = 0;
    for (int i = 0; i < zir_decls[decl].nparams; i++)
        if (zir_decls[decl].params[i].is_type)
            n++;
    return n;
}

/* The type named by a ZIR type instruction. Inside a generic instantiation a parameter can
 * name a previous parameter that holds a type, which is how `x: T` gets its type. */
static int sema_type_ref(int type_ref, int fr)
{
    const struct zir_inst *z = &zir_insts[type_ref];
    if (z->tag == ZIR_INT_TYPE) {
        struct ip_type t;
        memset(&t, 0, sizeof t);
        t.kind = TY_INT;
        t.bits = z->imm;
        t.is_signed = z->imm2;
        return ip_intern_type(&t);
    }
    return ip_vals[fn_insts[fr].args[z->imm]].type_id;
}

static int sema_param_type(int decl, int fr, int param_index)
{
    /* Only runtime parameters reach this; a `comptime T: type` is bound, not lowered, and
     * every runtime parameter of the examples names a type. */
    return sema_type_ref(zir_decls[decl].params[param_index].ty_ref, fr);
}

static int sema_ret_type(int decl, int fr)
{
    if (zir_decls[decl].ret_ref == -2)
        return ip_vals[fn_insts[fr].args[0]].type_id;
    if (zir_decls[decl].ret_ref < 0)
        return ip_type_void;
    return sema_type_ref(zir_decls[decl].ret_ref, fr);
}

static void print_instance(int inst, int decl, const char *verb)
{
    const struct fn_inst *fi = &fn_insts[inst];
    char buf[200];
    char v[80];
    buf[0] = '\0';
    buf_add(buf, sizeof buf, "sema: ");
    buf_add(buf, sizeof buf, verb);
    buf_add(buf, sizeof buf, " @");
    buf_add(buf, sizeof buf, zir_decls[decl].name);
    for (int i = 0; i < fi->nargs; i++) {
        buf_add(buf, sizeof buf, " [");
        val_str(fi->args[i], v, sizeof v);
        buf_add(buf, sizeof buf, v);
        buf_add(buf, sizeof buf, "]");
    }
    buf_add(buf, sizeof buf, " -> fn instance #");
    buf_add_uint(buf, sizeof buf, (uint64_t)(inst + 1));
    fprintf(stderr, "%s\n", buf);
}

/* Intern one function instance, keyed by the declaration and its comptime arguments.
 * Asking twice for the same key returns the same instance, as InternPool.getFuncInstance
 * does, so the body is analyzed once. */
static int sema_instantiate(int decl, int nargs, const struct ref *args, int print_reuse)
{
    int keys[MAX_PARAMS];
    for (int i = 0; i < nargs; i++)
        keys[i] = args[i].idx;
    for (int i = 0; i < ip_nfn_insts; i++) {
        int same = fn_insts[i].decl == decl;
        same = same & (fn_insts[i].nargs == nargs);
        for (int j = 0; j < nargs; j++)
            same = same & (fn_insts[i].args[j] == keys[j]);
        if (same) {
            if (print_reuse)
                print_instance(i, decl, "reuse");
            return i;
        }
    }
    int id = ip_nfn_insts;
    ip_nfn_insts++;
    memset(&fn_insts[id], 0, sizeof fn_insts[id]);
    fn_insts[id].decl = decl;
    fn_insts[id].nargs = nargs;
    for (int i = 0; i < nargs; i++)
        fn_insts[id].args[i] = keys[i];
    fn_insts[id].air_fn = -1;
    fn_insts[id].sig = ip_type_fn;
    fn_insts[id].ret = ip_type_void;
    fn_insts[id].value = -1;
    print_instance(id, decl, "instantiate");
    return id;
}

/* Analyze one function instance into AIR, once. A recursive call finds air_fn set before
 * the body is walked, so it only emits a call. */
static void sema_analyze_fn(int fr)
{
    int decl = fn_insts[fr].decl;
    int ret = sema_ret_type(decl, fr);
    int idx = air_nfns;
    air_nfns++;
    struct air_fn *fn = &air_fns[idx];
    fn->decl = decl;
    fn->fn_inst = fr;
    fn->ret = ret;
    fn->nparams = 0;
    fn->nallocs = 0;
    fn_insts[fr].air_fn = idx;
    fn_insts[fr].ret = ret;
    for (int i = 0; i < zir_decls[decl].nparams; i++)
        if (!zir_decls[decl].params[i].is_type)
            fn->nparams++;
    fn->body = air_body_new();
    fprintf(stderr, "sema: analyze @%s into AIR, %d parameters, returns ", zir_decls[decl].name,
            fn->nparams);
    char rt[80];
    type_str(ret, rt, sizeof rt);
    fprintf(stderr, "%s\n", rt);
    int argno = 0;
    for (int i = 0; i < zir_decls[decl].nparams; i++) {
        if (zir_decls[decl].params[i].is_type)
            continue;
        fn->param_types[argno] = sema_param_type(decl, fr, i);
        argno++;
    }
    int saved_fn = sema_cur_fn;
    int saved_decl = sema_cur_decl;
    sema_cur_fn = idx;
    sema_cur_decl = decl;
    sema_argno = 0;
    /* The param body binds each parameter, exactly as Zig analyzes it before the body. */
    sema_body(zir_decls[decl].param_body, fn->body, 0, idx);
    struct sema_result r = sema_body(zir_decls[decl].body, fn->body, 0, idx);
    if (r.flow == FLOW_NORMAL) {
        /* A body that reaches its end returns void, so the AIR needs no ret. */
        fprintf(stderr, "sema: @%s falls off its end, returning void\n", zir_decls[decl].name);
    }
    sema_cur_fn = saved_fn;
    sema_cur_decl = saved_decl;
}

/* An implicit coercion: only a comptime-known value may become a typed one. */
static struct ref coerce(struct ref from, int to_ty)
{
    int from_ty = ref_type(from);
    if (from_ty == to_ty)
        return from;
    // GCOVR_EXCL_START
    /* Zig rejects any other implicit conversion, so no example reaches this. */
    if (!from.is_val || ip_types[from_ty].kind != TY_COMPTIME_INT ||
        ip_types[to_ty].kind != TY_INT) {
        fprintf(stderr, "error: no implicit conversion from %d to %d\n", from_ty, to_ty);
        exit(1);
    }
    // GCOVR_EXCL_STOP
    struct ip_val v = ip_vals[from.idx];
    v.ty = to_ty;
    char a[80];
    char b[80];
    type_str(from_ty, a, sizeof a);
    type_str(to_ty, b, sizeof b);
    fprintf(stderr, "check: comptime %s coerces to %s\n", a, b);
    return val_ref(ip_intern_val(&v));
}

static const char *const zir_op_names[] = {
    [ZIR_ADD] = "+",
    [ZIR_SUB] = "-",
    [ZIR_MUL] = "*",
    [ZIR_CMP_LT] = "<",
    [ZIR_CMP_EQ] = "==",
};

static uint64_t fold_int(enum zir_tag tag, uint64_t lhs, uint64_t rhs, int *is_bool)
{
    *is_bool = tag == ZIR_CMP_LT || tag == ZIR_CMP_EQ;
    if (tag == ZIR_ADD)
        return lhs + rhs;
    if (tag == ZIR_SUB)
        return lhs - rhs;
    if (tag == ZIR_MUL)
        return lhs * rhs;
    if (tag == ZIR_CMP_LT)
        return lhs < rhs;
    return lhs == rhs;
}

/* Type-check one binary ZIR instruction. If both operands are comptime-known, the result
 * is folded here, which is how a comptime loop runs without producing any AIR. */
static struct ref sema_binary(int inst, int dst)
{
    const struct zir_inst *z = &zir_insts[inst];
    struct ref lhs = sema_resolve(z->ref);
    struct ref rhs = sema_resolve(z->ref2);
    int ty = ref_type(lhs);
    if (ip_types[ty].kind == TY_COMPTIME_INT)
        ty = ref_type(rhs);
    char a[80];
    char b[80];
    type_str(ref_type(lhs), a, sizeof a);
    type_str(ref_type(rhs), b, sizeof b);
    fprintf(stderr, "check: %s %s %s\n", a, zir_op_names[z->tag], b);
    lhs = coerce(lhs, ty);
    rhs = coerce(rhs, ty);
    if ((lhs.is_val & rhs.is_val) != 0) {
        int is_bool = 0;
        uint64_t payload = fold_int(z->tag, ip_vals[lhs.idx].bits, ip_vals[rhs.idx].bits, &is_bool);
        struct ref r;
        if (is_bool)
            r = val_ref(ip_bool_val((int)payload));
        else
            r = val_ref(ip_int_val(ty, payload));
        char v[80];
        val_str(r.idx, v, sizeof v);
        fprintf(stderr, "comptime: folded %%%d to %s\n", inst, v);
        return r;
    }
    int cmp = z->tag == ZIR_CMP_LT || z->tag == ZIR_CMP_EQ;
    enum air_tag atag = AIR_ADD;
    if (z->tag == ZIR_SUB)
        atag = AIR_SUB;
    if (z->tag == ZIR_MUL)
        atag = AIR_MUL;
    if (z->tag == ZIR_CMP_LT)
        atag = AIR_CMP_LT;
    if (z->tag == ZIR_CMP_EQ)
        atag = AIR_CMP_EQ;
    int air = air_emit(dst, atag, ip_type_void);
    if (cmp)
        air_insts[air].type = ip_type_bool;
    else
        air_insts[air].type = ty;
    air_insts[air].a = lhs;
    air_insts[air].b = rhs;
    return inst_ref(air);
}

/* A comptime call runs the callee's body now and is replaced by its value. The result is
 * memoized by declaration and argument values, like InternPool's Key.memoized_call. */
static struct ref sema_comptime_call(int decl, const struct ref *args, int nargs)
{
    int keys[MAX_PARAMS];
    for (int i = 0; i < nargs; i++)
        keys[i] = args[i].idx;
    for (int i = 0; i < sema_memo_len; i++) {
        int same = sema_memo[i].decl == decl;
        same = same & (sema_memo[i].nargs == nargs);
        for (int j = 0; j < nargs; j++)
            same = same & (sema_memo[i].args[j] == keys[j]);
        if (same) {
            char v[80];
            val_str(sema_memo[i].result, v, sizeof v);
            fprintf(stderr, "comptime: cache hit @%s = %s, body not run\n", zir_decls[decl].name, v);
            return val_ref(sema_memo[i].result);
        }
    }
    fprintf(stderr, "comptime: @%s is not cached, run its body now\n", zir_decls[decl].name);
    int fr = sema_instantiate(decl, sema_generic_count(decl), args, 0);
    for (int i = 0; i < zir_decls[decl].nparams; i++)
        sema_bind(zir_decls[decl].param_refs[i], args[i]);
    int discarded = air_body_new();
    struct sema_result r = sema_body(zir_decls[decl].body, discarded, 1, -1);
    sema_memo[sema_memo_len].decl = decl;
    sema_memo[sema_memo_len].nargs = nargs;
    for (int i = 0; i < nargs; i++)
        sema_memo[sema_memo_len].args[i] = keys[i];
    sema_memo[sema_memo_len].result = r.value.idx;
    sema_memo_len++;
    char v[80];
    val_str(r.value.idx, v, sizeof v);
    fprintf(stderr, "comptime: @%s returned %s\n", zir_decls[decl].name, v);
    (void)fr;
    return val_ref(r.value.idx);
}

static struct ref sema_call(int inst, int dst, int comptime)
{
    const struct zir_inst *z = &zir_insts[inst];
    struct ref callee = sema_resolve(z->ref);
    int decl = ip_vals[callee.idx].decl;
    int nargs = zir_bodies[z->body].len;
    struct ref args[8];
    char v[80];
    val_str(callee.idx, v, sizeof v);
    fprintf(stderr, "check: call %s with %d argument(s)\n", v, nargs);
    for (int i = 0; i < nargs; i++)
        args[i] = sema_resolve(zir_bodies[z->body].insts[i]);
    if (zir_decls[decl].builtin) {
        struct ref arg = args[0];
        if (ip_types[ref_type(arg)].kind == TY_COMPTIME_INT)
            arg = coerce(arg, ip_type_i64);
        char t[80];
        type_str(ref_type(arg), t, sizeof t);
        fprintf(stderr, "check: @%s takes any printable value, here %s\n", zir_decls[decl].name, t);
        int call = air_emit(dst, AIR_CALL, ip_type_void);
        air_insts[call].imm = decl;
        air_insts[call].args[0] = arg;
        air_insts[call].nargs = 1;
        return inst_ref(call);
    }
    if (comptime)
        return sema_comptime_call(decl, args, nargs);
    int g = sema_generic_count(decl);
    int fr = sema_instantiate(decl, g, args, g > 0);
    struct ref runtime_args[8];
    int nr = 0;
    for (int i = g; i < nargs; i++) {
        int pty = sema_param_type(decl, fr, i);
        char a[80];
        char b[80];
        type_str(ref_type(args[i]), a, sizeof a);
        type_str(pty, b, sizeof b);
        fprintf(stderr, "check: argument %d of @%s is %s, parameter %d is %s\n", i,
                zir_decls[decl].name, a, i - g, b);
        runtime_args[nr] = coerce(args[i], pty);
        nr++;
    }
    if (fn_insts[fr].air_fn < 0)
        sema_analyze_fn(fr);
    int call = air_emit(dst, AIR_CALL, fn_insts[fr].ret);
    air_insts[call].imm = decl;
    air_insts[call].imm2 = fr;
    for (int i = 0; i < nr; i++)
        air_insts[call].args[i] = runtime_args[i];
    air_insts[call].nargs = nr;
    return inst_ref(call);
}

static struct sema_result sema_result_make(enum flow flow, struct ref value, int target)
{
    struct sema_result r;
    r.flow = flow;
    r.value = value;
    r.target = target;
    return r;
}

/* A block is exited with break. In a comptime block the body runs now; at runtime the
 * break becomes a br that carries the value out of an AIR block. */
static struct sema_result sema_block(int inst, int dst, int comptime, int cur_fn)
{
    const struct zir_inst *z = &zir_insts[inst];
    if (comptime) {
        struct sema_result r = sema_body(z->body, dst, 1, cur_fn);
        char v[80];
        val_str(r.value.idx, v, sizeof v);
        fprintf(stderr, "sema: comptime block %%%d is %s\n", inst, v);
        sema_bind(inst, r.value);
        return sema_result_make(FLOW_NORMAL, r.value, -1);
    }
    int block = air_emit(dst, AIR_BLOCK, ip_type_void);
    int body = air_body_new();
    air_insts[block].body = body;
    sema_block_target[inst] = block;
    sema_body(z->body, body, 0, cur_fn);
    if (sema_block_value[inst] >= 0)
        air_insts[block].type = sema_block_value[inst];
    fprintf(stderr, "sema: block %%%d lowered to AIR block %%a%d\n", inst, block);
    sema_bind(inst, inst_ref(block));
    return sema_result_make(FLOW_NORMAL, inst_ref(block), -1);
}

/* A loop repeats until a break leaves it. At comptime Sema runs the iterations itself;
 * at runtime it emits an AIR block around an AIR loop, and the body's tail repeats. */
static struct sema_result sema_loop(int inst, int dst, int comptime, int cur_fn)
{
    const struct zir_inst *z = &zir_insts[inst];
    if (comptime) {
        int iterations = 0;
        for (;;) {
            struct sema_result r = sema_body(z->body, dst, 1, cur_fn);
            iterations++;
            if (r.flow != FLOW_REPEAT) {
                char v[80];
                val_str(r.value.idx, v, sizeof v);
                fprintf(stderr, "comptime: loop %%%d ran %d iterations and left %s\n", inst,
                        iterations, v);
                sema_bind(inst, r.value);
                return sema_result_make(FLOW_NORMAL, r.value, -1);
            }
        }
    }
    int block = air_emit(dst, AIR_BLOCK, ip_type_void);
    int outer = air_body_new();
    air_insts[block].body = outer;
    int loop = air_emit(outer, AIR_LOOP, ip_type_void);
    int body = air_body_new();
    air_insts[loop].body = body;
    sema_block_target[inst] = block;
    sema_loop_stack[sema_loop_top] = loop;
    sema_loop_top++;
    sema_body(z->body, body, 0, cur_fn);
    sema_loop_top--;
    fprintf(stderr, "sema: loop %%%d lowered to AIR loop %%a%d in block %%a%d\n", inst, loop, block);
    sema_bind(inst, inst_ref(block));
    return sema_result_make(FLOW_NORMAL, inst_ref(block), -1);
}

static struct sema_result sema_body(int zir_body, int dst, int comptime, int cur_fn)
{
    struct ref void_ref = val_ref(ip_void_val(ip_type_void));
    for (int i = 0; i < zir_bodies[zir_body].len; i++) {
        int inst = zir_bodies[zir_body].insts[i];
        const struct zir_inst *z = &zir_insts[inst];
        switch (z->tag) { // GCOVR_EXCL_BR_LINE: every ZIR tag has a case
        case ZIR_INT_TYPE:
            sema_bind(inst, val_ref(ip_type_val(sema_type_ref(inst, -1))));
            break;
        case ZIR_STR:
            sema_bind(inst, val_ref(ip_str_val(z->imm)));
            break;
        case ZIR_INT:
            sema_bind(inst, val_ref(ip_int_val(ip_type_comptime_int, (uint64_t)z->imm)));
            break;
        case ZIR_PARAM: {
            const struct zir_param *p = &zir_decls[sema_cur_decl].params[z->imm];
            int fr = air_fns[cur_fn].fn_inst;
            if (p->is_type) {
                sema_bind(inst, val_ref(fn_insts[fr].args[z->imm]));
                break;
            }
            int pty = sema_param_type(sema_cur_decl, fr, z->imm);
            int arg = air_emit(dst, AIR_ARG, pty);
            air_insts[arg].imm = sema_argno;
            sema_argno++;
            sema_bind(inst, inst_ref(arg));
            break;
        }
        case ZIR_FUNC:
            sema_bind(inst, val_ref(ip_func_val(z->imm, -1, ip_type_fn)));
            break;
        case ZIR_ALLOC: {
            int fr = cur_fn >= 0 ? air_fns[cur_fn].fn_inst : -1;
            int value_ty = sema_type_ref(z->ref, fr);
            if (comptime) {
                sema_alloc_type[inst] = value_ty;
                sema_slot[inst] = ip_void_val(ip_type_void);
                sema_bind(inst, void_ref);
                break;
            }
            int slot = air_fns[cur_fn].nallocs;
            air_fns[cur_fn].nallocs++;
            int alloc = air_emit(dst, AIR_ALLOC, ip_ptr_type(value_ty));
            air_insts[alloc].imm = slot;
            air_insts[alloc].imm2 = value_ty;
            sema_bind(inst, inst_ref(alloc));
            break;
        }
        case ZIR_STORE: {
            struct ref value = sema_resolve(z->ref2);
            if (comptime) {
                value = coerce(value, sema_alloc_type[z->ref]);
                sema_slot[z->ref] = value.idx;
                sema_bind(inst, void_ref);
                break;
            }
            struct ref ptr = sema_resolve(z->ref);
            value = coerce(value, ip_types[ref_type(ptr)].child);
            int store = air_emit(dst, AIR_STORE, ip_type_void);
            air_insts[store].a = ptr;
            air_insts[store].b = value;
            sema_bind(inst, inst_ref(store));
            break;
        }
        case ZIR_LOAD: {
            if (comptime) {
                sema_bind(inst, val_ref(sema_slot[z->ref]));
                break;
            }
            struct ref ptr = sema_resolve(z->ref);
            int load = air_emit(dst, AIR_LOAD, ip_types[ref_type(ptr)].child);
            air_insts[load].a = ptr;
            sema_bind(inst, inst_ref(load));
            break;
        }
        case ZIR_ADD:
        case ZIR_SUB:
        case ZIR_MUL:
        case ZIR_CMP_LT:
        case ZIR_CMP_EQ:
            sema_bind(inst, sema_binary(inst, dst));
            break;
        case ZIR_COND_BR: {
            struct ref cond = sema_resolve(z->ref);
            if (cond.is_val) {
                static const char *const sides[2] = {"else", "then"};
                int taken[2];
                taken[0] = z->body2;
                taken[1] = z->body;
                int which = ip_vals[cond.idx].bits != 0;
                char v[80];
                val_str(cond.idx, v, sizeof v);
                fprintf(stderr, "sema: condbr on comptime %s, analyze only the %s body\n", v,
                        sides[which]);
                return sema_body(taken[which], dst, comptime, cur_fn);
            }
            int then_body = air_body_new();
            int else_body = air_body_new();
            sema_body(z->body, then_body, 0, cur_fn);
            sema_body(z->body2, else_body, 0, cur_fn);
            int br = air_emit(dst, AIR_COND_BR, ip_type_void);
            air_insts[br].a = cond;
            air_insts[br].body = then_body;
            air_insts[br].body2 = else_body;
            fprintf(stderr, "sema: runtime condbr lowered to AIR cond_br %%a%d\n", br);
            return sema_result_make(FLOW_NORETURN, void_ref, -1);
        }
        case ZIR_BLOCK:
        case ZIR_BLOCK_COMPTIME: {
            int comptime_block = comptime;
            if (z->tag == ZIR_BLOCK_COMPTIME)
                comptime_block = 1;
            sema_block(inst, dst, comptime_block, cur_fn);
            break;
        }
        case ZIR_LOOP:
            sema_loop(inst, dst, comptime, cur_fn);
            break;
        case ZIR_BREAK: {
            struct ref value = void_ref;
            if (z->ref >= 0)
                value = sema_resolve(z->ref);
            if (comptime)
                return sema_result_make(FLOW_BREAK, value, z->imm);
            int br = air_emit(dst, AIR_BR, ip_type_void);
            air_insts[br].imm = sema_block_target[z->imm];
            air_insts[br].a = value;
            if (z->ref >= 0)
                sema_block_value[z->imm] = ref_type(value);
            fprintf(stderr, "sema: break %%%d lowered to br %%a%d\n", inst, br);
            return sema_result_make(FLOW_NORETURN, void_ref, -1);
        }
        case ZIR_REPEAT:
            if (comptime)
                return sema_result_make(FLOW_REPEAT, void_ref, -1);
            fprintf(stderr, "sema: repeat lowered to AIR repeat in loop %%a%d\n",
                    sema_loop_stack[sema_loop_top - 1]);
            air_emit(dst, AIR_REPEAT, ip_type_void);
            return sema_result_make(FLOW_NORETURN, void_ref, -1);
        case ZIR_CALL:
            sema_bind(inst, sema_call(inst, dst, comptime));
            break;
        case ZIR_RET: {
            struct ref value = void_ref;
            if (z->ref >= 0)
                value = sema_resolve(z->ref);
            if (comptime)
                return sema_result_make(FLOW_RET, value, -1);
            if (z->ref >= 0)
                value = coerce(value, air_fns[cur_fn].ret);
            int ret = air_emit(dst, AIR_RET, ip_type_void);
            air_insts[ret].a = value;
            return sema_result_make(FLOW_NORETURN, void_ref, -1);
        }
        }
    }
    return sema_result_make(FLOW_NORMAL, void_ref, -1);
}

/* ------------------------------------------------------------------------------------------
 * Stage 3: print the typed AIR. Every instruction that produces a value shows its type, and
 * blocks, loops, cond_br and calls nest the bodies they own, as Air.Inst does.
 * ---------------------------------------------------------------------------------------- */

static const char *const air_op_names[] = {
    [AIR_ADD] = "add",
    [AIR_SUB] = "sub",
    [AIR_MUL] = "mul",
    [AIR_CMP_LT] = "cmp_lt",
    [AIR_CMP_EQ] = "cmp_eq",
};

static void air_print_ref(struct ref r)
{
    if (r.is_val) {
        char v[80];
        val_str(r.idx, v, sizeof v);
        fprintf(stderr, "%s", v);
    } else {
        fprintf(stderr, "%%a%d", r.idx);
    }
}

static void air_print_body(int body, int depth);

static void air_print_inst(int inst, int depth)
{
    const struct air_inst *in = &air_insts[inst];
    char t[80];
    indent(depth);
    type_str(in->type, t, sizeof t);
    if (in->tag == AIR_ARG)
        fprintf(stderr, "%%a%d = arg %d : %s\n", inst, in->imm, t);
    if (in->tag == AIR_ALLOC) {
        char e[80];
        type_str(in->imm2, e, sizeof e);
        fprintf(stderr, "%%a%d = alloc %s, slot %d : %s\n", inst, e, in->imm, t);
    }
    if (in->tag == AIR_STORE || in->tag == AIR_LOAD) {
        if (in->tag == AIR_STORE)
            fprintf(stderr, "%%a%d = store ", inst);
        else
            fprintf(stderr, "%%a%d = load ", inst);
        air_print_ref(in->a);
        if (in->tag == AIR_STORE) {
            fprintf(stderr, ", ");
            air_print_ref(in->b);
        }
        if (in->tag == AIR_LOAD)
            fprintf(stderr, " : %s\n", t);
        else
            fprintf(stderr, "\n");
    }
    if (in->tag == AIR_ADD || in->tag == AIR_SUB || in->tag == AIR_MUL || in->tag == AIR_CMP_LT ||
        in->tag == AIR_CMP_EQ) {
        fprintf(stderr, "%%a%d = %s ", inst, air_op_names[in->tag]);
        air_print_ref(in->a);
        fprintf(stderr, ", ");
        air_print_ref(in->b);
        fprintf(stderr, " : %s\n", t);
    }
    if (in->tag == AIR_BLOCK || in->tag == AIR_LOOP) {
        if (in->tag == AIR_BLOCK)
            fprintf(stderr, "%%a%d = block : %s {\n", inst, t);
        else
            fprintf(stderr, "%%a%d = loop {\n", inst);
        air_print_body(in->body, depth + 1);
        indent(depth);
        fprintf(stderr, "}\n");
    }
    if (in->tag == AIR_REPEAT)
        fprintf(stderr, "%%a%d = repeat\n", inst);
    if (in->tag == AIR_BR) {
        fprintf(stderr, "%%a%d = br %%a%d, ", inst, in->imm);
        air_print_ref(in->a);
        fprintf(stderr, "\n");
    }
    if (in->tag == AIR_COND_BR) {
        fprintf(stderr, "%%a%d = cond_br ", inst);
        air_print_ref(in->a);
        fprintf(stderr, "\n");
        indent(depth + 1);
        fprintf(stderr, "then {\n");
        air_print_body(in->body, depth + 2);
        indent(depth + 1);
        fprintf(stderr, "} else {\n");
        air_print_body(in->body2, depth + 2);
        indent(depth + 1);
        fprintf(stderr, "}\n");
    }
    if (in->tag == AIR_CALL) {
        fprintf(stderr, "%%a%d = call @%s(", inst, decl_name(in->imm));
        for (int i = 0; i < in->nargs; i++) {
            if (i != 0)
                fprintf(stderr, ", ");
            air_print_ref(in->args[i]);
        }
        fprintf(stderr, ") : %s\n", t);
    }
    if (in->tag == AIR_RET) {
        fprintf(stderr, "%%a%d = ret ", inst);
        air_print_ref(in->a);
        fprintf(stderr, "\n");
    }
}

static void air_print_body(int body, int depth)
{
    for (int i = 0; i < air_bodies[body].len; i++)
        air_print_inst(air_bodies[body].insts[i], depth);
}

static void stage_air(void)
{
    fprintf(stderr, "\n== stage_air: typed AIR, every value carries an InternPool type ====\n");
    for (int i = 0; i < air_nfns; i++) {
        const struct air_fn *fn = &air_fns[i];
        char r[80];
        type_str(fn->ret, r, sizeof r);
        fprintf(stderr, "\nfn @%s#%d(", decl_name(fn->decl), fn->fn_inst + 1);
        for (int j = 0; j < fn->nparams; j++) {
            char p[80];
            if (j != 0)
                fprintf(stderr, ", ");
            type_str(fn->param_types[j], p, sizeof p);
            fprintf(stderr, "%s", p);
        }
        fprintf(stderr, ") -> %s\n", r);
        air_print_body(fn->body, 1);
    }
}

/* ------------------------------------------------------------------------------------------
 * Stage 4: run the AIR. A body returns an action: it either returns, branches to a block,
 * repeats a loop, or reaches its end. Values are interned, so a slot holds a value index.
 * ---------------------------------------------------------------------------------------- */

enum act_kind { ACT_NORMAL, ACT_RET, ACT_BR, ACT_REPEAT };

struct action {
    enum act_kind kind;
    int target;
    int value;
};

struct frame {
    int vals[MAX_AIR_INSTS];
    int slots[MAX_AIR_ALLOCS];
};

static struct action act_make(enum act_kind kind, int target, int value)
{
    struct action a;
    a.kind = kind;
    a.target = target;
    a.value = value;
    return a;
}

static int eval_ref(const struct frame *f, struct ref r)
{
    if (r.is_val)
        return r.idx;
    return f->vals[r.idx];
}

static const char *const truth_strings[] = {"false", "true"};

static void print_runtime_value(int val)
{
    const struct ip_val *v = &ip_vals[val];
    if (v->kind == V_INT) {
        if (ip_types[v->ty].is_signed)
            printf("%lld\n", (long long)(int64_t)v->bits);
        else
            printf("%llu\n", (unsigned long long)v->bits);
        return;
    }
    if (v->kind == V_BOOL) {
        printf("%s\n", truth_strings[v->bits != 0]);
        return;
    }
    printf("%s\n", ip_strings[v->str]);
}

static int run_call(int fr, const int *args, int nargs);

static struct action run_body(int body, struct frame *f, const int *args)
{
    for (int i = 0; i < air_bodies[body].len; i++) {
        int inst = air_bodies[body].insts[i];
        const struct air_inst *in = &air_insts[inst];
        if (in->tag == AIR_ARG) {
            f->vals[inst] = args[in->imm];
            continue;
        }
        if (in->tag == AIR_ALLOC) {
            f->slots[in->imm] = ip_void_val(ip_type_void);
            continue;
        }
        if (in->tag == AIR_STORE) {
            f->slots[air_insts[in->a.idx].imm] = eval_ref(f, in->b);
            continue;
        }
        if (in->tag == AIR_LOAD) {
            f->vals[inst] = f->slots[air_insts[in->a.idx].imm];
            continue;
        }
        if (in->tag == AIR_ADD || in->tag == AIR_SUB || in->tag == AIR_MUL) {
            uint64_t a = ip_vals[eval_ref(f, in->a)].bits;
            uint64_t b = ip_vals[eval_ref(f, in->b)].bits;
            uint64_t r = a + b;
            if (in->tag == AIR_SUB)
                r = a - b;
            if (in->tag == AIR_MUL)
                r = a * b;
            f->vals[inst] = ip_int_val(in->type, r);
            continue;
        }
        if (in->tag == AIR_CMP_LT || in->tag == AIR_CMP_EQ) {
            uint64_t a = ip_vals[eval_ref(f, in->a)].bits;
            uint64_t b = ip_vals[eval_ref(f, in->b)].bits;
            int r = a < b;
            if (in->tag == AIR_CMP_EQ)
                r = a == b;
            f->vals[inst] = ip_bool_val(r);
            continue;
        }
        if (in->tag == AIR_BLOCK) {
            struct action a = run_body(in->body, f, args);
            int caught = a.kind == ACT_BR && a.target == inst;
            if (caught) {
                f->vals[inst] = a.value;
                continue;
            }
            if (a.kind == ACT_NORMAL)
                continue;
            return a;
        }
        if (in->tag == AIR_LOOP) {
            for (;;) {
                struct action a = run_body(in->body, f, args);
                if (a.kind != ACT_REPEAT)
                    return a;
            }
        }
        if (in->tag == AIR_REPEAT)
            return act_make(ACT_REPEAT, -1, ip_void_val(ip_type_void));
        if (in->tag == AIR_BR)
            return act_make(ACT_BR, in->imm, eval_ref(f, in->a));
        if (in->tag == AIR_COND_BR) {
            int cond = ip_vals[eval_ref(f, in->a)].bits != 0;
            return run_body(cond != 0 ? in->body : in->body2, f, args);
        }
        if (in->tag == AIR_CALL) {
            if (in->imm2 < 0) {
                print_runtime_value(eval_ref(f, in->args[0]));
                continue;
            }
            int argv[8];
            for (int j = 0; j < in->nargs; j++)
                argv[j] = eval_ref(f, in->args[j]);
            f->vals[inst] = run_call(in->imm2, argv, in->nargs);
            continue;
        }
        if (in->tag == AIR_RET) // GCOVR_EXCL_BR_LINE: every other AIR tag returned above
            return act_make(ACT_RET, -1, eval_ref(f, in->a));
    }
    return act_make(ACT_NORMAL, -1, ip_void_val(ip_type_void));
}

static int run_call(int fr, const int *args, int nargs)
{
    (void)nargs;
    struct air_fn *fn = &air_fns[fn_insts[fr].air_fn];
    struct frame f;
    struct action a = run_body(fn->body, &f, args);
    if (a.kind == ACT_RET)
        return a.value;
    return ip_void_val(ip_type_void);
}

/* ------------------------------------------------------------------------------------------
 * Driver.
 * ---------------------------------------------------------------------------------------- */

static int sema_main_fr;

static void ip_init(void)
{
    struct ip_type t;
    memset(&t, 0, sizeof t);
    t.kind = TY_VOID;
    ip_type_void = ip_intern_type(&t);
    memset(&t, 0, sizeof t);
    t.kind = TY_BOOL;
    ip_type_bool = ip_intern_type(&t);
    memset(&t, 0, sizeof t);
    t.kind = TY_COMPTIME_INT;
    ip_type_comptime_int = ip_intern_type(&t);
    memset(&t, 0, sizeof t);
    t.kind = TY_INT;
    t.bits = 64;
    t.is_signed = 1;
    ip_type_i64 = ip_intern_type(&t);
    memset(&t, 0, sizeof t);
    t.kind = TY_STR;
    ip_type_str = ip_intern_type(&t);
    memset(&t, 0, sizeof t);
    t.kind = TY_TYPE;
    ip_type_type = ip_intern_type(&t);
    memset(&t, 0, sizeof t);
    t.kind = TY_FN;
    ip_type_fn = ip_intern_type(&t);
}

static void stage_sema(void)
{
    fprintf(stderr, "\n== stage_sema: type-check the ZIR, evaluate comptime, lower to AIR ====\n");
    for (int i = 0; i < MAX_INSTS; i++) {
        sema_block_target[i] = -1;
        sema_block_value[i] = -1;
        sema_cur_decl = 0;
        sema_loop_stack[0] = -1;
    }
    ip_init();
    sema_main_fr = sema_instantiate(zir_main, 0, NULL, 0);
    sema_analyze_fn(sema_main_fr);
    fprintf(stderr, "sema: %d function instance(s), %d AIR function(s), %d AIR instruction(s)\n",
            ip_nfn_insts, air_nfns, air_ninsts);
}

static void stage_run(void)
{
    fprintf(stderr, "\n== stage_run: interpret the AIR ====\n");
    int result = run_call(sema_main_fr, NULL, 0);
    char v[80];
    val_str(result, v, sizeof v);
    fprintf(stderr, "run: @main returned %s\n", v);
}

static void build_print_decl(void);
static void build_main_decl(void);
static void build_hello(void);
static void build_arithmetic(void);
static void build_branch(void);
static void build_call(void);
static void build_loop(void);
static void build_comptime(void);
static void build_generic(void);

int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*build)(void);
    } examples[] = {
        {"arithmetic", build_arithmetic},
        {"branch", build_branch},
        {"call", build_call},
        {"comptime", build_comptime},
        {"generic", build_generic},
        {"hello", build_hello},
        {"loop", build_loop},
    };
    if (argc < 2) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }
    int n = (int)(sizeof examples / sizeof examples[0]);
    int found = 0;
    for (int i = 0; i < n; i++) {
        if (strcmp(argv[1], examples[i].name) == 0) {
            found = 1;
            build_print_decl();
            build_main_decl();
            examples[i].build();
        }
    }
    if (!found) {
        fprintf(stderr, "unknown example: %s\n", argv[1]);
        return 2;
    }
    /* The second argument is the code.bin path; this entry generates no machine code. */
    stage_zir();
    stage_sema();
    stage_air();
    stage_run();
    return 0;
}
