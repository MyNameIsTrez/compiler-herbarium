/*
 * cpython-jit: a cut-down copy of CPython's tier-two JIT.
 *
 * The tier-one interpreter counts how often a code location is reached. Once it is hot, the
 * tracer runs the bytecode again and writes down, as a straight line of uops, what this one path
 * did: every load, store and call, a _SET_IP and a _CHECK_VALIDITY around each bytecode, a guard
 * wherever the interpreter made a choice, and an exit back to the bytecode for the path it did
 * not take. The trace then goes through an abstract interpreter: every stack slot and local holds
 * a symbol from a monotone lattice, uops narrow those symbols, and a guard whose fact is already
 * known is rewritten to a _NOP. A second pass rewrites the trace onto a small cached stack,
 * inserting spills and reloads where the depth a uop wants differs from the depth it has. The
 * result is run by a uop interpreter, which leaves for the bytecode interpreter when a guard
 * fails or the trace ends.
 *
 * Usage: ./a.out <example> [code.bin]
 *   Prints the program's output on stdout and the form after each stage on stderr. The code.bin
 *   argument is accepted and ignored: the result is uops for an interpreter, not machine code.
 *
 * Stages, in the order of the real pipeline:
 *   stage_uops      the guest bytecode and the linear uop trace the tracer records
 *   stage_facts     the forward abstract interpretation, one symbol stack per uop
 *   stage_optimize  re-emit from the facts: proved guards to _NOP, _BINARY_OP specialized
 *   stage_stack     the depth-indexed caching table, with spills and reloads
 *   stage_run       the uop interpreter, its exits to bytecode, and the counters
 */
#include <stdio.h>
#include <string.h>

#define P(...) fprintf(stderr, __VA_ARGS__)

#define MAX_CONSTS 8
#define MAX_LOCALS 8
#define MAX_BC 56
#define MAX_UOPS 80
#define MAX_STACK 16
#define MAX_CACHE 2 /* cached stack entries, _tos_cache0 and _tos_cache1 in the real JIT */

/* ------------------------------------------------------------------------------------------
 * Values. A guest value is a tagged word; only the kinds the examples need exist. A boolean is
 * the integer 0 or 1, as it is in the real interpreter's stack slots.
 * ---------------------------------------------------------------------------------------- */

enum val_kind { V_NONE, V_INT, V_FLOAT, V_STR, V_CALL };

struct value {
    enum val_kind kind;
    long i;
    double f;
    const char *s;
};

static struct value v_none(void)
{
    struct value v = {V_NONE, 0, 0.0, NULL};
    return v;
}

static struct value v_int(long i)
{
    struct value v = {V_INT, i, 0.0, NULL};
    return v;
}

static struct value v_float(double f)
{
    struct value v = {V_FLOAT, 0, f, NULL};
    return v;
}

static struct value v_str(const char *s)
{
    struct value v = {V_STR, 0, 0.0, s};
    return v;
}

static struct value v_call(const char *s)
{
    struct value v = {V_CALL, 0, 0.0, s};
    return v;
}

/* Lua prints a float that happens to be integral with a ".0", so 5.0 stays 5.0. */
static void print_value(const struct value *v)
{
    if (v->kind == V_INT) {
        printf("%ld", v->i);
    } else if (v->kind == V_FLOAT) {
        if (v->f == (double)(long)v->f) {
            printf("%.1f", v->f);
        } else {
            printf("%.14g", v->f);
        }
    } else {
        printf("%s", v->s);
    }
}

/* ------------------------------------------------------------------------------------------
 * Classes. These are the types the traces can name, with the type versions the real JIT would
 * read out of each type object.
 * ---------------------------------------------------------------------------------------- */

enum cls { C_INT, C_FLOAT, C_STR, C_FUNCTION, C_BOOL };

static const char *const cls_names[] = {"int", "float", "str", "function", "bool"};
static const int cls_versions[] = {2, 4, 6, 5, 8};

static const char *cls_name(enum cls c)
{
    return cls_names[(int)c];
}

static int cls_version(enum cls c)
{
    return cls_versions[(int)c];
}

/* The guards run on operands only an int or a float reaches. */
static int version_of_value(const struct value *v)
{
    if (v->kind == V_FLOAT) {
        return cls_version(C_FLOAT);
    }
    return cls_version(C_INT);
}

/* ------------------------------------------------------------------------------------------
 * Symbols. The lattice is short and only ever moves down: UNKNOWN, then a fact such as NULL,
 * NON_NULL, TRUTHINESS or a known class, then a type with its version, then a known constant.
 * A guard on a version the symbol already has is redundant; a guard on a different version
 * contradicts the trace, which stops there.
 * ---------------------------------------------------------------------------------------- */

enum sym_tag { S_UNKNOWN, S_NULL, S_NON_NULL, S_TRUTHINESS, S_KNOWN_CLASS, S_TYPE, S_CONST };

struct sym {
    enum sym_tag tag;
    enum cls cls;      /* the class, for S_KNOWN_CLASS, S_TYPE and S_CONST */
    int version;       /* S_TYPE */
    long value;        /* S_CONST of an int */
    double fvalue;     /* S_CONST of a float */
    const char *svalue; /* S_CONST of a str */
    int origin;        /* the uop that produced this symbol, or -1 */
};

static struct sym sym_plain(enum sym_tag tag, enum cls cls, int origin)
{
    struct sym s;
    memset(&s, 0, sizeof s);
    s.tag = tag;
    s.cls = cls;
    s.origin = origin;
    return s;
}

static struct sym sym_unknown(void)
{
    return sym_plain(S_UNKNOWN, C_INT, -1);
}

static struct sym sym_null(int origin)
{
    return sym_plain(S_NULL, C_INT, origin);
}

static struct sym sym_non_null(int origin)
{
    return sym_plain(S_NON_NULL, C_INT, origin);
}

static struct sym sym_class(enum cls cls, int origin)
{
    return sym_plain(S_KNOWN_CLASS, cls, origin);
}

static struct sym sym_type(enum cls cls)
{
    struct sym s = sym_plain(S_TYPE, cls, -1);
    s.version = cls_version(cls);
    return s;
}

/* The tracer records the truthy arm, so a _TO_BOOL in a trace always learned True. */
static struct sym sym_truth(int origin)
{
    return sym_plain(S_TRUTHINESS, C_INT, origin);
}

static struct sym sym_const(const struct value *v, int origin)
{
    struct sym s;
    if (v->kind == V_INT) {
        s = sym_plain(S_CONST, C_INT, origin);
        s.value = v->i;
    } else if (v->kind == V_FLOAT) {
        s = sym_plain(S_CONST, C_FLOAT, origin);
        s.fvalue = v->f;
    } else {
        s = sym_plain(S_CONST, C_STR, origin);
        s.svalue = v->s;
    }
    return s;
}

/* Renders a symbol without pointers, so a dump is deterministic. */
static void sym_str(const struct sym *s, char *buf, size_t n)
{
    if (s->tag == S_UNKNOWN) {
        snprintf(buf, n, "UNKNOWN");
    } else if (s->tag == S_NULL) {
        snprintf(buf, n, "NULL");
    } else if (s->tag == S_NON_NULL) {
        snprintf(buf, n, "NON_NULL");
    } else if (s->tag == S_TRUTHINESS) {
        snprintf(buf, n, "TRUTHINESS true");
    } else if (s->tag == S_KNOWN_CLASS) {
        snprintf(buf, n, "KNOWN_CLASS %s", cls_name(s->cls));
    } else if (s->tag == S_TYPE) {
        snprintf(buf, n, "TYPE_VERSION %s@v%d", cls_name(s->cls), s->version);
    } else if (s->cls == C_INT) {
        snprintf(buf, n, "KNOWN_VALUE %ld", s->value);
    } else if (s->cls == C_FLOAT) {
        if (s->fvalue == (double)(long)s->fvalue) {
            snprintf(buf, n, "KNOWN_VALUE %.1f", s->fvalue);
        } else {
            snprintf(buf, n, "KNOWN_VALUE %.14g", s->fvalue);
        }
    } else {
        snprintf(buf, n, "KNOWN_VALUE \"%s\"", s->svalue);
    }
}

/* ------------------------------------------------------------------------------------------
 * Guest bytecode. The opcodes and their names are CPython-shaped, but this is not the real
 * instruction encoding: each instruction is a word in a C array. A binary op carries the
 * CPython NB_ operator it was compiled for, and a jump carries its target.
 * ---------------------------------------------------------------------------------------- */

enum bc_op {
    B_LOAD_CONST, B_LOAD_FAST, B_STORE_FAST, B_LOAD_GLOBAL, B_PUSH_NULL, B_POP_TOP, B_BINARY,
    B_COMPARE_LT, B_TO_BOOL, B_POP_JUMP_IF_FALSE, B_JUMP, B_CALL, B_RETURN
};

struct bc {
    enum bc_op op;
    int arg;
};

enum nb_op { NB_ADD, NB_MULTIPLY, NB_SUBTRACT };

