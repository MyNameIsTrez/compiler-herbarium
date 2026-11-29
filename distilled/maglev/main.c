/*
 * maglev: a cut-down version of V8's Maglev, the mid-tier optimizing JIT.
 *
 * Maglev compiles a function the first time it is hot, from the bytecode and the type feedback
 * the interpreter left behind. One forward walk over the bytecode builds an SSA graph: loop
 * headers get their phis before the body is walked, and the back edge fills them in later.
 * A binary operation whose feedback says its inputs were Smis becomes a direct int32 node
 * behind a check, and the check carries a deopt frame: the interpreter registers and the
 * bytecode offset to resume at when the value is not what the feedback promised. A single
 * forward register allocation walk then assigns four registers, spilling the value whose next
 * use is furthest away. This entry builds that graph, allocates registers and interprets the
 * result, deopting back into the bytecode interpreter when a check fails.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    MAXK = 32,
    MAXINSN = 256,
    MAXREG = 16,
    MAXBLK = 64,
    MAXFN = 8,
    MAXNODE = 1024,
    MAXSTR = 64,
    NREG = 4
};

enum { T_SMI = 1, T_DOUBLE = 2, T_STRING = 4, T_NIL = 8, T_BOOL = 16, T_FUNC = 32 };

typedef struct {
    int type;
    int32_t i;
    double d;
    int idx;
} Value;

enum {
    OP_LOADK,
    OP_MOVE,
    OP_ADD,
    OP_SUB,
    OP_MUL,
    OP_LT,
    OP_CONCAT,
    OP_JMP,
    OP_JMPIFNOT,
    OP_CALL,
    OP_RETURN,
    OP_PRINT,
    OP_HALT
};

typedef struct {
    int op;
    int a;
    int b;
    int c;
    int fb;
} Insn;

typedef struct {
    const char *name;
    int nreg;
    int nparam;
    int ninsn;
    int nk;
    Insn code[MAXINSN];
    Value k[MAXK];
} Func;

static Func funcs[MAXFN];
static int nfuncs;
static Func *cf;

static char strtab[MAXSTR][MAXSTR];
static int nstr;

static Value v_smi(int32_t i)
{
    Value v;

    v.type = T_SMI;
    v.i = i;
    v.d = 0.0;
    v.idx = 0;
    return v;
}

static Value v_double(double d)
{
    Value v;

    v.type = T_DOUBLE;
    v.i = 0;
    v.d = d;
    v.idx = 0;
    return v;
}

static Value v_string(const char *s)
{
    Value v;
    int i;

    for (i = 0; i < nstr; i++) {
        if (strcmp(strtab[i], s) == 0) {
            break;
        }
    }
    if (i == nstr) {
        snprintf(strtab[nstr], MAXSTR, "%s", s);
        nstr++;
    }
    v.type = T_STRING;
    v.i = 0;
    v.d = 0.0;
    v.idx = i;
    return v;
}

static Value v_func(int fn)
{
    Value v;

    v.type = T_FUNC;
    v.i = 0;
    v.d = 0.0;
    v.idx = fn;
    return v;
}

static void fbegin(const char *name, int nreg, int nparam)
{
    cf = &funcs[nfuncs];
    nfuncs++;
    cf->name = name;
    cf->nreg = nreg;
    cf->nparam = nparam;
    cf->ninsn = 0;
    cf->nk = 0;
}

static int kadd(Value v)
{
    int i;

    i = cf->nk;
    cf->k[i] = v;
    cf->nk++;
    return i;
}

static void emit(int op, int a, int b, int c, int fb)
{
    Insn *in;

    in = &cf->code[cf->ninsn];
    cf->ninsn++;
    in->op = op;
    in->a = a;
    in->b = b;
    in->c = c;
    in->fb = fb;
}

static void build_arithmetic(void)
{
    int k2, k3, k4, k6;

    fbegin("main", 4, 0);
    k2 = kadd(v_smi(2));
    k3 = kadd(v_smi(3));
    k4 = kadd(v_smi(4));
    k6 = kadd(v_smi(6));
    emit(OP_LOADK, 0, k2, 0, 0);
    emit(OP_LOADK, 1, k3, 0, 0);
    emit(OP_ADD, 2, 0, 1, T_SMI);
    emit(OP_LOADK, 3, k4, 0, 0);
    emit(OP_MUL, 2, 2, 3, T_SMI);
    emit(OP_LOADK, 3, k6, 0, 0);
    emit(OP_SUB, 2, 2, 3, T_SMI);
    emit(OP_PRINT, 2, 0, 0, 0);
    emit(OP_HALT, 0, 0, 0, 0);
}

static void build_branch(void)
{
    int k3, k5;

    fbegin("main", 4, 0);
    k3 = kadd(v_smi(3));
    k5 = kadd(v_smi(5));
    emit(OP_LOADK, 0, k3, 0, 0);
    emit(OP_LOADK, 1, k5, 0, 0);
    emit(OP_LT, 3, 0, 1, 0);
    emit(OP_JMPIFNOT, 3, 6, 0, 0);
    emit(OP_MOVE, 2, 1, 0, 0);
    emit(OP_JMP, 0, 7, 0, 0);
    emit(OP_MOVE, 2, 0, 0, 0);
    emit(OP_PRINT, 2, 0, 0, 0);
    emit(OP_HALT, 0, 0, 0, 0);
}

static void build_call(void)
{
    int kfact, k2, k1, k5;

    fbegin("main", 3, 0);
    kfact = kadd(v_func(1));
    k5 = kadd(v_smi(5));
    emit(OP_LOADK, 0, kfact, 0, 0);
    emit(OP_LOADK, 1, k5, 0, 0);
    emit(OP_CALL, 2, 0, 1, 1);
    emit(OP_PRINT, 2, 0, 0, 0);
    emit(OP_HALT, 0, 0, 0, 0);

    fbegin("fact", 4, 1);
    k2 = kadd(v_smi(2));
    k1 = kadd(v_smi(1));
    kfact = kadd(v_func(1));
    emit(OP_LOADK, 1, k2, 0, 0);
    emit(OP_LT, 2, 0, 1, 0);
    emit(OP_JMPIFNOT, 2, 5, 0, 0);
    emit(OP_LOADK, 1, k1, 0, 0);
    emit(OP_RETURN, 1, 0, 0, 0);
    emit(OP_LOADK, 1, k1, 0, 0);
    emit(OP_SUB, 2, 0, 1, T_SMI);
    emit(OP_LOADK, 1, kfact, 0, 0);
    emit(OP_CALL, 3, 1, 2, 1);
    emit(OP_MUL, 2, 0, 3, T_SMI);
    emit(OP_RETURN, 2, 0, 0, 0);
}

static void build_feedback(void)
{
    int kcat, kcalc, k1, k2, k7, kd15, kd35, kd25, kd10, kab, kab2, kcd;

    fbegin("main", 13, 0);
    kcat = kadd(v_func(1));
    kcalc = kadd(v_func(2));
    k1 = kadd(v_smi(1));
    k2 = kadd(v_smi(2));
    k7 = kadd(v_smi(7));
    kd15 = kadd(v_double(1.5));
    kd35 = kadd(v_double(3.5));
    kd25 = kadd(v_double(2.5));
    kd10 = kadd(v_double(1.0));
    kab = kadd(v_string("ab"));
    kab2 = kadd(v_string("ab"));
    kcd = kadd(v_string("cd"));
    emit(OP_LOADK, 0, k1, 0, 0);
    emit(OP_LOADK, 1, k2, 0, 0);
    emit(OP_LT, 2, 0, 1, 0);
    emit(OP_JMPIFNOT, 2, 5, 0, 0);
    emit(OP_LOADK, 3, k7, 0, 0);
    emit(OP_PRINT, 3, 0, 0, 0);
    emit(OP_LOADK, 8, kcat, 0, 0);
    emit(OP_LOADK, 9, kcd, 0, 0);
    emit(OP_LOADK, 10, kcd, 0, 0);
    emit(OP_CALL, 11, 8, 9, 1);
    emit(OP_PRINT, 11, 0, 0, 0);
    emit(OP_LOADK, 8, kcat, 0, 0);
    emit(OP_LOADK, 9, kab, 0, 0);
    emit(OP_LOADK, 10, kd15, 0, 0);
    emit(OP_CALL, 11, 8, 9, 1);
    emit(OP_PRINT, 11, 0, 0, 0);
    emit(OP_LOADK, 0, k1, 0, 0);
    emit(OP_LOADK, 1, k2, 0, 0);
    emit(OP_LOADK, 2, kd15, 0, 0);
    emit(OP_LOADK, 3, kd35, 0, 0);
    emit(OP_LOADK, 4, kab, 0, 0);
    emit(OP_LOADK, 5, kab2, 0, 0);
    emit(OP_CONCAT, 6, 4, 5, 0);
    emit(OP_PRINT, 6, 0, 0, 0);
    emit(OP_SUB, 6, 0, 1, 0);
    emit(OP_PRINT, 6, 0, 0, 0);
    emit(OP_MUL, 6, 0, 1, 0);
    emit(OP_PRINT, 6, 0, 0, 0);
    emit(OP_ADD, 6, 2, 3, T_SMI);
    emit(OP_PRINT, 6, 0, 0, 0);
    emit(OP_MOVE, 6, 6, 0, 0);
    emit(OP_SUB, 6, 6, 0, 0);
    emit(OP_PRINT, 6, 0, 0, 0);
    emit(OP_MUL, 6, 0, 1, 0);
    emit(OP_PRINT, 6, 0, 0, 0);
    emit(OP_ADD, 6, 0, 1, 0);
    emit(OP_PRINT, 6, 0, 0, 0);
    emit(OP_SUB, 6, 1, 0, 0);
    emit(OP_PRINT, 6, 0, 0, 0);
    emit(OP_ADD, 6, 0, 2, 0);
    emit(OP_PRINT, 6, 0, 0, 0);
    emit(OP_SUB, 6, 0, 2, 0);
    emit(OP_PRINT, 6, 0, 0, 0);
    emit(OP_MUL, 6, 0, 2, 0);
    emit(OP_PRINT, 6, 0, 0, 0);
    emit(OP_LT, 7, 0, 1, 0);
    emit(OP_JMPIFNOT, 7, 49, 0, 0);
    emit(OP_PRINT, 0, 0, 0, 0);
    emit(OP_JMP, 0, 50, 0, 0);
    emit(OP_PRINT, 1, 0, 0, 0);
    emit(OP_LT, 7, 1, 0, 0);
    emit(OP_JMPIFNOT, 7, 54, 0, 0);
    emit(OP_PRINT, 0, 0, 0, 0);
    emit(OP_PRINT, 1, 0, 0, 0);
    emit(OP_LOADK, 8, kcat, 0, 0);
    emit(OP_LOADK, 9, kd15, 0, 0);
    emit(OP_LOADK, 10, kab, 0, 0);
    emit(OP_CALL, 11, 8, 9, 1);
    emit(OP_PRINT, 11, 0, 0, 0);
    emit(OP_LOADK, 8, kcalc, 0, 0);
    emit(OP_LOADK, 9, kd15, 0, 0);
    emit(OP_CALL, 11, 8, 9, 2);
    emit(OP_PRINT, 11, 0, 0, 0);
    emit(OP_PRINT, 12, 0, 0, 0);
    emit(OP_HALT, 0, 0, 0, 0);

    fbegin("cat", 3, 2);
    emit(OP_CONCAT, 2, 0, 1, T_STRING);
    emit(OP_RETURN, 2, 0, 0, 0);

    fbegin("calc", 4, 1);
    kd25 = kadd(v_double(2.5));
    kd10 = kadd(v_double(1.0));
    k2 = kadd(v_smi(2));
    emit(OP_LOADK, 1, kd25, 0, 0);
    emit(OP_ADD, 2, 0, 1, T_SMI);
    emit(OP_LOADK, 3, kd10, 0, 0);
    emit(OP_SUB, 2, 2, 3, 0);
    emit(OP_LOADK, 3, k2, 0, 0);
    emit(OP_MUL, 2, 2, 3, 0);
    emit(OP_RETURN, 2, 0, 0, 0);
}

static void build_hello(void)
{
    int k;

    fbegin("main", 1, 0);
    k = kadd(v_string("Hello, world!"));
    emit(OP_LOADK, 0, k, 0, 0);
    emit(OP_PRINT, 0, 0, 0, 0);
    emit(OP_HALT, 0, 0, 0, 0);
}

static void build_loop(void)
{
    int k0, k1, k11;

    fbegin("main", 5, 0);
    k0 = kadd(v_smi(0));
    k1 = kadd(v_smi(1));
    k11 = kadd(v_smi(11));
    emit(OP_LOADK, 0, k0, 0, 0);
    emit(OP_LOADK, 1, k1, 0, 0);
    emit(OP_LOADK, 2, k11, 0, 0);
    emit(OP_LOADK, 4, k1, 0, 0);
    emit(OP_LT, 3, 1, 2, 0);
    emit(OP_JMPIFNOT, 3, 9, 0, 0);
    emit(OP_ADD, 0, 0, 1, T_SMI);
    emit(OP_ADD, 1, 1, 4, T_SMI);
    emit(OP_JMP, 0, 4, 0, 0);
    emit(OP_PRINT, 0, 0, 0, 0);
    emit(OP_HALT, 0, 0, 0, 0);
}

static void build_philoop(void)
{
    int kid, k1, k2, k3, k4, k0;

    fbegin("main", 10, 0);
    kid = kadd(v_func(1));
    k1 = kadd(v_smi(1));
    k2 = kadd(v_smi(2));
    k3 = kadd(v_smi(3));
    k4 = kadd(v_smi(4));
    k0 = kadd(v_smi(0));
    emit(OP_LOADK, 8, kid, 0, 0);
    emit(OP_LOADK, 9, k1, 0, 0);
    emit(OP_CALL, 0, 8, 9, 1);
    emit(OP_LOADK, 1, k2, 0, 0);
    emit(OP_LOADK, 2, k3, 0, 0);
    emit(OP_LOADK, 3, k4, 0, 0);
    emit(OP_LOADK, 4, k0, 0, 0);
    emit(OP_LOADK, 5, k1, 0, 0);
    emit(OP_LOADK, 6, k4, 0, 0);
    emit(OP_LT, 7, 4, 6, 0);
    emit(OP_JMPIFNOT, 7, 17, 0, 0);
    emit(OP_ADD, 0, 0, 1, T_SMI);
    emit(OP_ADD, 1, 1, 2, T_SMI);
    emit(OP_ADD, 2, 2, 3, T_SMI);
    emit(OP_ADD, 3, 3, 5, T_SMI);
    emit(OP_ADD, 4, 4, 5, 0);
    emit(OP_JMP, 0, 9, 0, 0);
    emit(OP_PRINT, 0, 0, 0, 0);
    emit(OP_PRINT, 1, 0, 0, 0);
    emit(OP_PRINT, 2, 0, 0, 0);
    emit(OP_PRINT, 3, 0, 0, 0);
    emit(OP_HALT, 0, 0, 0, 0);

    fbegin("id", 1, 1);
    emit(OP_RETURN, 0, 0, 0, 0);
}

static void build_liveguard(void)
{
    int k0, k1, k2, k3, k4, k5, k6, k7, k8, k9, k10, khalf;

    fbegin("main", 16, 0);
    k1 = kadd(v_smi(1));
    k2 = kadd(v_smi(2));
    k3 = kadd(v_smi(3));
    k4 = kadd(v_smi(4));
    k5 = kadd(v_smi(5));
    k6 = kadd(v_smi(6));
    k7 = kadd(v_smi(7));
    k8 = kadd(v_smi(8));
    k9 = kadd(v_smi(9));
    k10 = kadd(v_smi(10));
    k0 = kadd(v_smi(0));
    khalf = kadd(v_double(1.5));
    emit(OP_LOADK, 0, k1, 0, 0);
    emit(OP_LOADK, 1, k2, 0, 0);
    emit(OP_LOADK, 2, k3, 0, 0);
    emit(OP_LOADK, 3, k4, 0, 0);
    emit(OP_LOADK, 4, k5, 0, 0);
    emit(OP_LOADK, 5, k6, 0, 0);
    emit(OP_LOADK, 6, k7, 0, 0);
    emit(OP_LOADK, 7, k8, 0, 0);
    emit(OP_LOADK, 8, k9, 0, 0);
    emit(OP_LOADK, 9, k10, 0, 0);
    emit(OP_LOADK, 10, k0, 0, 0);
    emit(OP_LOADK, 11, k6, 0, 0);
    emit(OP_LOADK, 13, k1, 0, 0);
    emit(OP_LOADK, 14, k4, 0, 0);
    emit(OP_LOADK, 15, khalf, 0, 0);
    emit(OP_LT, 12, 10, 11, 0);
    emit(OP_JMPIFNOT, 12, 34, 0, 0);
    emit(OP_ADD, 0, 0, 1, T_SMI);
    emit(OP_ADD, 1, 1, 2, T_SMI);
    emit(OP_ADD, 2, 2, 3, T_SMI);
    emit(OP_ADD, 3, 3, 4, T_SMI);
    emit(OP_ADD, 4, 4, 5, T_SMI);
    emit(OP_ADD, 5, 5, 6, T_SMI);
    emit(OP_ADD, 6, 6, 7, T_SMI);
    emit(OP_ADD, 7, 7, 8, T_SMI);
    emit(OP_ADD, 9, 9, 13, T_SMI);
    emit(OP_LT, 12, 10, 14, 0);
    emit(OP_JMPIFNOT, 12, 30, 0, 0);
    emit(OP_ADD, 0, 0, 10, T_SMI);
    emit(OP_JMP, 0, 31, 0, 0);
    emit(OP_ADD, 9, 15, 9, 0);
    emit(OP_ADD, 8, 9, 8, T_SMI);
    emit(OP_ADD, 10, 10, 13, T_SMI);
    emit(OP_JMP, 0, 15, 0, 0);
    emit(OP_PRINT, 0, 0, 0, 0);
    emit(OP_PRINT, 1, 0, 0, 0);
    emit(OP_PRINT, 2, 0, 0, 0);
    emit(OP_PRINT, 3, 0, 0, 0);
    emit(OP_PRINT, 4, 0, 0, 0);
    emit(OP_PRINT, 5, 0, 0, 0);
    emit(OP_PRINT, 6, 0, 0, 0);
    emit(OP_PRINT, 7, 0, 0, 0);
    emit(OP_PRINT, 8, 0, 0, 0);
    emit(OP_PRINT, 9, 0, 0, 0);
    emit(OP_PRINT, 10, 0, 0, 0);
    emit(OP_HALT, 0, 0, 0, 0);
}

typedef struct {
    const char *name;
    void (*build)(void);
} Example;

static const Example examples[] = {
    {"arithmetic", build_arithmetic},
    {"branch", build_branch},
    {"call", build_call},
    {"feedback", build_feedback},
    {"hello", build_hello},
    {"liveguard", build_liveguard},
    {"loop", build_loop},
    {"philoop", build_philoop}
};

static int find_example(const char *name)
{
    size_t i;

    for (i = 0; i < sizeof(examples) / sizeof(examples[0]); i++) {
        if (strcmp(examples[i].name, name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

/* ---------------------------------------------------------------- blocks and the prepass */