static const char *nb_name(int op)
{
    if (op == NB_ADD) {
        return "NB_ADD";
    }
    if (op == NB_MULTIPLY) {
        return "NB_MULTIPLY";
    }
    return "NB_SUBTRACT";
}

/* The globals a program can load. The trace records the name the lookup found. */
enum { G_PRINT };

static const char *const global_names[] = {"print"};

static const char *global_name(int index)
{
    return global_names[index];
}

/* ------------------------------------------------------------------------------------------
 * Uops. These are the names CPython's optimizer speaks. A trace is a flat array with no control
 * flow: a guard names the bytecode to resume at, and _JUMP_TO_TOP is the only edge that stays
 * inside the trace.
 * ---------------------------------------------------------------------------------------- */

enum uop_kind {
    U_START, U_SET_IP, U_CHECK_VALIDITY, U_RECORD_TOS_TYPE, U_LOAD_CONST, U_LOAD_FAST,
    U_STORE_FAST, U_LOAD_GLOBAL, U_PUSH_NULL, U_POP_TOP, U_GUARD_TOS_INT, U_GUARD_TYPE_VERSION,
    U_GUARD_IS_FALSE_POP, U_COMPARE_OP_INT, U_TO_BOOL, U_BINARY_OP, U_BINARY_OP_ADD_INT,
    U_BINARY_OP_ADD_FLOAT, U_BINARY_OP_MULTIPLY_FLOAT, U_CALL, U_SPILL, U_RELOAD, U_EXIT_TRACE,
    U_NOP, U_JUMP_TO_TOP
};

static const char *const uop_names[] = {
    "_START_EXECUTOR", "_SET_IP", "_CHECK_VALIDITY", "_RECORD_TOS_TYPE", "_LOAD_CONST_INLINE",
    "_LOAD_FAST", "_STORE_FAST", "_LOAD_GLOBAL", "_PUSH_NULL", "_POP_TOP", "_GUARD_TOS_INT",
    "_GUARD_TYPE_VERSION", "_GUARD_IS_FALSE_POP", "_COMPARE_OP_INT", "_TO_BOOL", "_BINARY_OP",
    "_BINARY_OP_ADD_INT", "_BINARY_OP_ADD_FLOAT", "_BINARY_OP_MULTIPLY_FLOAT", "_CALL",
    "_SPILL", "_RELOAD", "_EXIT_TRACE", "_NOP", "_JUMP_TO_TOP"
};

static const char *uop_name(enum uop_kind k)
{
    return uop_names[(int)k];
}

struct uop {
    enum uop_kind kind;
    int arg;    /* bytecode offset, local slot, constant index, argument count or NB_ operator */
    int target; /* bytecode offset to resume at when this uop exits, or its depth after the op */
    long imm;   /* the constant a fold produced, when arg is -1 */
};

/* ------------------------------------------------------------------------------------------
 * A program: its constants, the locals it starts with, its bytecode, and the one trace the
 * tracer recorded for the hot path. There is no tier-one interpreter here to observe, so both
 * the bytecode and the trace are written by hand.
 * ---------------------------------------------------------------------------------------- */

struct example {
    const char *name;
    struct value consts[MAX_CONSTS];
    int nconsts;
    struct value locals[MAX_LOCALS];
    struct sym entry[MAX_LOCALS];
    int nlocals;
    struct bc bc[MAX_BC];
    int nbc;
    struct uop raw[MAX_UOPS];
    int nraw;
};

static void push_const(struct example *e, struct value v)
{
    e->consts[e->nconsts] = v;
    e->nconsts++;
}

static void push_local(struct example *e, struct value v, struct sym s)
{
    e->locals[e->nlocals] = v;
    e->entry[e->nlocals] = s;
    e->nlocals++;
}

static void push_bc(struct example *e, enum bc_op op, int arg)
{
    struct bc i;
    i.op = op;
    i.arg = arg;
    e->bc[e->nbc] = i;
    e->nbc++;
}

static void push_uop(struct example *e, enum uop_kind kind, int arg, int target)
{
    struct uop o;
    o.kind = kind;
    o.arg = arg;
    o.target = target;
    o.imm = 0;
    e->raw[e->nraw] = o;
    e->nraw++;
}

/* ------------------------------------------------------------------------------------------
 * The examples. Each builder writes one program and the trace the tracer recorded for it. The
 * traces are hand-written, so every one of them is a path that the program takes at least once.
 * ---------------------------------------------------------------------------------------- */

static void ex_hello(struct example *e)
{
    e->name = "hello";
    push_const(e, v_str("Hello, world!"));
    push_const(e, v_none());
    push_bc(e, B_PUSH_NULL, 0);
    push_bc(e, B_LOAD_GLOBAL, G_PRINT);
    push_bc(e, B_LOAD_CONST, 0);
    push_bc(e, B_CALL, 1);
    push_bc(e, B_POP_TOP, 0);
    push_bc(e, B_LOAD_CONST, 1);
    push_bc(e, B_RETURN, 0);
    push_uop(e, U_START, 0, 0);
    push_uop(e, U_SET_IP, 0, 0);
    push_uop(e, U_CHECK_VALIDITY, 0, 0);
    push_uop(e, U_PUSH_NULL, 0, 0);
    push_uop(e, U_SET_IP, 1, 0);
    push_uop(e, U_LOAD_GLOBAL, G_PRINT, 0);
    push_uop(e, U_SET_IP, 2, 0);
    push_uop(e, U_LOAD_CONST, 0, 0);
    push_uop(e, U_SET_IP, 3, 0);
    push_uop(e, U_CALL, 1, 0);
    push_uop(e, U_EXIT_TRACE, 0, 4);
}

static void ex_arithmetic(struct example *e)
{
    e->name = "arithmetic";
    push_const(e, v_int(2));
    push_const(e, v_int(3));
    push_const(e, v_int(4));
    push_const(e, v_int(6));
    push_const(e, v_none());
    push_bc(e, B_PUSH_NULL, 0);
    push_bc(e, B_LOAD_GLOBAL, G_PRINT);
    push_bc(e, B_LOAD_CONST, 0);
    push_bc(e, B_LOAD_CONST, 1);
    push_bc(e, B_BINARY, NB_ADD);
    push_bc(e, B_LOAD_CONST, 2);
    push_bc(e, B_BINARY, NB_MULTIPLY);
    push_bc(e, B_LOAD_CONST, 3);
    push_bc(e, B_BINARY, NB_SUBTRACT);
    push_bc(e, B_CALL, 1);
    push_bc(e, B_POP_TOP, 0);
    push_bc(e, B_LOAD_CONST, 4);
    push_bc(e, B_RETURN, 0);
    push_uop(e, U_START, 0, 0);
    push_uop(e, U_SET_IP, 0, 0);
    push_uop(e, U_CHECK_VALIDITY, 0, 0);
    push_uop(e, U_PUSH_NULL, 0, 0);
    push_uop(e, U_SET_IP, 1, 0);
    push_uop(e, U_LOAD_GLOBAL, G_PRINT, 0);
    push_uop(e, U_SET_IP, 2, 0);
    push_uop(e, U_LOAD_CONST, 0, 0);
    push_uop(e, U_SET_IP, 3, 0);
    push_uop(e, U_LOAD_CONST, 1, 0);
    push_uop(e, U_SET_IP, 4, 0);
    push_uop(e, U_BINARY_OP, NB_ADD, 0);
    push_uop(e, U_SET_IP, 5, 0);
    push_uop(e, U_LOAD_CONST, 2, 0);
    push_uop(e, U_SET_IP, 6, 0);
    push_uop(e, U_BINARY_OP, NB_MULTIPLY, 0);
    push_uop(e, U_SET_IP, 7, 0);
    push_uop(e, U_LOAD_CONST, 3, 0);
    push_uop(e, U_SET_IP, 8, 0);
    push_uop(e, U_BINARY_OP, NB_SUBTRACT, 0);
    push_uop(e, U_SET_IP, 9, 0);
    push_uop(e, U_CALL, 1, 0);
    push_uop(e, U_EXIT_TRACE, 0, 10);
}