typedef struct {
    int lo;
    int hi;
    int leader;
    int nprev;
    int prev[2];
    int is_loop;
    int assigned[MAXREG];
} Block;

static struct {
    Func *f;
    int nblk;
    Block blk[MAXBLK];
    int pcblk[MAXINSN];
} cfg;

static void add_prev(int b, int p)
{
    Block *bl;

    bl = &cfg.blk[b];
    bl->prev[bl->nprev] = p;
    bl->nprev++;
}

static int insn_writes(int op)
{
    switch (op) {
    case OP_LOADK:
    case OP_MOVE:
    case OP_ADD:
    case OP_SUB:
    case OP_MUL:
    case OP_LT:
    case OP_CONCAT:
    case OP_CALL:
        return 1;
    default:
        return 0;
    }
}

static void cfg_build(Func *f)
{
    int leader[MAXINSN];
    int i, b, k, r;
    Insn *in;
    Block *bl;

    cfg.f = f;
    cfg.nblk = 0;
    for (i = 0; i < f->ninsn; i++) {
        leader[i] = 0;
    }
    leader[0] = 1;
    for (i = 0; i < f->ninsn; i++) {
        in = &f->code[i];
        if (in->op == OP_JMP || in->op == OP_JMPIFNOT) {
            leader[in->b] = 1;
        }
        if ((in->op == OP_JMP || in->op == OP_JMPIFNOT || in->op == OP_RETURN ||
             in->op == OP_HALT) && i + 1 < f->ninsn) {
            leader[i + 1] = 1;
        }
    }
    for (i = 0; i < f->ninsn; i++) {
        if (!leader[i]) {
            continue;
        }
        if (cfg.nblk > 0) {
            cfg.blk[cfg.nblk - 1].hi = i;
        }
        bl = &cfg.blk[cfg.nblk];
        cfg.nblk++;
        bl->lo = i;
        bl->hi = f->ninsn;
        bl->leader = i;
        bl->nprev = 0;
        bl->is_loop = 0;
        for (r = 0; r < MAXREG; r++) {
            bl->assigned[r] = 0;
        }
    }
    for (b = 0; b < cfg.nblk; b++) {
        for (i = cfg.blk[b].lo; i < cfg.blk[b].hi; i++) {
            cfg.pcblk[i] = b;
        }
    }
    for (b = 0; b < cfg.nblk; b++) {
        bl = &cfg.blk[b];
        in = &f->code[bl->hi - 1];
        if (in->op == OP_JMP) {
            add_prev(cfg.pcblk[in->b], b);
        }
        if (in->op == OP_JMPIFNOT) {
            add_prev(cfg.pcblk[in->b], b);
        }
        if (in->op != OP_JMP && in->op != OP_RETURN && in->op != OP_HALT) {
            add_prev(b + 1, b);
        }
    }
    for (b = 0; b < cfg.nblk; b++) {
        bl = &cfg.blk[b];
        in = &f->code[bl->hi - 1];
        if (in->op != OP_JMP && in->op != OP_JMPIFNOT) {
            continue;
        }
        k = cfg.pcblk[in->b];
        if (k >= b) {
            continue;
        }
        cfg.blk[k].is_loop = 1;
        for (r = 0; r < MAXREG; r++) {
            cfg.blk[k].assigned[r] = 0;
        }
        for (i = k + 1; i <= b; i++) {
            int pc;

            for (pc = cfg.blk[i].lo; pc < cfg.blk[i].hi; pc++) {
                Insn *it;

                it = &f->code[pc];
                if (insn_writes(it->op)) {
                    cfg.blk[k].assigned[it->a] = 1;
                }
            }
        }
    }
}

static void type_name(int t, char *buf)
{
    static const char *names[] = {"smi", "double", "string", "nil", "bool", "func"};
    int bit, first;

    if (t == 0) {
        strcpy(buf, "unknown");
        return;
    }
    buf[0] = '\0';
    first = 1;
    for (bit = 0; bit < 6; bit++) {
        if (t & (1 << bit)) {
            if (!first) {
                strcat(buf, "|");
            }
            strcat(buf, names[bit]);
            first = 0;
        }
    }
}

static void wanted_text(int check_type, int fn, char *buf)
{
    char tbuf[64];

    if (check_type == T_FUNC) {
        snprintf(buf, 96, "func %s", funcs[fn].name);
    } else {
        type_name(check_type, tbuf);
        snprintf(buf, 96, "%s", tbuf);
    }
}

static void const_text(Value v, char *buf)
{
    char tmp[64];

    if (v.type == T_STRING) {
        snprintf(buf, 96, "\"%s\"", strtab[v.idx]);
    } else if (v.type == T_FUNC) {
        strcpy(buf, "func ");
        strcat(buf, funcs[v.idx].name);
    } else if (v.type == T_SMI) {
        snprintf(buf, 96, "%d", v.i);
    } else if (v.type == T_DOUBLE) {
        snprintf(tmp, sizeof tmp, "%.14g", v.d);
        snprintf(buf, 96, "%s", tmp);
    } else {
        snprintf(buf, 96, "nil");
    }
}