static void ex_branch(struct example *e)
{
    e->name = "branch";
    push_const(e, v_none());
    push_local(e, v_int(3), sym_type(C_INT));
    push_local(e, v_int(5), sym_type(C_INT));
    push_bc(e, B_LOAD_FAST, 0);
    push_bc(e, B_LOAD_FAST, 1);
    push_bc(e, B_COMPARE_LT, 0);
    push_bc(e, B_TO_BOOL, 0);
    push_bc(e, B_POP_JUMP_IF_FALSE, 11);
    push_bc(e, B_PUSH_NULL, 0);
    push_bc(e, B_LOAD_GLOBAL, G_PRINT);
    push_bc(e, B_LOAD_FAST, 1);
    push_bc(e, B_CALL, 1);
    push_bc(e, B_POP_TOP, 0);
    push_bc(e, B_JUMP, 16);
    push_bc(e, B_PUSH_NULL, 0);
    push_bc(e, B_LOAD_GLOBAL, G_PRINT);
    push_bc(e, B_LOAD_FAST, 0);
    push_bc(e, B_CALL, 1);
    push_bc(e, B_POP_TOP, 0);
    push_bc(e, B_LOAD_CONST, 0);
    push_bc(e, B_RETURN, 0);
    push_uop(e, U_START, 0, 0);
    push_uop(e, U_SET_IP, 0, 0);
    push_uop(e, U_CHECK_VALIDITY, 0, 0);
    push_uop(e, U_LOAD_FAST, 0, 0);
    push_uop(e, U_RECORD_TOS_TYPE, C_INT, 0);
    push_uop(e, U_GUARD_TOS_INT, 0, 0);
    push_uop(e, U_SET_IP, 1, 0);
    push_uop(e, U_LOAD_FAST, 1, 0);
    push_uop(e, U_RECORD_TOS_TYPE, C_INT, 0);
    push_uop(e, U_GUARD_TOS_INT, 0, 0);
    push_uop(e, U_SET_IP, 2, 0);
    push_uop(e, U_COMPARE_OP_INT, 0, 0);
    push_uop(e, U_SET_IP, 3, 0);
    push_uop(e, U_TO_BOOL, 0, 0);
    push_uop(e, U_SET_IP, 4, 0);
    push_uop(e, U_GUARD_IS_FALSE_POP, 0, 11);
    push_uop(e, U_SET_IP, 5, 0);
    push_uop(e, U_PUSH_NULL, 0, 0);
    push_uop(e, U_SET_IP, 6, 0);
    push_uop(e, U_LOAD_GLOBAL, G_PRINT, 0);
    push_uop(e, U_SET_IP, 7, 0);
    push_uop(e, U_LOAD_FAST, 1, 0);
    push_uop(e, U_GUARD_TYPE_VERSION, C_FLOAT, 0);
    /* The guard above asks for a float, but the local is an int: the facts stop the trace. */
    e->raw[e->nraw - 1].target = 8;
}

static void ex_bailout(struct example *e)
{
    e->name = "bailout";
    push_const(e, v_int(1));
    push_const(e, v_int(2));
    push_const(e, v_int(0));
    push_const(e, v_float(1.5));
    push_const(e, v_float(0.5));
    push_const(e, v_none());
    push_local(e, v_int(1), sym_unknown());
    push_local(e, v_int(2), sym_unknown());
    push_local(e, v_int(0), sym_unknown());
    push_local(e, v_int(1), sym_unknown());
    push_bc(e, B_LOAD_CONST, 0);
    push_bc(e, B_STORE_FAST, 0);
    push_bc(e, B_LOAD_CONST, 1);
    push_bc(e, B_STORE_FAST, 1);
    push_bc(e, B_LOAD_CONST, 0);
    push_bc(e, B_STORE_FAST, 3);
    push_bc(e, B_LOAD_CONST, 2);
    push_bc(e, B_STORE_FAST, 2);
    push_bc(e, B_LOAD_FAST, 3);
    push_bc(e, B_LOAD_FAST, 1);
    push_bc(e, B_COMPARE_LT, 0);
    push_bc(e, B_TO_BOOL, 0);
    push_bc(e, B_POP_JUMP_IF_FALSE, 17);
    push_bc(e, B_LOAD_FAST, 0);
    push_bc(e, B_LOAD_FAST, 1);
    push_bc(e, B_BINARY, NB_ADD);
    push_bc(e, B_STORE_FAST, 2);
    push_bc(e, B_LOAD_FAST, 1);
    push_bc(e, B_LOAD_FAST, 3);
    push_bc(e, B_COMPARE_LT, 0);
    push_bc(e, B_TO_BOOL, 0);
    push_bc(e, B_POP_JUMP_IF_FALSE, 24);
    push_bc(e, B_LOAD_CONST, 2);
    push_bc(e, B_STORE_FAST, 2);
    push_bc(e, B_LOAD_FAST, 3);
    push_bc(e, B_LOAD_FAST, 1);
    push_bc(e, B_BINARY, NB_MULTIPLY);
    push_bc(e, B_STORE_FAST, 3);
    push_bc(e, B_LOAD_CONST, 1);
    push_bc(e, B_LOAD_CONST, 3);
    push_bc(e, B_BINARY, NB_MULTIPLY);
    push_bc(e, B_STORE_FAST, 2);
    push_bc(e, B_LOAD_CONST, 3);
    push_bc(e, B_LOAD_CONST, 1);
    push_bc(e, B_BINARY, NB_MULTIPLY);
    push_bc(e, B_STORE_FAST, 2);
    push_bc(e, B_LOAD_CONST, 3);
    push_bc(e, B_LOAD_CONST, 4);
    push_bc(e, B_BINARY, NB_ADD);
    push_bc(e, B_STORE_FAST, 2);
    push_bc(e, B_LOAD_FAST, 2);
    push_bc(e, B_LOAD_CONST, 3);
    push_bc(e, B_BINARY, NB_SUBTRACT);
    push_bc(e, B_STORE_FAST, 2);
    push_bc(e, B_LOAD_FAST, 3);
    push_bc(e, B_LOAD_CONST, 0);
    push_bc(e, B_BINARY, NB_SUBTRACT);
    push_bc(e, B_STORE_FAST, 3);
    push_bc(e, B_PUSH_NULL, 0);
    push_bc(e, B_LOAD_GLOBAL, G_PRINT);
    push_bc(e, B_LOAD_FAST, 2);
    push_bc(e, B_LOAD_FAST, 3);
    push_bc(e, B_CALL, 2);
    push_bc(e, B_POP_TOP, 0);
    push_bc(e, B_LOAD_CONST, 5);
    push_bc(e, B_RETURN, 0);
    push_uop(e, U_START, 0, 0);
    push_uop(e, U_SET_IP, 8, 0);
    push_uop(e, U_CHECK_VALIDITY, 0, 0);
    push_uop(e, U_LOAD_FAST, 3, 0);
    push_uop(e, U_GUARD_TOS_INT, 0, 0);
    push_uop(e, U_SET_IP, 9, 0);
    push_uop(e, U_LOAD_FAST, 1, 0);
    /* The trace recorded a float guard here; this run has an int, so the guard leaves. */
    push_uop(e, U_GUARD_TYPE_VERSION, C_FLOAT, 10);
    push_uop(e, U_EXIT_TRACE, 0, 10);
}

static void ex_call(struct example *e)
{
    e->name = "call";
    push_const(e, v_int(5));
    push_const(e, v_none());
    push_local(e, v_call("fact"), sym_type(C_FUNCTION));
    push_bc(e, B_PUSH_NULL, 0);
    push_bc(e, B_LOAD_GLOBAL, G_PRINT);
    push_bc(e, B_PUSH_NULL, 0);
    push_bc(e, B_LOAD_FAST, 0);
    push_bc(e, B_LOAD_CONST, 0);
    push_bc(e, B_CALL, 1);
    push_bc(e, B_CALL, 1);
    push_bc(e, B_POP_TOP, 0);
    push_bc(e, B_LOAD_CONST, 1);
    push_bc(e, B_RETURN, 0);
    push_uop(e, U_START, 0, 0);
    push_uop(e, U_SET_IP, 0, 0);
    push_uop(e, U_CHECK_VALIDITY, 0, 0);
    push_uop(e, U_PUSH_NULL, 0, 0);
    push_uop(e, U_SET_IP, 1, 0);
    push_uop(e, U_LOAD_GLOBAL, G_PRINT, 0);
    push_uop(e, U_SET_IP, 2, 0);
    push_uop(e, U_PUSH_NULL, 0, 0);
    push_uop(e, U_SET_IP, 3, 0);
    push_uop(e, U_LOAD_FAST, 0, 0);
    push_uop(e, U_SET_IP, 4, 0);
    push_uop(e, U_LOAD_CONST, 0, 0);
    push_uop(e, U_RECORD_TOS_TYPE, C_INT, 0);
    push_uop(e, U_GUARD_TOS_INT, 0, 0);
    push_uop(e, U_EXIT_TRACE, 0, 5);
}

static void ex_constfold(struct example *e)
{
    e->name = "constfold";
    push_const(e, v_int(2));
    push_const(e, v_int(3));
    push_const(e, v_none());
    push_bc(e, B_PUSH_NULL, 0);
    push_bc(e, B_LOAD_GLOBAL, G_PRINT);
    push_bc(e, B_LOAD_CONST, 0);
    push_bc(e, B_LOAD_CONST, 1);
    push_bc(e, B_BINARY, NB_ADD);
    push_bc(e, B_CALL, 1);
    push_bc(e, B_POP_TOP, 0);
    push_bc(e, B_LOAD_CONST, 2);
    push_bc(e, B_RETURN, 0);
    push_uop(e, U_START, 0, 0);
    push_uop(e, U_SET_IP, 0, 0);
    push_uop(e, U_CHECK_VALIDITY, 0, 0);
    push_uop(e, U_PUSH_NULL, 0, 0);
    push_uop(e, U_SET_IP, 1, 0);
    push_uop(e, U_LOAD_GLOBAL, G_PRINT, 0);
    push_uop(e, U_SET_IP, 2, 0);
    push_uop(e, U_LOAD_CONST, 0, 0);
    push_uop(e, U_SET_IP, 3, 0);
    push_uop(e, U_LOAD_CONST, 1, 0);
    push_uop(e, U_SET_IP, 4, 0);
    push_uop(e, U_BINARY_OP_ADD_INT, NB_ADD, 0);
    push_uop(e, U_SET_IP, 5, 0);
    push_uop(e, U_CALL, 1, 0);
    push_uop(e, U_EXIT_TRACE, 0, 6);
}