static void print_insn(const Func *f, int pc)
{
    const Insn *in;
    char buf[96];

    in = &f->code[pc];
    fprintf(stderr, "    %3d: ", pc);
    switch (in->op) { /* GCOVR_EXCL_BR_LINE: the opcode is always one the builder emits */
    case OP_LOADK:
        const_text(f->k[in->b], buf);
        fprintf(stderr, "loadk   r%d, %s\n", in->a, buf);
        break;
    case OP_MOVE:
        fprintf(stderr, "move    r%d, r%d\n", in->a, in->b);
        break;
    case OP_ADD:
        fprintf(stderr, "add     r%d, r%d, r%d\n", in->a, in->b, in->c);
        break;
    case OP_SUB:
        fprintf(stderr, "sub     r%d, r%d, r%d\n", in->a, in->b, in->c);
        break;
    case OP_MUL:
        fprintf(stderr, "mul     r%d, r%d, r%d\n", in->a, in->b, in->c);
        break;
    case OP_LT:
        fprintf(stderr, "lt      r%d, r%d, r%d\n", in->a, in->b, in->c);
        break;
    case OP_CONCAT:
        fprintf(stderr, "concat  r%d, r%d, r%d\n", in->a, in->b, in->c);
        break;
    case OP_JMP:
        fprintf(stderr, "jmp     %d\n", in->b);
        break;
    case OP_JMPIFNOT:
        fprintf(stderr, "jmpifnot r%d, %d\n", in->a, in->b);
        break;
    case OP_CALL:
        fprintf(stderr, "call    r%d, %s(r%d", in->a, funcs[in->fb].name, in->c);
        if (funcs[in->fb].nparam == 2) {
            fprintf(stderr, ", r%d", in->c + 1);
        }
        fprintf(stderr, ")\n");
        break;
    case OP_RETURN:
        fprintf(stderr, "return  r%d\n", in->a);
        break;
    case OP_PRINT:
        fprintf(stderr, "print   r%d\n", in->a);
        break;
    case OP_HALT:
        fprintf(stderr, "halt\n");
        break;
    }
}

void stage_bytecode(void);
void stage_bytecode(void)
{
    int fi, b, pc, r;
    Func *f;
    char buf[96];

    for (fi = 0; fi < nfuncs; fi++) {
        f = &funcs[fi];
        cfg_build(f);
        fprintf(stderr, "FUNCTION %s: %d registers, %d instructions, %d constants\n",
                f->name, f->nreg, f->ninsn, f->nk);
        for (b = 0; b < cfg.nblk; b++) {
            fprintf(stderr, "  block %d: pc %d..%d, %d predecessor(s)%s\n", b, cfg.blk[b].lo,
                    cfg.blk[b].hi - 1, cfg.blk[b].nprev,
                    cfg.blk[b].is_loop ? ", loop header" : "");
        }
        for (pc = 0; pc < f->ninsn; pc++) {
            print_insn(f, pc);
        }
        fprintf(stderr, "  feedback slots:\n");
        for (pc = 0; pc < f->ninsn; pc++) {
            const Insn *in;

            in = &f->code[pc];
            if (in->op == OP_CALL) {
                fprintf(stderr, "    pc %d: call -> %s\n", pc, funcs[in->fb].name);
            } else if ((in->op == OP_ADD || in->op == OP_SUB || in->op == OP_MUL ||
                        in->op == OP_CONCAT) && in->fb != 0) {
                type_name(in->fb, buf);
                fprintf(stderr, "    pc %d: %s -> %s\n", pc,
                        in->op == OP_CONCAT ? "concat" : "binary", buf);
            }
        }
        fprintf(stderr, "  branch targets:\n");
        for (pc = 0; pc < f->ninsn; pc++) {
            const Insn *in;

            in = &f->code[pc];
            if (in->op == OP_JMP || in->op == OP_JMPIFNOT) {
                fprintf(stderr, "    pc %d -> pc %d (block %d)\n", pc, in->b, cfg.pcblk[in->b]);
            }
        }
        fprintf(stderr, "  loop headers:\n");
        for (b = 0; b < cfg.nblk; b++) {
            if (!cfg.blk[b].is_loop) {
                continue;
            }
            fprintf(stderr, "    block %d at pc %d: phis for", b, cfg.blk[b].leader);
            for (r = 0; r < f->nreg; r++) {
                if (cfg.blk[b].assigned[r]) {
                    fprintf(stderr, " r%d", r);
                }
            }
            fprintf(stderr, "\n");
        }
    }
}