static void ex_guards(struct example *e)
{
    e->name = "guards";
    push_const(e, v_int(3));
    push_const(e, v_int(1));
    push_const(e, v_float(2.5));
    push_const(e, v_float(2.0));
    push_const(e, v_int(2));
    push_const(e, v_none());
    push_local(e, v_int(3), sym_unknown());
    push_local(e, v_none(), sym_unknown());
    push_local(e, v_none(), sym_unknown());
    push_local(e, v_float(2.5), sym_unknown());
    push_bc(e, B_LOAD_CONST, 0);
    push_bc(e, B_STORE_FAST, 0);
    push_bc(e, B_LOAD_CONST, 2);
    push_bc(e, B_STORE_FAST, 3);
    push_bc(e, B_LOAD_FAST, 0);
    push_bc(e, B_LOAD_CONST, 1);
    push_bc(e, B_BINARY, NB_ADD);
    push_bc(e, B_STORE_FAST, 1);
    push_bc(e, B_PUSH_NULL, 0);
    push_bc(e, B_LOAD_GLOBAL, G_PRINT);
    push_bc(e, B_LOAD_FAST, 1);
    push_bc(e, B_CALL, 1);
    push_bc(e, B_POP_TOP, 0);
    push_bc(e, B_LOAD_FAST, 0);
    push_bc(e, B_LOAD_FAST, 1);
    push_bc(e, B_BINARY, NB_ADD);
    push_bc(e, B_STORE_FAST, 2);
    push_bc(e, B_PUSH_NULL, 0);
    push_bc(e, B_LOAD_GLOBAL, G_PRINT);
    push_bc(e, B_LOAD_FAST, 2);
    push_bc(e, B_CALL, 1);
    push_bc(e, B_POP_TOP, 0);
    push_bc(e, B_PUSH_NULL, 0);
    push_bc(e, B_LOAD_GLOBAL, G_PRINT);
    push_bc(e, B_LOAD_FAST, 3);
    push_bc(e, B_LOAD_CONST, 3);
    push_bc(e, B_BINARY, NB_ADD);
    push_bc(e, B_CALL, 1);
    push_bc(e, B_POP_TOP, 0);
    push_bc(e, B_PUSH_NULL, 0);
    push_bc(e, B_LOAD_GLOBAL, G_PRINT);
    push_bc(e, B_LOAD_FAST, 3);
    push_bc(e, B_LOAD_CONST, 3);
    push_bc(e, B_BINARY, NB_MULTIPLY);
    push_bc(e, B_CALL, 1);
    push_bc(e, B_POP_TOP, 0);
    push_bc(e, B_LOAD_CONST, 5);
    push_bc(e, B_RETURN, 0);
    push_uop(e, U_START, 0, 0);
    push_uop(e, U_SET_IP, 4, 0);
    push_uop(e, U_CHECK_VALIDITY, 0, 0);
    push_uop(e, U_LOAD_FAST, 0, 0);
    push_uop(e, U_RECORD_TOS_TYPE, C_INT, 0);
    push_uop(e, U_GUARD_TYPE_VERSION, C_INT, 0);
    push_uop(e, U_SET_IP, 5, 0);
    push_uop(e, U_LOAD_CONST, 1, 0);
    push_uop(e, U_SET_IP, 6, 0);
    push_uop(e, U_BINARY_OP, NB_ADD, 0);
    push_uop(e, U_SET_IP, 7, 0);
    push_uop(e, U_STORE_FAST, 1, 0);
    push_uop(e, U_SET_IP, 8, 0);
    push_uop(e, U_PUSH_NULL, 0, 0);
    push_uop(e, U_SET_IP, 9, 0);
    push_uop(e, U_LOAD_GLOBAL, G_PRINT, 0);
    push_uop(e, U_SET_IP, 10, 0);
    push_uop(e, U_LOAD_FAST, 1, 0);
    push_uop(e, U_SET_IP, 11, 0);
    push_uop(e, U_CALL, 1, 0);
    push_uop(e, U_SET_IP, 12, 0);
    push_uop(e, U_POP_TOP, 0, 0);
    push_uop(e, U_SET_IP, 13, 0);
    push_uop(e, U_LOAD_FAST, 0, 0);
    push_uop(e, U_GUARD_TYPE_VERSION, C_INT, 0);
    push_uop(e, U_SET_IP, 14, 0);
    push_uop(e, U_LOAD_FAST, 1, 0);
    push_uop(e, U_SET_IP, 15, 0);
    push_uop(e, U_BINARY_OP, NB_ADD, 0);
    push_uop(e, U_SET_IP, 16, 0);
    push_uop(e, U_STORE_FAST, 2, 0);
    push_uop(e, U_SET_IP, 17, 0);
    push_uop(e, U_PUSH_NULL, 0, 0);
    push_uop(e, U_SET_IP, 18, 0);
    push_uop(e, U_LOAD_GLOBAL, G_PRINT, 0);
    push_uop(e, U_SET_IP, 19, 0);
    push_uop(e, U_LOAD_FAST, 2, 0);
    push_uop(e, U_SET_IP, 20, 0);
    push_uop(e, U_CALL, 1, 0);
    push_uop(e, U_SET_IP, 21, 0);
    push_uop(e, U_POP_TOP, 0, 0);
    push_uop(e, U_SET_IP, 22, 0);
    push_uop(e, U_PUSH_NULL, 0, 0);
    push_uop(e, U_SET_IP, 23, 0);
    push_uop(e, U_LOAD_GLOBAL, G_PRINT, 0);
    push_uop(e, U_SET_IP, 24, 0);
    push_uop(e, U_LOAD_CONST, 3, 0);
    push_uop(e, U_SET_IP, 25, 0);
    push_uop(e, U_LOAD_FAST, 3, 0);
    push_uop(e, U_GUARD_TYPE_VERSION, C_FLOAT, 0);
    push_uop(e, U_SET_IP, 26, 0);
    push_uop(e, U_BINARY_OP, NB_ADD, 0);
    push_uop(e, U_SET_IP, 27, 0);
    push_uop(e, U_CALL, 1, 0);
    push_uop(e, U_SET_IP, 28, 0);
    push_uop(e, U_POP_TOP, 0, 0);
    push_uop(e, U_SET_IP, 29, 0);
    push_uop(e, U_PUSH_NULL, 0, 0);
    push_uop(e, U_SET_IP, 30, 0);
    push_uop(e, U_LOAD_GLOBAL, G_PRINT, 0);
    push_uop(e, U_SET_IP, 31, 0);
    push_uop(e, U_LOAD_FAST, 3, 0);
    push_uop(e, U_SET_IP, 32, 0);
    push_uop(e, U_LOAD_CONST, 4, 0);
    push_uop(e, U_SET_IP, 33, 0);
    push_uop(e, U_BINARY_OP, NB_MULTIPLY, 0);
    push_uop(e, U_SET_IP, 34, 0);
    push_uop(e, U_CALL, 1, 0);
    push_uop(e, U_SET_IP, 35, 0);
    push_uop(e, U_POP_TOP, 0, 0);
    /* A guard the facts cannot disprove, and the value here does not have the wanted type. */
    push_uop(e, U_LOAD_CONST, 2, 0);
    push_uop(e, U_GUARD_TOS_INT, 0, 36);
    push_uop(e, U_EXIT_TRACE, 0, 36);
}