/* ---------------------------------------------------------------- SSA construction */

enum {
    N_PARAM,
    N_CONST,
    N_MOVE,
    N_ADD,
    N_SUB,
    N_MUL,
    N_LT,
    N_CONCAT,
    N_CHECK,
    N_CALL,
    N_PRINT,
    N_RETURN,
    N_HALT,
    N_JMP,
    N_JMPIFNOT,
    N_PHI
};

typedef struct {
    int op;
    int a;
    int b;
    int c;
    int blk;
    int pc;
    int type;
    int spec;
    int check_type;
    int fn;
    int reg;
    int phi[2];
    int target;
    int deopt_pc;
    int ndeopt;
    int deopt[MAXREG];
    Value val;
} Node;

static Node nodes[MAXNODE];
static int nnodes;
static int blk_n0[MAXBLK];
static int blk_n1[MAXBLK];
static int out_frame[MAXBLK][MAXREG];
static int ssa_blk;
static int ssa_iters;

static int new_node(int op)
{
    Node *nd;
    int i;

    nd = &nodes[nnodes];
    nnodes++;
    nd->op = op;
    nd->a = -1;
    nd->b = -1;
    nd->c = -1;
    nd->blk = ssa_blk;
    nd->pc = -1;
    nd->type = 0;
    nd->spec = 0;
    nd->check_type = 0;
    nd->fn = -1;
    nd->reg = -1;
    nd->phi[0] = -1;
    nd->phi[1] = -1;
    nd->target = -1;
    nd->deopt_pc = -1;
    nd->ndeopt = 0;
    for (i = 0; i < MAXREG; i++) {
        nd->deopt[i] = -1;
    }
    nd->val.type = T_NIL;
    nd->val.i = 0;
    nd->val.d = 0.0;
    nd->val.idx = 0;
    return nnodes - 1;
}

static int type_of(int id)
{
    return nodes[id].type;
}

static int nil_node(void)
{
    int id;

    id = new_node(N_CONST);
    nodes[id].val.type = T_NIL;
    nodes[id].type = T_NIL;
    return id;
}

static int keep(int id)
{
    if (id < 0) {
        return nil_node();
    }
    return id;
}

static int union_type(int a, int b)
{
    return type_of(a) | type_of(b);
}

static void add_check(int pc, int a, int b, int check_type, int fn, const int *frame)
{
    Node *nd;
    int id, r;

    id = new_node(N_CHECK);
    nd = &nodes[id];
    nd->a = a;
    nd->b = b;
    nd->check_type = check_type;
    nd->fn = fn;
    nd->deopt_pc = pc;
    nd->ndeopt = cfg.f->nreg;
    for (r = 0; r < cfg.f->nreg; r++) {
        nd->deopt[r] = frame[r];
    }
}

static void lower_block(int b)
{
    int frame[MAXREG];
    int r, pc, id, x, y;
    Block *bl;
    Insn *in;
    Func *f;

    f = cfg.f;
    bl = &cfg.blk[b];
    ssa_blk = b;
    blk_n0[b] = nnodes;
    for (r = 0; r < MAXREG; r++) {
        frame[r] = -1;
    }
    if (b == 0) {
        for (r = 0; r < f->nparam; r++) {
            id = new_node(N_PARAM);
            nodes[id].reg = r;
            frame[r] = id;
        }
    } else if (bl->nprev == 1) {
        for (r = 0; r < MAXREG; r++) {
            frame[r] = out_frame[bl->prev[0]][r];
        }
    } else {
        int p0, p1, v0, v1;

        p0 = bl->prev[0];
        p1 = bl->prev[1];
        for (r = 0; r < f->nreg; r++) {
            if (bl->is_loop) {
                if (!bl->assigned[r]) {
                    frame[r] = out_frame[p0][r];
                    continue;
                }
                id = new_node(N_PHI);
                nodes[id].reg = r;
                nodes[id].phi[0] = keep(out_frame[p0][r]);
                nodes[id].phi[1] = -1;
                frame[r] = id;
                continue;
            }
            v0 = out_frame[p0][r];
            v1 = out_frame[p1][r];
            if (v0 == v1) {
                frame[r] = v0;
                continue;
            }
            id = new_node(N_PHI);
            nodes[id].reg = r;
            nodes[id].phi[0] = keep(v0);
            nodes[id].phi[1] = keep(v1);
            frame[r] = id;
        }
    }
    for (pc = bl->lo; pc < bl->hi; pc++) {
        in = &f->code[pc];
        switch (in->op) { /* GCOVR_EXCL_BR_LINE: the opcode is always one the builder emits */
        case OP_LOADK:
            id = new_node(N_CONST);
            nodes[id].val = f->k[in->b];
            nodes[id].type = nodes[id].val.type;
            frame[in->a] = id;
            break;
        case OP_MOVE:
            id = new_node(N_MOVE);
            nodes[id].a = keep(frame[in->b]);
            frame[in->a] = id;
            break;
        case OP_ADD:
        case OP_SUB:
        case OP_MUL:
            x = keep(frame[in->b]);
            y = keep(frame[in->c]);
            if (in->fb == T_SMI) {
                add_check(pc, x, y, T_SMI, -1, frame);
            }
            if (in->op == OP_ADD) {
                id = new_node(N_ADD);
            } else if (in->op == OP_SUB) {
                id = new_node(N_SUB);
            } else {
                id = new_node(N_MUL);
            }
            nodes[id].a = x;
            nodes[id].b = y;
            nodes[id].spec = in->fb == T_SMI;
            frame[in->a] = id;
            break;
        case OP_CONCAT:
            x = keep(frame[in->b]);
            y = keep(frame[in->c]);
            if (in->fb == T_STRING) {
                add_check(pc, x, y, T_STRING, -1, frame);
            }
            id = new_node(N_CONCAT);
            nodes[id].a = x;
            nodes[id].b = y;
            nodes[id].spec = in->fb == T_STRING;
            frame[in->a] = id;
            break;
        case OP_LT:
            id = new_node(N_LT);
            nodes[id].a = keep(frame[in->b]);
            nodes[id].b = keep(frame[in->c]);
            frame[in->a] = id;
            break;
        case OP_JMP:
            id = new_node(N_JMP);
            nodes[id].target = cfg.pcblk[in->b];
            break;
        case OP_JMPIFNOT:
            id = new_node(N_JMPIFNOT);
            nodes[id].a = keep(frame[in->a]);
            nodes[id].target = cfg.pcblk[in->b];
            break;
        case OP_CALL:
            x = keep(frame[in->b]);
            add_check(pc, x, -1, T_FUNC, in->fb, frame);
            id = new_node(N_CALL);
            nodes[id].a = x;
            nodes[id].b = keep(frame[in->c]);
            nodes[id].fn = in->fb;
            if (funcs[in->fb].nparam == 2) {
                nodes[id].c = keep(frame[in->c + 1]);
            }
            frame[in->a] = id;
            break;
        case OP_RETURN:
            id = new_node(N_RETURN);
            nodes[id].a = keep(frame[in->a]);
            break;
        case OP_PRINT:
            id = new_node(N_PRINT);
            nodes[id].a = keep(frame[in->a]);
            break;
        case OP_HALT:
            new_node(N_HALT);
            break;
        }
    }
    for (r = 0; r < MAXREG; r++) {
        out_frame[b][r] = frame[r];
    }
    in = &f->code[bl->hi - 1];
    if (in->op == OP_JMP || in->op == OP_JMPIFNOT) {
        int t;

        t = cfg.pcblk[in->b];
        if (t <= b) {
            for (id = blk_n0[t]; id < blk_n1[t]; id++) {
                if (nodes[id].op == N_PHI) {
                    nodes[id].phi[1] = keep(out_frame[b][nodes[id].reg]);
                }
            }
        }
    }
    blk_n1[b] = nnodes;
}