static void ex_loop(struct example *e)
{
    e->name = "loop";
    push_const(e, v_int(0));
    push_const(e, v_int(1));
    push_const(e, v_int(11));
    push_const(e, v_none());
    push_local(e, v_int(0), sym_type(C_INT));
    push_local(e, v_int(1), sym_type(C_INT));
    push_bc(e, B_LOAD_CONST, 0);
    push_bc(e, B_STORE_FAST, 0);
    push_bc(e, B_LOAD_CONST, 1);
    push_bc(e, B_STORE_FAST, 1);
    push_bc(e, B_LOAD_FAST, 1);
    push_bc(e, B_LOAD_CONST, 2);
    push_bc(e, B_COMPARE_LT, 0);
    push_bc(e, B_TO_BOOL, 0);
    push_bc(e, B_POP_JUMP_IF_FALSE, 18);
    push_bc(e, B_LOAD_FAST, 0);
    push_bc(e, B_LOAD_FAST, 1);
    push_bc(e, B_BINARY, NB_ADD);
    push_bc(e, B_STORE_FAST, 0);
    push_bc(e, B_LOAD_FAST, 1);
    push_bc(e, B_LOAD_CONST, 1);
    push_bc(e, B_BINARY, NB_ADD);
    push_bc(e, B_STORE_FAST, 1);
    push_bc(e, B_JUMP, 4);
    push_bc(e, B_PUSH_NULL, 0);
    push_bc(e, B_LOAD_GLOBAL, G_PRINT);
    push_bc(e, B_LOAD_FAST, 0);
    push_bc(e, B_CALL, 1);
    push_bc(e, B_POP_TOP, 0);
    push_bc(e, B_LOAD_CONST, 3);
    push_bc(e, B_RETURN, 0);
    push_uop(e, U_START, 0, 0);
    push_uop(e, U_SET_IP, 4, 0);
    push_uop(e, U_CHECK_VALIDITY, 0, 0);
    push_uop(e, U_LOAD_FAST, 1, 0);
    push_uop(e, U_GUARD_TOS_INT, 0, 0);
    push_uop(e, U_SET_IP, 5, 0);
    push_uop(e, U_LOAD_CONST, 2, 0);
    push_uop(e, U_SET_IP, 6, 0);
    push_uop(e, U_COMPARE_OP_INT, 0, 0);
    push_uop(e, U_SET_IP, 7, 0);
    push_uop(e, U_TO_BOOL, 0, 0);
    push_uop(e, U_SET_IP, 8, 0);
    push_uop(e, U_GUARD_IS_FALSE_POP, 0, 18);
    push_uop(e, U_SET_IP, 9, 0);
    push_uop(e, U_LOAD_FAST, 0, 0);
    push_uop(e, U_GUARD_TOS_INT, 0, 0);
    push_uop(e, U_SET_IP, 10, 0);
    push_uop(e, U_LOAD_FAST, 1, 0);
    push_uop(e, U_GUARD_TOS_INT, 0, 0);
    push_uop(e, U_SET_IP, 11, 0);
    push_uop(e, U_BINARY_OP, NB_ADD, 0);
    push_uop(e, U_SET_IP, 12, 0);
    push_uop(e, U_STORE_FAST, 0, 0);
    push_uop(e, U_SET_IP, 13, 0);
    push_uop(e, U_LOAD_FAST, 1, 0);
    push_uop(e, U_GUARD_TOS_INT, 0, 0);
    push_uop(e, U_SET_IP, 14, 0);
    push_uop(e, U_LOAD_CONST, 1, 0);
    push_uop(e, U_SET_IP, 15, 0);
    push_uop(e, U_BINARY_OP, NB_ADD, 0);
    push_uop(e, U_SET_IP, 16, 0);
    push_uop(e, U_STORE_FAST, 1, 0);
    push_uop(e, U_SET_IP, 17, 0);
    push_uop(e, U_JUMP_TO_TOP, 0, 0);
}