static int node_result_type(int id)
{
    Node *nd;

    nd = &nodes[id];
    switch (nd->op) {
    case N_CONST:
        return nd->val.type;
    case N_MOVE:
        return type_of(nd->a);
    case N_ADD:
    case N_SUB:
    case N_MUL:
        if (nd->spec) {
            return T_SMI;
        }
        return 0;
    case N_LT:
        return T_BOOL;
    case N_CONCAT:
        return T_STRING;
    case N_PHI:
        return union_type(nd->phi[0], nd->phi[1]);
    default:
        return 0;
    }
}

static void ssa_build(Func *f)
{
    int b, id, changed, iters;

    nnodes = 0;
    cfg_build(f);
    for (b = 0; b < cfg.nblk; b++) {
        lower_block(b);
    }
    iters = 0;
    for (;;) {
        changed = 0;
        for (id = 0; id < nnodes; id++) {
            int t;

            t = node_result_type(id);
            if (t != nodes[id].type) {
                nodes[id].type = t;
                changed = 1;
            }
        }
        iters++;
        if (!changed) {
            break;
        }
    }
    ssa_iters = iters;
}

static void print_frame(const Node *nd, int nreg)
{
    int r;

    fprintf(stderr, "frame [");
    for (r = 0; r < nreg; r++) {
        if (r > 0) {
            fprintf(stderr, ", ");
        }
        if (nd->deopt[r] < 0) {
            fprintf(stderr, "r%d=-", r);
        } else {
            fprintf(stderr, "r%d=v%d", r, nd->deopt[r]);
        }
    }
    fprintf(stderr, "]");
}

static void print_node(const Node *nd, int id)
{
    char tbuf[64];
    char cbuf[96];

    switch (nd->op) { /* GCOVR_EXCL_BR_LINE: the op is always a node the builder emits */
    case N_PARAM:
        fprintf(stderr, "    v%d = param r%d : unknown\n", id, nd->reg);
        break;
    case N_CONST:
        const_text(nd->val, cbuf);
        type_name(nd->type, tbuf);
        fprintf(stderr, "    v%d = const %s : %s\n", id, cbuf, tbuf);
        break;
    case N_MOVE:
        type_name(nd->type, tbuf);
        fprintf(stderr, "    v%d = move v%d : %s\n", id, nd->a, tbuf);
        break;
    case N_ADD:
        type_name(nd->type, tbuf);
        fprintf(stderr, "    v%d = %s v%d, v%d : %s\n", id, nd->spec ? "add.i32" : "add",
                nd->a, nd->b, tbuf);
        break;
    case N_SUB:
        type_name(nd->type, tbuf);
        fprintf(stderr, "    v%d = %s v%d, v%d : %s\n", id, nd->spec ? "sub.i32" : "sub",
                nd->a, nd->b, tbuf);
        break;
    case N_MUL:
        type_name(nd->type, tbuf);
        fprintf(stderr, "    v%d = %s v%d, v%d : %s\n", id, nd->spec ? "mul.i32" : "mul",
                nd->a, nd->b, tbuf);
        break;
    case N_LT:
        fprintf(stderr, "    v%d = lt v%d, v%d : bool\n", id, nd->a, nd->b);
        break;
    case N_CONCAT:
        type_name(nd->type, tbuf);
        fprintf(stderr, "    v%d = %s v%d, v%d : %s\n", id,
                nd->spec ? "concat.str" : "concat", nd->a, nd->b, tbuf);
        break;
    case N_CHECK:
        wanted_text(nd->check_type, nd->fn, cbuf);
        fprintf(stderr, "    v%d = check %s, v%d", id, cbuf, nd->a);
        if (nd->b >= 0) {
            fprintf(stderr, ", v%d", nd->b);
        }
        fprintf(stderr, " : deopt pc %d ", nd->deopt_pc);
        print_frame(nd, nd->ndeopt);
        fprintf(stderr, "\n");
        break;
    case N_CALL:
        fprintf(stderr, "    v%d = call %s(v%d", id, funcs[nd->fn].name, nd->b);
        if (nd->c >= 0) {
            fprintf(stderr, ", v%d", nd->c);
        }
        fprintf(stderr, ") : unknown\n");
        break;
    case N_PRINT:
        fprintf(stderr, "    v%d = print v%d\n", id, nd->a);
        break;
    case N_RETURN:
        fprintf(stderr, "    v%d = return v%d\n", id, nd->a);
        break;
    case N_HALT:
        fprintf(stderr, "    v%d = halt\n", id);
        break;
    case N_JMP:
        fprintf(stderr, "    v%d = jmp block %d\n", id, nd->target);
        break;
    case N_JMPIFNOT:
        fprintf(stderr, "    v%d = jmpifnot v%d, block %d\n", id, nd->a, nd->target);
        break;
    case N_PHI:
        type_name(nd->type, tbuf);
        fprintf(stderr, "    v%d = phi r%d (v%d, v%d) : %s\n", id, nd->reg, nd->phi[0],
                nd->phi[1], tbuf);
        break;
    }
}

static void graph_capture(int fi);

void stage_ssa(void);
void stage_ssa(void)
{
    int fi, b, id;

    for (fi = 0; fi < nfuncs; fi++) {
        ssa_build(&funcs[fi]);
        graph_capture(fi);
        fprintf(stderr, "FUNCTION %s: %d nodes, phi types settle after %d pass(es)\n",
                funcs[fi].name, nnodes, ssa_iters);
        for (b = 0; b < cfg.nblk; b++) {
            fprintf(stderr, "  block %d%s:\n", b, cfg.blk[b].is_loop ? " (loop header)" : "");
            for (id = blk_n0[b]; id < blk_n1[b]; id++) {
                print_node(&nodes[id], id);
            }
        }
    }
}

/* ---------------------------------------------------------------- register allocation */

enum { W_NONE, W_REG, W_SLOT };

static int regval[NREG];
static int where[MAXNODE];
static int regof[MAXNODE];
static int defpos[MAXNODE];
static int left[MAXNODE];
static int freelist[NREG];
static int nfree;
static int nslot;
static int total_spills;

static int node_is_def(const Node *nd)
{
    return nd->op != N_CHECK && nd->op != N_PRINT && nd->op != N_RETURN && nd->op != N_HALT &&
           nd->op != N_JMP && nd->op != N_JMPIFNOT;
}

static void node_label(const Node *nd, char *buf)
{
    char tbuf[96];

    if (nd->op == N_PARAM) {
        snprintf(buf, 128, "param r%d", nd->reg);
    } else if (nd->op == N_CONST) {
        const_text(nd->val, tbuf);
        snprintf(buf, 128, "const %s", tbuf);
    } else if (nd->op == N_MOVE) {
        snprintf(buf, 128, "move");
    } else if (nd->op == N_ADD) {
        snprintf(buf, 128, nd->spec ? "add.i32" : "add");
    } else if (nd->op == N_SUB) {
        snprintf(buf, 128, nd->spec ? "sub.i32" : "sub");
    } else if (nd->op == N_MUL) {
        snprintf(buf, 128, nd->spec ? "mul.i32" : "mul");
    } else if (nd->op == N_LT) {
        snprintf(buf, 128, "lt");
    } else if (nd->op == N_CONCAT) {
        snprintf(buf, 128, nd->spec ? "concat.str" : "concat");
    } else if (nd->op == N_CALL) {
        snprintf(buf, 128, "call %s", funcs[nd->fn].name);
    } else {
        snprintf(buf, 128, "phi r%d", nd->reg);
    }
}

static int node_uses(const Node *nd, int *ops)
{
    int n;

    n = 0;
    if (nd->op == N_PHI) {
        ops[n++] = nd->phi[0];
        ops[n++] = nd->phi[1];
        return n;
    }
    if (nd->a >= 0) {
        ops[n++] = nd->a;
    }
    if (nd->b >= 0) {
        ops[n++] = nd->b;
    }
    if (nd->op == N_CALL && nd->c >= 0) {
        ops[n++] = nd->c;
    }
    return n;
}

static int pick_victim(void)
{
    int best, r;

    best = 0;
    for (r = 1; r < NREG; r++) {
        if (defpos[regval[r]] < defpos[regval[best]]) {
            best = r;
        }
    }
    return best;
}

static int take_register(int v, int pos)
{
    int r;

    if (nfree > 0) {
        nfree--;
        r = freelist[nfree];
    } else {
        r = pick_victim();
        fprintf(stderr, "  spill v%d (%s) r%d -> slot %d\n", regval[r],
                nodes[regval[r]].op == N_PHI ? "phi" : "value", r, nslot);
        where[regval[r]] = W_SLOT;
        nslot++;
        total_spills++;
    }
    regval[r] = v;
    where[v] = W_REG;
    regof[v] = r;
    defpos[v] = pos;
    return r;
}

static void release_register(int v)
{
    int r;

    r = regof[v];
    regval[r] = -1;
    freelist[nfree] = r;
    nfree++;
    where[v] = W_NONE;
    fprintf(stderr, "  free r%d (v%d)\n", r, v);
}

void stage_regalloc(void);
void stage_regalloc(void)
{
    int fi, id, i, n, r;
    int ops[5];
    char lbuf[128];
    Func *f;

    total_spills = 0;
    for (fi = 0; fi < nfuncs; fi++) {
        f = &funcs[fi];
        ssa_build(f);
        nslot = 0;
        nfree = NREG;
        for (r = 0; r < NREG; r++) {
            regval[r] = -1;
            freelist[r] = NREG - 1 - r;
        }
        for (id = 0; id < nnodes; id++) {
            where[id] = W_NONE;
            regof[id] = -1;
            defpos[id] = MAXNODE;
            left[id] = 0;
        }
        for (id = 0; id < nnodes; id++) {
            n = node_uses(&nodes[id], ops);
            for (i = 0; i < n; i++) {
                left[ops[i]]++;
            }
        }
        fprintf(stderr, "FUNCTION %s: %d registers\n", f->name, NREG);
        for (id = 0; id < nnodes; id++) {
            const Node *nd;

            nd = &nodes[id];
            n = node_uses(nd, ops);
            for (i = 0; i < n; i++) {
                int v;

                v = ops[i];
                if (where[v] == W_SLOT) {
                    r = take_register(v, id);
                    fprintf(stderr, "  reload v%d -> r%d\n", v, r);
                    where[v] = W_REG;
                }
                left[v]--;
            }
            if (node_is_def(nd)) {
                r = take_register(id, id);
                node_label(nd, lbuf);
                fprintf(stderr, "  v%d = %s -> r%d\n", id, lbuf, r);
            }
            for (i = 0; i < n; i++) {
                if (left[ops[i]] > 0) {
                    continue;
                }
                if (where[ops[i]] == W_REG) {
                    release_register(ops[i]);
                }
            }
        }
    }
}

/* ---------------------------------------------------------------- running the graph */

typedef struct {
    Node node[MAXNODE];
    int n;
    int nblk;
    int n0[MAXBLK];
    int n1[MAXBLK];
    int nprev[MAXBLK];
    int prev[MAXBLK][2];
} Graph;

static Graph graph[MAXFN];

static void graph_capture(int fi)
{
    Graph *g;
    int b;

    g = &graph[fi];
    memcpy(g->node, nodes, sizeof(Node) * (size_t)nnodes);
    g->n = nnodes;
    g->nblk = cfg.nblk;
    for (b = 0; b < cfg.nblk; b++) {
        g->n0[b] = blk_n0[b];
        g->n1[b] = blk_n1[b];
        g->nprev[b] = cfg.blk[b].nprev;
        g->prev[b][0] = cfg.blk[b].prev[0];
        g->prev[b][1] = cfg.blk[b].prev[1];
    }
}

static Value v_nil(void)
{
    Value v;

    v.type = T_NIL;
    v.i = 0;
    v.d = 0.0;
    v.idx = 0;
    return v;
}

static int truthy(Value v)
{
    return v.i != 0;
}

static double num(Value v)
{
    if (v.type == T_SMI) {
        return (double)v.i;
    }
    return v.d;
}

static void value_text(Value v, char *buf, size_t cap)
{
    double d;

    if (v.type == T_SMI) {
        snprintf(buf, cap, "%d", v.i);
    } else if (v.type == T_STRING) {
        snprintf(buf, cap, "%s", strtab[v.idx]);
    } else if (v.type == T_DOUBLE) {
        d = v.d;
        if (d == (double)(long long)d) {
            snprintf(buf, cap, "%.1f", d);
        } else {
            snprintf(buf, cap, "%.14g", d);
        }
    } else {
        snprintf(buf, cap, "nil");
    }
}

static int32_t wrap_add(int32_t a, int32_t b)
{
    return (int32_t)((uint32_t)a + (uint32_t)b);
}

static int32_t wrap_sub(int32_t a, int32_t b)
{
    return (int32_t)((uint32_t)a - (uint32_t)b);
}

static int32_t wrap_mul(int32_t a, int32_t b)
{
    return (int32_t)((uint32_t)a * (uint32_t)b);
}

static Value generic_add(Value x, Value y)
{
    if (x.type == T_SMI && y.type == T_SMI) {
        return v_smi(wrap_add(x.i, y.i));
    }
    return v_double(num(x) + num(y));
}

static Value generic_sub(Value x, Value y)
{
    if (x.type == T_SMI && y.type == T_SMI) {
        return v_smi(wrap_sub(x.i, y.i));
    }
    return v_double(num(x) - num(y));
}

static Value generic_mul(Value x, Value y)
{
    if (x.type == T_SMI && y.type == T_SMI) {
        return v_smi(wrap_mul(x.i, y.i));
    }
    return v_double(num(x) * num(y));
}

static Value concat(Value x, Value y)
{
    char a[96];
    char b[96];
    char out[192];
    Value v;

    value_text(x, a, sizeof a);
    value_text(y, b, sizeof b);
    snprintf(out, sizeof out, "%s%s", a, b);
    v = v_string(out);
    return v;
}