static int build_example(const char *name, struct example *e)
{
    memset(e, 0, sizeof *e);
    if (strcmp(name, "hello") == 0) {
        ex_hello(e);
    } else if (strcmp(name, "arithmetic") == 0) {
        ex_arithmetic(e);
    } else if (strcmp(name, "bailout") == 0) {
        ex_bailout(e);
    } else if (strcmp(name, "branch") == 0) {
        ex_branch(e);
    } else if (strcmp(name, "call") == 0) {
        ex_call(e);
    } else if (strcmp(name, "constfold") == 0) {
        ex_constfold(e);
    } else if (strcmp(name, "guards") == 0) {
        ex_guards(e);
    } else if (strcmp(name, "loop") == 0) {
        ex_loop(e);
    } else {
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------------------------------
 * Stage 1: the bytecode and the recorded trace.
 * ---------------------------------------------------------------------------------------- */

static const char *const bc_names[] = {
    "LOAD_CONST", "LOAD_FAST", "STORE_FAST", "LOAD_GLOBAL", "PUSH_NULL", "POP_TOP", "BINARY_OP",
    "COMPARE_OP", "TO_BOOL", "POP_JUMP_IF_FALSE", "JUMP_FORWARD", "CALL", "RETURN_VALUE"
};

/* Renders a constant the way the dump spells it: 3, 2.5, "text" or None. */
static void value_text(const struct value *v, char *buf, size_t n)
{
    if (v->kind == V_INT) {
        snprintf(buf, n, "%ld", v->i);
    } else if (v->kind == V_FLOAT) {
        if (v->f == (double)(long)v->f) {
            snprintf(buf, n, "%.1f", v->f);
        } else {
            snprintf(buf, n, "%.14g", v->f);
        }
    } else if (v->kind == V_NONE) {
        snprintf(buf, n, "None");
    } else {
        snprintf(buf, n, "\"%s\"", v->s);
    }
}

static void bc_arg_text(const struct example *e, int i, char *buf, size_t n)
{
    const struct bc *ins = &e->bc[i];
    char value[64];
    if (ins->op == B_LOAD_CONST) {
        value_text(&e->consts[ins->arg], value, sizeof value);
        snprintf(buf, n, "(%d) %s", ins->arg, value);
    } else if (ins->op == B_LOAD_FAST || ins->op == B_STORE_FAST || ins->op == B_CALL) {
        snprintf(buf, n, "(%d)", ins->arg);
    } else if (ins->op == B_LOAD_GLOBAL) {
        snprintf(buf, n, "(%s)", global_name(ins->arg));
    } else if (ins->op == B_POP_JUMP_IF_FALSE || ins->op == B_JUMP) {
        snprintf(buf, n, "(-> %d)", ins->arg);
    } else if (ins->op == B_BINARY) {
        snprintf(buf, n, "(%s)", nb_name(ins->arg));
    } else {
        buf[0] = '\0';
    }
}

/* The text after a uop's name: its operands, or the exit it names. */
static void uop_arg_text(const struct example *e, const struct uop *o, char *buf, size_t n)
{
    char value[64];
    if (o->kind == U_SET_IP) {
        snprintf(buf, n, "%d", o->arg);
    } else if (o->kind == U_RECORD_TOS_TYPE) {
        snprintf(buf, n, "%s", cls_name((enum cls)o->arg));
    } else if (o->kind == U_LOAD_CONST) {
        if (o->arg < 0) {
            snprintf(buf, n, "%ld", o->imm);
        } else {
            value_text(&e->consts[o->arg], value, sizeof value);
            snprintf(buf, n, "%d %s", o->arg, value);
        }
    } else if (o->kind == U_LOAD_FAST || o->kind == U_STORE_FAST || o->kind == U_CALL) {
        snprintf(buf, n, "%d", o->arg);
    } else if (o->kind == U_GUARD_TYPE_VERSION) {
        enum cls cls = (enum cls)o->arg;
        snprintf(buf, n, "%s@v%d", cls_name(cls), cls_version(cls));
    } else if (o->kind == U_GUARD_IS_FALSE_POP || o->kind == U_EXIT_TRACE) {
        snprintf(buf, n, "(-> bytecode %d)", o->target);
    } else if (o->kind == U_BINARY_OP) {
        snprintf(buf, n, "%s", nb_name(o->arg));
    } else if (o->kind == U_SPILL) {
        snprintf(buf, n, "%d -> %d, spilled the cached top", o->arg, o->target);
    } else if (o->kind == U_RELOAD) {
        snprintf(buf, n, "%d -> %d, reloaded from the stack", o->arg, o->target);
    } else {
        buf[0] = '\0';
    }
}

static void stage_uops(const struct example *e)
{
    char arg[96];
    int i;
    P("== stage_uops ==\n");
    P("bytecode (%d instructions):\n", e->nbc);
    for (i = 0; i < e->nbc; i++) {
        bc_arg_text(e, i, arg, sizeof arg);
        P("%4d  %-20s %s\n", i, bc_names[(int)e->bc[i].op], arg);
    }
    P("trace (%d uops, one path):\n", e->nraw);
    for (i = 0; i < e->nraw; i++) {
        uop_arg_text(e, &e->raw[i], arg, sizeof arg);
        if (arg[0] == '\0') {
            P("%4d  %s\n", i, uop_name(e->raw[i].kind));
        } else {
            P("%4d  %s %s\n", i, uop_name(e->raw[i].kind), arg);
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * Stage 2: the forward abstract interpretation. A stack slot and a local both hold an index
 * into one pool of symbols, so narrowing a slot through its local is seen by the local too,
 * as the real JIT's shared JitOptRef is.
 * ---------------------------------------------------------------------------------------- */

struct outcome {
    int dead;          /* a load the fold consumed */
    int proven;        /* a guard the facts prove redundant */
    int fold;          /* a _BINARY_OP on two constants */
    long folded;       /* the folded value */
    int spec;          /* the specialized uop, or 0 */
    int contradiction; /* the uop is impossible under the facts */
    char learn[128];
    struct sym stack[MAX_STACK];
    int sp;
};

struct analysis {
    struct outcome out[MAX_UOPS];
    int filter; /* the dependency bloom filter, one bit per class */
    int count;  /* the uops the analysis reached */
};

#define MAX_SYMS (MAX_UOPS + MAX_LOCALS + 8)

struct ana {
    struct sym pool[MAX_SYMS];
    int npool;
    int stack[MAX_STACK];
    int sp;
    int locals[MAX_LOCALS];
};

static int add_sym(struct ana *a, struct sym s)
{
    int index = a->npool;
    a->pool[index] = s;
    a->npool++;
    return index;
}

static void push_sym(struct ana *a, struct sym s)
{
    a->stack[a->sp] = add_sym(a, s);
    a->sp++;
}

static struct sym *top_sym(struct ana *a)
{
    return &a->pool[a->stack[a->sp - 1]];
}

static int pop_sym(struct ana *a)
{
    a->sp--;
    return a->stack[a->sp];
}

/* A symbol already has the guarded class, so the guard adds no fact. */
static int sym_matches(const struct sym *s, enum cls cls)
{
    return (s->tag == S_TYPE || s->tag == S_CONST) && s->cls == cls;
}

static const char *fold_verb(int op)
{
    if (op == NB_ADD) {
        return "addition";
    }
    if (op == NB_MULTIPLY) {
        return "multiply";
    }
    return "subtract";
}

static long fold_value(int op, long left, long right)
{
    if (op == NB_ADD) {
        return left + right;
    }
    if (op == NB_MULTIPLY) {
        return left * right;
    }
    return left - right;
}

static void analyze(const struct example *e, struct analysis *an)
{
    struct ana a;
    int i;
    memset(an, 0, sizeof *an);
    memset(&a, 0, sizeof a);
    for (i = 0; i < e->nlocals; i++) {
        a.locals[i] = add_sym(&a, e->entry[i]);
    }
    for (i = 0; i < e->nraw; i++) {
        const struct uop *o = &e->raw[i];
        struct outcome *r = &an->out[i];
        char sb[64];
        int k;
        an->count = i + 1;
        if (o->kind == U_START) {
            snprintf(r->learn, sizeof r->learn, "trace entry, %d locals", e->nlocals);
        } else if (o->kind == U_SET_IP) {
            snprintf(r->learn, sizeof r->learn, "bytecode offset %d", o->arg);
        } else if (o->kind == U_CHECK_VALIDITY) {
            snprintf(r->learn, sizeof r->learn, "the code object is still valid");
        } else if (o->kind == U_RECORD_TOS_TYPE) {
            snprintf(r->learn, sizeof r->learn, "recorded TOS type %s",
                     cls_name((enum cls)o->arg));
        } else if (o->kind == U_LOAD_CONST) {
            struct sym s = sym_const(&e->consts[o->arg], i);
            sym_str(&s, r->learn, sizeof r->learn);
            push_sym(&a, s);
        } else if (o->kind == U_LOAD_FAST) {
            a.stack[a.sp] = a.locals[o->arg];
            a.sp++;
            sym_str(&a.pool[a.locals[o->arg]], sb, sizeof sb);
            snprintf(r->learn, sizeof r->learn, "local %d is %s", o->arg, sb);
        } else if (o->kind == U_STORE_FAST) {
            a.locals[o->arg] = pop_sym(&a);
            sym_str(&a.pool[a.locals[o->arg]], sb, sizeof sb);
            snprintf(r->learn, sizeof r->learn, "local %d = %s", o->arg, sb);
        } else if (o->kind == U_LOAD_GLOBAL) {
            push_sym(&a, sym_non_null(i));
            snprintf(r->learn, sizeof r->learn, "pushed NON_NULL builtin_function_or_method");
        } else if (o->kind == U_PUSH_NULL) {
            push_sym(&a, sym_null(i));
            snprintf(r->learn, sizeof r->learn, "pushed NULL");
        } else if (o->kind == U_POP_TOP) {
            sym_str(&a.pool[pop_sym(&a)], r->learn, sizeof r->learn);
        } else if (o->kind == U_GUARD_TOS_INT || o->kind == U_GUARD_TYPE_VERSION) {
            enum cls cls = o->kind == U_GUARD_TOS_INT ? C_INT : (enum cls)o->arg;
            struct sym *s = top_sym(&a);
            if (sym_matches(s, cls)) {
                sym_str(s, sb, sizeof sb);
                snprintf(r->learn, sizeof r->learn, "guard proved: TOS is %s", sb);
                r->proven = 1;
            } else if (s->tag == S_TYPE) {
                sym_str(s, sb, sizeof sb);
                snprintf(r->learn, sizeof r->learn, "contradiction: TOS is %s, not %s@v%d", sb,
                         cls_name(cls), cls_version(cls));
                r->contradiction = 1;
            } else {
                s->tag = S_TYPE;
                s->cls = cls;
                s->version = cls_version(cls);
                an->filter |= 1 << (int)cls;
                snprintf(r->learn, sizeof r->learn,
                         "TOS narrowed to %s@v%d from the recorded type, watch %s",
                         cls_name(cls), cls_version(cls), cls_name(cls));
            }
        } else if (o->kind == U_GUARD_IS_FALSE_POP) {
            (void)pop_sym(&a);
            snprintf(r->learn, sizeof r->learn,
                     "TOS is truthy; the falsey arm exits to offset %d", o->target);
        } else if (o->kind == U_COMPARE_OP_INT) {
            (void)pop_sym(&a);
            (void)pop_sym(&a);
            push_sym(&a, sym_class(C_BOOL, i));
            snprintf(r->learn, sizeof r->learn, "int comparison of int: result is bool");
        } else if (o->kind == U_TO_BOOL) {
            (void)pop_sym(&a);
            push_sym(&a, sym_truth(i));
            snprintf(r->learn, sizeof r->learn, "TOS becomes TRUTHINESS");
        } else if (o->kind == U_BINARY_OP || o->kind == U_BINARY_OP_ADD_INT) {
            int right = pop_sym(&a);
            int left = pop_sym(&a);
            struct sym *l = &a.pool[left];
            struct sym *rr = &a.pool[right];
            struct sym made;
            /* Only two int constants are folded; a float constant would need a float uop. */
            if ((l->tag == S_CONST) & (rr->tag == S_CONST) & (l->cls == C_INT) &
                (rr->cls == C_INT)) {
                long folded = fold_value(o->arg, l->value, rr->value);
                r->fold = 1;
                r->folded = folded;
                an->out[l->origin].dead = 1;
                an->out[rr->origin].dead = 1;
                made = sym_const(&(struct value){V_INT, folded, 0.0, NULL}, i);
                snprintf(r->learn, sizeof r->learn,
                         "folded %s to KNOWN_VALUE %ld and consumed both loads",
                         fold_verb(o->arg), folded);
            } else if (o->arg == NB_ADD) {
                /* Both operands are always classified, so the dump cannot depend on order. */
                if ((l->cls == C_INT) & (rr->cls == C_INT)) {
                    r->spec = U_BINARY_OP_ADD_INT;
                    made = sym_class(C_INT, i);
                    snprintf(r->learn, sizeof r->learn, "int + int: result is int");
                } else {
                    r->spec = U_BINARY_OP_ADD_FLOAT;
                    made = sym_class(C_FLOAT, i);
                    snprintf(r->learn, sizeof r->learn, "float addition: result is float");
                }
            } else {
                r->spec = U_BINARY_OP_MULTIPLY_FLOAT;
                made = sym_class(C_FLOAT, i);
                snprintf(r->learn, sizeof r->learn, "float multiply: result is float");
            }
            if (o->kind != U_BINARY_OP) {
                r->spec = 0;
            }
            push_sym(&a, made);
        } else if (o->kind == U_CALL) {
            for (k = 0; k < o->arg; k++) {
                (void)pop_sym(&a);
            }
            (void)pop_sym(&a);
            (void)pop_sym(&a);
            push_sym(&a, sym_null(i));
            snprintf(r->learn, sizeof r->learn, "call of %d argument(s) returns None", o->arg);
        } else if (o->kind == U_EXIT_TRACE) {
            snprintf(r->learn, sizeof r->learn, "leaves for bytecode offset %d", o->target);
        } else {
            snprintf(r->learn, sizeof r->learn, "jumps to the top of the trace");
        }
        r->sp = a.sp;
        for (k = 0; k < a.sp; k++) {
            r->stack[k] = a.pool[a.stack[k]];
        }
        if (r->contradiction) {
            break;
        }
    }
}

static void stack_str(const struct sym *st, int sp, char *buf, size_t n)
{
    size_t used = 0;
    int k;
    if (sp == 0) {
        snprintf(buf, n, "(empty)");
        return;
    }
    buf[0] = '\0';
    for (k = 0; k < sp; k++) {
        char one[64];
        int wrote;
        sym_str(&st[k], one, sizeof one);
        wrote = snprintf(buf + used, n - used, "%s%s", k == 0 ? "" : " | ", one);
        used += (size_t)wrote;
    }
}

static void stage_facts(const struct example *e, const struct analysis *an)
{
    char arg[96];
    char st[512];
    int i;
    P("== stage_facts ==\n");
    if (e->nlocals == 0) {
        P("entry locals: (none)\n");
    } else {
        char one[64];
        P("entry locals:\n");
        for (i = 0; i < e->nlocals; i++) {
            sym_str(&e->entry[i], one, sizeof one);
            P("  local %d = %s\n", i, one);
        }
    }
    for (i = 0; i < an->count; i++) {
        const struct outcome *r = &an->out[i];
        uop_arg_text(e, &e->raw[i], arg, sizeof arg);
        P("%4d  %-24s %s\n", i, uop_name(e->raw[i].kind), arg);
        P("       fact: %s\n", r->learn);
        stack_str(r->stack, r->sp, st, sizeof st);
        P("       stack: %s\n", st);
        if (r->contradiction) {
            P("       contradiction: the trace stops here\n");
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * Stage 3: re-emit the trace from the facts.
 * ---------------------------------------------------------------------------------------- */

struct trace {
    struct uop op[MAX_UOPS];
    int n;
};

static void emit_op(struct trace *t, struct uop o)
{
    t->op[t->n] = o;
    t->n++;
}

static void stage_optimize(const struct example *e, const struct analysis *an, struct trace *opt,
                           int *removed)
{
    char arg[96];
    int i;
    int guards = 0;
    memset(opt, 0, sizeof *opt);
    P("== stage_optimize ==\n");
    for (i = 0; i < an->count; i++) {
        const struct uop *o = &e->raw[i];
        const struct outcome *r = &an->out[i];
        struct uop out = *o;
        uop_arg_text(e, o, arg, sizeof arg);
        if (o->kind == U_SET_IP || o->kind == U_CHECK_VALIDITY || o->kind == U_RECORD_TOS_TYPE) {
            P("%4d  dropped %-20s %s\n", i, uop_name(o->kind), arg);
            continue;
        }
        if (r->dead) {
            P("%4d  %-20s %s -> _NOP, the fold consumed this load\n", i, uop_name(o->kind), arg);
            out.kind = U_NOP;
            out.arg = 0;
            out.target = 0;
            out.imm = 0;
        } else if (r->proven) {
            P("%4d  %-20s %s -> _NOP, proved by the facts\n", i, uop_name(o->kind), arg);
            guards++;
            out.kind = U_NOP;
            out.arg = 0;
            out.target = 0;
            out.imm = 0;
        } else if (r->contradiction) {
            P("%4d  %-20s %s -> contradictory, trace ends in an exit\n", i, uop_name(o->kind),
              arg);
            P("       %s\n", r->learn);
            out.kind = U_EXIT_TRACE;
            out.arg = 0;
            out.target = o->target;
            out.imm = 0;
            emit_op(opt, out);
            break;
        } else if (r->fold) {
            P("%4d  %-20s %s -> _LOAD_CONST_INLINE %ld, folded\n", i, uop_name(o->kind), arg,
              r->folded);
            out.kind = U_LOAD_CONST;
            out.arg = -1;
            out.target = 0;
            out.imm = r->folded;
        } else if (r->spec != 0) {
            P("%4d  %-20s %s -> %s, specialized\n", i, uop_name(o->kind), arg,
              uop_name((enum uop_kind)r->spec));
            out.kind = (enum uop_kind)r->spec;
        } else {
            P("%4d  %-20s %s\n", i, uop_name(o->kind), arg);
        }
        emit_op(opt, out);
    }
    P("optimized trace (%d uops, %d guard(s) removed):\n", opt->n, guards);
    for (i = 0; i < opt->n; i++) {
        uop_arg_text(e, &opt->op[i], arg, sizeof arg);
        P("%4d  %s %s\n", i, uop_name(opt->op[i].kind), arg);
    }
    {
        char deps[64];
        size_t used = 0;
        int c;
        deps[0] = '\0';
        for (c = 0; c < 5; c++) {
            if ((an->filter & (1 << c)) != 0) {
                int wrote = snprintf(deps + used, sizeof deps - used, "%s%s",
                                     used == 0 ? "" : ", ", cls_name((enum cls)c));
                used += (size_t)wrote;
            }
        }
        P("dependencies: {%s} bloom 0x%02x\n", deps, an->filter);
    }
    *removed = guards;
}

/* ------------------------------------------------------------------------------------------
 * Stage 4: the depth-indexed caching table. Each uop names the cached depth it wants and the
 * depth it leaves behind; when the two differ from the depth at hand, a spill or reload runs
 * first, exactly as _PyUop_Caching and _PyUop_SpillsAndReloads drive stack_allocate.
 * ---------------------------------------------------------------------------------------- */

static int is_push(enum uop_kind k)
{
    return k == U_LOAD_CONST || k == U_LOAD_FAST || k == U_LOAD_GLOBAL || k == U_PUSH_NULL;
}

static int pops_one(enum uop_kind k)
{
    return k == U_POP_TOP || k == U_STORE_FAST || k == U_GUARD_IS_FALSE_POP;
}

static int pops_two(enum uop_kind k)
{
    return k == U_COMPARE_OP_INT || k == U_BINARY_OP_ADD_INT || k == U_BINARY_OP_ADD_FLOAT ||
           k == U_BINARY_OP_MULTIPLY_FLOAT;
}

static void cache_row(enum uop_kind k, int depth, int *best, int *out)
{
    if (is_push(k)) {
        *best = depth < MAX_CACHE ? depth : MAX_CACHE - 1;
        *out = *best + 1;
    } else if (k == U_CALL || pops_two(k)) {
        *best = MAX_CACHE;
        *out = 1;
    } else if (pops_one(k)) {
        *best = depth;
        *out = depth - 1;
    } else {
        *best = depth;
        *out = depth;
    }
}

static struct uop depth_op(enum uop_kind kind, int from, int to)
{
    struct uop o;
    o.kind = kind;
    o.arg = from;
    o.target = to;
    o.imm = 0;
    return o;
}

static void print_cached(const char *label, int index, const char *name, const char *arg,
                         int from, int to)
{
    if (arg[0] == '\0') {
        P("%4d  %s (%s %d -> %d)\n", index, name, label, from, to);
    } else {
        P("%4d  %s %s (%s %d -> %d)\n", index, name, arg, label, from, to);
    }
}

static void stage_stack(const struct example *e, const struct trace *opt, struct trace *cached)
{
    char arg[96];
    char name[64];
    int depth = 0;
    int i;
    memset(cached, 0, sizeof *cached);
    P("== stage_stack ==\n");
    for (i = 0; i < opt->n; i++) {
        const struct uop *o = &opt->op[i];
        int best;
        int out;
        if (o->kind == U_NOP) {
            continue;
        }
        cache_row(o->kind, depth, &best, &out);
        while (depth > best) {
            struct uop spill = depth_op(U_SPILL, depth, depth - 1);
            uop_arg_text(e, &spill, arg, sizeof arg);
            snprintf(name, sizeof name, "%s_c%d", uop_name(U_SPILL), depth);
            print_cached("depth", cached->n, name, arg, depth, depth - 1);
            emit_op(cached, spill);
            depth--;
        }
        while (depth < best) {
            struct uop reload = depth_op(U_RELOAD, depth, depth + 1);
            uop_arg_text(e, &reload, arg, sizeof arg);
            snprintf(name, sizeof name, "%s_c%d", uop_name(U_RELOAD), depth);
            print_cached("depth", cached->n, name, arg, depth, depth + 1);
            emit_op(cached, reload);
            depth++;
        }
        uop_arg_text(e, o, arg, sizeof arg);
        snprintf(name, sizeof name, "%s_c%d", uop_name(o->kind), depth);
        print_cached("depth", cached->n, name, arg, depth, out);
        emit_op(cached, *o);
        depth = out;
    }
    P("cached trace (%d uops):\n", cached->n);
    for (i = 0; i < cached->n; i++) {
        uop_arg_text(e, &cached->op[i], arg, sizeof arg);
        P("%4d  %s %s\n", i, uop_name(cached->op[i].kind), arg);
    }
}

/* ------------------------------------------------------------------------------------------
 * Stage 5: the uop interpreter. It runs the cached trace, keeps the values the trace cached in
 * a small register stack, and leaves for the bytecode interpreter when a guard fails or the
 * trace reaches its exit.
 * ---------------------------------------------------------------------------------------- */

struct machine {
    const struct example *e;
    struct value locals[MAX_LOCALS];
    struct value stack[MAX_STACK]; /* the interpreter stack, where spilled values live */
    int sp;
    struct value cache[MAX_CACHE]; /* the cached stack, oldest at cache[0] */
    int depth;
    int uops;
    int exits;
};

static void stack_push(struct machine *m, struct value v)
{
    m->stack[m->sp] = v;
    m->sp++;
}

static struct value stack_pop(struct machine *m)
{
    m->sp--;
    return m->stack[m->sp];
}

static void cache_push(struct machine *m, struct value v)
{
    m->cache[m->depth] = v;
    m->depth++;
}

static struct value cache_top(const struct machine *m)
{
    return m->cache[m->depth - 1];
}

static struct value cache_pop(struct machine *m)
{
    m->depth--;
    return m->cache[m->depth];
}

/* Pops the newest operand: the cache holds the newest values, the interpreter stack the rest. */
static struct value operand_pop(struct machine *m)
{
    if (m->depth > 0) {
        return cache_pop(m);
    }
    return stack_pop(m);
}

static void spill_one(struct machine *m)
{
    int j;
    stack_push(m, m->cache[0]);
    for (j = 0; j + 1 < m->depth; j++) {
        m->cache[j] = m->cache[j + 1];
    }
    m->depth--;
}

static void reload_one(struct machine *m)
{
    int j;
    for (j = m->depth; j > 0; j--) {
        m->cache[j] = m->cache[j - 1];
    }
    m->depth++;
    m->cache[0] = stack_pop(m);
}

static long factorial(long n)
{
    if (n < 2) {
        return 1;
    }
    return n * factorial(n - 1);
}

static struct value do_call(const char *name, const struct value *args, int nargs)
{
    int i;
    if (strcmp(name, "print") == 0) {
        for (i = 0; i < nargs; i++) {
            if (i > 0) {
                printf("\t");
            }
            print_value(&args[i]);
        }
        printf("\n");
        return v_none();
    }
    return v_int(factorial(args[0].i));
}

static void run_bytecode(struct machine *m, int ip);

static void leave_trace(struct machine *m, int target)
{
    m->exits++;
    while (m->depth > 0) {
        spill_one(m);
    }
    run_bytecode(m, target);
}

static double as_double(const struct value *v)
{
    if (v->kind == V_FLOAT) {
        return v->f;
    }
    return (double)v->i;
}

/* Every NB_ operator a program can spell. The raw trace only carries add and multiply. */
static long int_binop(int op, long a, long b)
{
    if (op == NB_ADD) {
        return a + b;
    }
    if (op == NB_MULTIPLY) {
        return a * b;
    }
    return a - b;
}

static double float_binop(int op, double a, double b)
{
    if (op == NB_ADD) {
        return a + b;
    }
    if (op == NB_MULTIPLY) {
        return a * b;
    }
    return a - b;
}

/* A truth test follows a compare in these programs, and a compare pushes an int. */
static int value_truth(const struct value *v)
{
    return v->i != 0;
}

static void run_trace(struct machine *m, const struct trace *t)
{
    int ip = 1; /* _START_EXECUTOR has already run */
    for (;;) {
        const struct uop *o = &t->op[ip];
        m->uops++;
        if (o->kind == U_LOAD_CONST) {
            cache_push(m, o->arg < 0 ? v_int(o->imm) : m->e->consts[o->arg]);
        } else if (o->kind == U_LOAD_FAST) {
            cache_push(m, m->locals[o->arg]);
        } else if (o->kind == U_STORE_FAST) {
            m->locals[o->arg] = cache_pop(m);
        } else if (o->kind == U_LOAD_GLOBAL) {
            cache_push(m, v_call(global_name(o->arg)));
        } else if (o->kind == U_PUSH_NULL) {
            cache_push(m, v_none());
        } else if (o->kind == U_POP_TOP) {
            (void)cache_pop(m);
        } else if (o->kind == U_GUARD_TOS_INT) {
            if (cache_top(m).kind != V_INT) {
                leave_trace(m, o->target);
                return;
            }
        } else if (o->kind == U_GUARD_TYPE_VERSION) {
            if (version_of_value(&m->cache[m->depth - 1]) != cls_version((enum cls)o->arg)) {
                leave_trace(m, o->target);
                return;
            }
        } else if (o->kind == U_GUARD_IS_FALSE_POP) {
            if (!value_truth(&m->cache[m->depth - 1])) {
                leave_trace(m, o->target);
                return;
            }
            (void)cache_pop(m);
        } else if (o->kind == U_COMPARE_OP_INT) {
            struct value right = cache_pop(m);
            struct value left = cache_pop(m);
            cache_push(m, v_int(left.i < right.i));
        } else if (o->kind == U_TO_BOOL) {
            struct value v = cache_pop(m);
            cache_push(m, v_int(value_truth(&v)));
        } else if (o->kind == U_BINARY_OP_ADD_INT) {
            struct value right = cache_pop(m);
            struct value left = cache_pop(m);
            cache_push(m, v_int(left.i + right.i));
        } else if (o->kind == U_BINARY_OP_ADD_FLOAT) {
            struct value right = cache_pop(m);
            struct value left = cache_pop(m);
            cache_push(m, v_float(as_double(&left) + as_double(&right)));
        } else if (o->kind == U_BINARY_OP_MULTIPLY_FLOAT) {
            struct value right = cache_pop(m);
            struct value left = cache_pop(m);
            cache_push(m, v_float(as_double(&left) * as_double(&right)));
        } else if (o->kind == U_CALL) {
            struct value args[MAX_STACK];
            int k;
            struct value callable;
            for (k = 0; k < o->arg; k++) {
                args[o->arg - 1 - k] = operand_pop(m);
            }
            callable = operand_pop(m);
            (void)operand_pop(m); /* the null the compiler pushed below the callable */
            cache_push(m, do_call(callable.s, args, o->arg));
        } else if (o->kind == U_SPILL) {
            spill_one(m);
        } else if (o->kind == U_RELOAD) {
            reload_one(m);
        } else if (o->kind == U_EXIT_TRACE) {
            leave_trace(m, o->target);
            return;
        } else {
            ip = 1; /* _JUMP_TO_TOP */
            continue;
        }
        ip++;
    }
}

static void run_bytecode(struct machine *m, int ip)
{
    while (1) {
        const struct bc *ins = &m->e->bc[ip];
        if (ins->op == B_LOAD_CONST) {
            stack_push(m, m->e->consts[ins->arg]);
            ip++;
        } else if (ins->op == B_LOAD_FAST) {
            stack_push(m, m->locals[ins->arg]);
            ip++;
        } else if (ins->op == B_STORE_FAST) {
            m->locals[ins->arg] = stack_pop(m);
            ip++;
        } else if (ins->op == B_LOAD_GLOBAL) {
            stack_push(m, v_call(global_name(ins->arg)));
            ip++;
        } else if (ins->op == B_PUSH_NULL) {
            stack_push(m, v_none());
            ip++;
        } else if (ins->op == B_POP_TOP) {
            (void)stack_pop(m);
            ip++;
        } else if (ins->op == B_BINARY) {
            struct value right = stack_pop(m);
            struct value left = stack_pop(m);
            long value;
            if (left.kind == V_FLOAT || right.kind == V_FLOAT) {
                stack_push(m, v_float(float_binop(ins->arg, as_double(&left), as_double(&right))));
            } else {
                value = int_binop(ins->arg, left.i, right.i);
                stack_push(m, v_int(value));
            }
            ip++;
        } else if (ins->op == B_COMPARE_LT) {
            struct value right = stack_pop(m);
            struct value left = stack_pop(m);
            stack_push(m, v_int(left.i < right.i));
            ip++;
        } else if (ins->op == B_TO_BOOL) {
            struct value v = stack_pop(m);
            stack_push(m, v_int(value_truth(&v)));
            ip++;
        } else if (ins->op == B_POP_JUMP_IF_FALSE) {
            struct value v = stack_pop(m);
            ip = value_truth(&v) ? ip + 1 : ins->arg;
        } else if (ins->op == B_JUMP) {
            ip = ins->arg;
        } else if (ins->op == B_CALL) {
            struct value args[MAX_STACK];
            int k;
            struct value callable;
            for (k = 0; k < ins->arg; k++) {
                args[ins->arg - 1 - k] = operand_pop(m);
            }
            callable = operand_pop(m);
            (void)operand_pop(m);
            stack_push(m, do_call(callable.s, args, ins->arg));
            ip++;
        } else {
            (void)stack_pop(m);
            return;
        }
    }
}

static void stage_run(const struct example *e, const struct trace *cached, int removed)
{
    struct machine m;
    int i;
    memset(&m, 0, sizeof m);
    m.e = e;
    for (i = 0; i < e->nlocals; i++) {
        m.locals[i] = e->locals[i];
    }
    P("== stage_run ==\n");
    run_trace(&m, cached);
    P("uops traced: %d\n", m.uops);
    P("guards removed: %d\n", removed);
    P("exits taken: %d\n", m.exits);
}

int main(int argc, char **argv)
{
    struct example e;
    struct analysis an;
    struct trace opt;
    struct trace cached;
    int removed = 0;
    if (argc < 2 || !build_example(argv[1], &e)) {
        fprintf(stderr, "usage: ./a.out <example> [code.bin]\n");
        return 2;
    }
    stage_uops(&e);
    analyze(&e, &an);
    stage_facts(&e, &an);
    stage_optimize(&e, &an, &opt, &removed);
    stage_stack(&e, &opt, &cached);
    stage_run(&e, &cached, removed);
    return 0;
}