static Value call_function(int fi, Value a0, Value a1);
static Value run_ssa(int fi, Value a0, Value a1);
static Value run_bytecode(int fi, int pc, Value *regs);

static Value run_bytecode(int fi, int pc, Value *regs)
{
    const Func *f;
    const Insn *in;
    Value a1;
    Value out;
    char buf[96];

    f = &funcs[fi];
    for (;;) {
        in = &f->code[pc];
        switch (in->op) { /* GCOVR_EXCL_BR_LINE: the opcode is always one the builder emits */
        case OP_LOADK:
            regs[in->a] = f->k[in->b];
            pc++;
            break;
        case OP_MOVE:
            regs[in->a] = regs[in->b];
            pc++;
            break;
        case OP_ADD:
            regs[in->a] = generic_add(regs[in->b], regs[in->c]);
            pc++;
            break;
        case OP_SUB:
            regs[in->a] = generic_sub(regs[in->b], regs[in->c]);
            pc++;
            break;
        case OP_MUL:
            regs[in->a] = generic_mul(regs[in->b], regs[in->c]);
            pc++;
            break;
        case OP_LT:
            out = v_smi(num(regs[in->b]) < num(regs[in->c]) ? 1 : 0);
            out.type = T_BOOL;
            regs[in->a] = out;
            pc++;
            break;
        case OP_CONCAT:
            regs[in->a] = concat(regs[in->b], regs[in->c]);
            pc++;
            break;
        case OP_JMP:
            pc = in->b;
            break;
        case OP_JMPIFNOT:
            if (truthy(regs[in->a])) {
                pc++;
            } else {
                pc = in->b;
            }
            break;
        case OP_CALL:
            a1 = v_nil();
            if (funcs[in->fb].nparam == 2) {
                a1 = regs[in->c + 1];
            }
            regs[in->a] = call_function(in->fb, regs[in->c], a1);
            pc++;
            break;
        case OP_RETURN:
            return regs[in->a];
        case OP_PRINT:
            value_text(regs[in->a], buf, sizeof buf);
            printf("%s\n", buf);
            pc++;
            break;
        case OP_HALT:
            return v_nil();
        }
    }
}

static long stat_nodes;
static long stat_deopts;

static Value run_ssa(int fi, Value a0, Value a1)
{
    Graph *g;
    Value vals[MAXNODE];
    const Node *nd;
    Value x, y;
    Value frm[MAXREG];
    Value out;
    char tbuf[64];
    char wbuf[96];
    int b, prev, id, r, pi, jumped, ok;

    g = &graph[fi];
    for (id = 0; id < g->n; id++) {
        vals[id] = v_nil();
    }
    b = 0;
    prev = -1;
    for (;;) {
        jumped = 0;
        for (id = g->n0[b]; id < g->n1[b]; id++) {
            nd = &g->node[id];
            stat_nodes++;
            switch (nd->op) { /* GCOVR_EXCL_BR_LINE: the op is always a node the builder emits */
            case N_PARAM:
                vals[id] = nd->reg == 0 ? a0 : a1;
                break;
            case N_CONST:
                vals[id] = nd->val;
                break;
            case N_MOVE:
                vals[id] = vals[nd->a];
                break;
            case N_PHI:
                pi = g->prev[b][1] == prev ? 1 : 0;
                vals[id] = vals[nd->phi[pi]];
                break;
            case N_ADD:
                x = vals[nd->a];
                y = vals[nd->b];
                vals[id] = nd->spec ? v_smi(wrap_add(x.i, y.i)) : generic_add(x, y);
                break;
            case N_SUB:
                x = vals[nd->a];
                y = vals[nd->b];
                vals[id] = nd->spec ? v_smi(wrap_sub(x.i, y.i)) : generic_sub(x, y);
                break;
            case N_MUL:
                x = vals[nd->a];
                y = vals[nd->b];
                vals[id] = nd->spec ? v_smi(wrap_mul(x.i, y.i)) : generic_mul(x, y);
                break;
            case N_LT:
                out = v_smi(num(vals[nd->a]) < num(vals[nd->b]) ? 1 : 0);
                out.type = T_BOOL;
                vals[id] = out;
                break;
            case N_CONCAT:
                vals[id] = concat(vals[nd->a], vals[nd->b]);
                break;
            case N_CHECK:
                x = vals[nd->a];
                if (nd->check_type == T_FUNC) {
                    ok = x.type == T_FUNC;
                } else {
                    ok = x.type == nd->check_type && vals[nd->b].type == nd->check_type;
                }
                if (!ok) {
                    stat_deopts++;
                    for (r = 0; r < nd->ndeopt; r++) {
                        frm[r] = nd->deopt[r] < 0 ? v_nil() : vals[nd->deopt[r]];
                    }
                    type_name(x.type, tbuf);
                    wanted_text(nd->check_type, nd->fn, wbuf);
                    fprintf(stderr, "  deopt at pc %d in %s: check wanted %s, value is %s\n",
                            nd->deopt_pc, funcs[fi].name, wbuf, tbuf);
                    return run_bytecode(fi, nd->deopt_pc, frm);
                }
                break;
            case N_CALL:
                x = v_nil();
                if (nd->c >= 0) {
                    x = vals[nd->c];
                }
                vals[id] = call_function(nd->fn, vals[nd->b], x);
                break;
            case N_PRINT:
                value_text(vals[nd->a], tbuf, sizeof tbuf);
                printf("%s\n", tbuf);
                break;
            case N_RETURN:
                return vals[nd->a];
            case N_HALT:
                return v_nil();
            case N_JMP:
                prev = b;
                b = nd->target;
                jumped = 1;
                break;
            case N_JMPIFNOT:
                if (!truthy(vals[nd->a])) {
                    prev = b;
                    b = nd->target;
                    jumped = 1;
                }
                break;
            }
            if (jumped) {
                break;
            }
        }
        if (!jumped) {
            prev = b;
            b++;
        }
    }
}

static Value call_function(int fi, Value a0, Value a1)
{
    return run_ssa(fi, a0, a1);
}

void stage_run(void);
void stage_run(void)
{
    int fi, id, phis, checks;
    Value res;

    phis = 0;
    checks = 0;
    for (fi = 0; fi < nfuncs; fi++) {
        for (id = 0; id < graph[fi].n; id++) {
            if (graph[fi].node[id].op == N_PHI) {
                phis++;
            }
            if (graph[fi].node[id].op == N_CHECK) {
                checks++;
            }
        }
    }
    stat_nodes = 0;
    stat_deopts = 0;
    res = run_ssa(0, v_nil(), v_nil());
    (void)res;
    fprintf(stderr, "runtime: %ld nodes executed, %d phis, %d checks, %ld deopts, %d spills\n",
            stat_nodes, phis, checks, stat_deopts, total_spills);
}

int main(int argc, char **argv)
{
    int which;

    if (argc < 2) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }
    which = find_example(argv[1]);
    if (which < 0) {
        fprintf(stderr, "unknown example: %s\n", argv[1]);
        return 2;
    }
    examples[which].build();
    stage_bytecode();
    stage_ssa();
    stage_regalloc();
    stage_run();
    return 0;
}
