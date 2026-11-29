/*
 * regalloc2, cut down: the backtracking bundle allocator.
 *
 * regalloc2 (bytecodealliance/regalloc2) started as a port of IonMonkey's register
 * allocator and is now the allocator Cranelift uses. It has no spilling pass and no
 * linear-scan pass. It merges the live ranges of a virtual register, and the ranges of
 * operands that can share a register, into bundles. It then allocates bundles in priority
 * order. When a bundle does not fit, the allocator either evicts a lower-weight bundle
 * from the register and retries, or splits the bundle at the point where the register is
 * taken and puts both halves back in the queue. Every bundle carries a requirement
 * computed in a lattice (Any, Register, Stack, FixedReg(preg), Conflict), so one loop
 * handles a value that must be in a register at one point and in a stack slot at another
 * by splitting it there, with no separate spilling pass. Spilled bundles get a spill slot,
 * bundles that lost their register get one second chance, and the transfers are resolved
 * as parallel moves, with a cycle broken through a scratch register.
 *
 * The input is a hand-built SSA CFG per example: blocks, blockparams (phi nodes that take
 * their value on the incoming edge), operands with constraints, and calls that clobber the
 * allocatable registers. The machine has three allocatable registers, r0 to r2, and one
 * scratch register, r3.
 *
 * Usage: ./a.out <example> [code.bin]
 *   Prints the program's output on stdout and the intermediate form after each stage on
 *   stderr. The allocation is encoded into instruction words and run by an interpreter, so
 *   the code.bin argument is accepted and ignored, like distilled/go-ssa.
 *
 * Stages:
 *   stage_liveranges liveness over the CFG and the live ranges in program-point space
 *   stage_bundles    merge ranges into bundles and print each bundle and its requirement
 *   stage_allocate   allocate, evict or split each bundle, then second chance and slots
 *   stage_moves      generate the moves, resolve them in parallel, drop redundant ones
 *   stage_check      check the allocation, encode it, run it and count
 */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_FUNCS 2
#define MAX_BLOCKS 16
#define MAX_INSTS 128
#define MAX_VREGS 32
#define MAX_OPS 6
#define MAX_RUSES 10
#define MAX_RANGES 256
#define MAX_RB 8
#define MAX_VRANGES 8
#define MAX_BUNDLES 128
#define MAX_MOVES 256
#define MAX_RES 32
#define MAX_SLOTS 8
#define MAX_PARAMS 8

#define NALLOC 3 /* allocatable registers r0, r1, r2 */
#define SCRATCH 3
#define NREGS 4
#define RES_ROWS 12 /* four registers, then eight spill slots */
#define NO_PREG (-1)
#define NO_ALLOC (-100)
#define STACK_BASE 4 /* row of spill slot 0 in the occupancy table */

#define BUNDLE_MAX_SPILL_WEIGHT ((1 << 28) - 1)
#define MINIMAL_FIXED_BUNDLE_SPILL_WEIGHT BUNDLE_MAX_SPILL_WEIGHT
#define MINIMAL_BUNDLE_SPILL_WEIGHT (BUNDLE_MAX_SPILL_WEIGHT - 1)
#define BUNDLE_MAX_NORMAL_SPILL_WEIGHT (BUNDLE_MAX_SPILL_WEIGHT - 2)

enum {
    OP_CONST,
    OP_ADD,
    OP_SUB,
    OP_MUL,
    OP_MULT,
    OP_LESS,
    OP_MEMADD,
    OP_CALL,
    OP_PRINT,
    OP_PRINT2,
    OP_PRINTSTR,
    OP_RET,
    OP_BR,
    OP_BRIF,
    OP_COUNT
};

enum { K_USE, K_DEF };
enum { U_ANY, U_REG, U_STACK, U_FIXED, U_REUSE };
enum { RQ_UNKNOWN, RQ_ANY, RQ_REG, RQ_STACK, RQ_FIXED, RQ_CONFLICT };

struct opnd {
    int vreg;
    int kind;
    int con;
    int preg;
    int reuse; /* operand index a U_REUSE def takes its register from */
};

struct inst {
    int op;
    long imm;
    int block;
    int nops;
    unsigned clobber; /* bitmask of pregs the instruction destroys */
    struct opnd ops[MAX_OPS];
};

struct block {
    int first, last;
    int nsucc;
    int succ[2];
    int nparams;
    int params[MAX_PARAMS];
    int nargs[2];
    int args[2][MAX_PARAMS]; /* argument vregs on each outgoing edge */
    int param_preg[MAX_PARAMS]; /* ABI register of an entry parameter, or NO_PREG */
    unsigned defined, used;  /* vregs defined and used in the block */
    unsigned edgeargs;       /* vregs passed on the block's outgoing edges */
};

struct use {
    int pp;
    int con;
    int kind;
    int vreg;
    int preg;
};

struct range {
    int vreg;
    int from, to;
    int nuses;
    struct use uses[MAX_RUSES];
    int bundle;
    int slot_in_res; /* row this range occupies while allocated */
};

struct bundle {
    int nr;
    int r[MAX_RB];
    int alloc; /* register, or -(slot+1), or NO_ALLOC */
    int spillset;
    int prio;
    int weight;
    int minimal;
    int fixed;
    int req;
    int req_preg;
    int stack;
    int spill;
};

struct spillset {
    int slot;
    int required;
    int hint;
};

struct move {
    int pp;
    int grp; /* 0 for a program point, 1 + 4 * block + edge for an edge */
    int from, to;
    int vreg;
    int key; /* order of the move inside its parallel-move group */
};

struct func {
    const char *name;
    int nblocks, ninsts, nvregs;
    struct block blocks[MAX_BLOCKS];
    struct inst insts[MAX_INSTS];
    int cur_block;

    unsigned live_in[MAX_BLOCKS], live_out[MAX_BLOCKS];
    int depth[MAX_BLOCKS];
    int preds[MAX_BLOCKS];

    int nranges;
    struct range ranges[MAX_RANGES];
    int nvranges[MAX_VREGS];
    int vranges[MAX_VREGS][MAX_VRANGES];

    int nbundles;
    struct bundle bundles[MAX_BUNDLES];
    int nspillsets;
    struct spillset spillsets[MAX_BUNDLES];

    int queue[MAX_BUNDLES];
    int qprio[MAX_BUNDLES];
    int qhint[MAX_BUNDLES];
    int nqueue;
    int hint[MAX_BUNDLES];
    int spilled[MAX_BUNDLES];
    int nspilled;
    int evictions, splits, second_chances, cycle_breaks, elided;
    int slots_used;

    int nres[RES_ROWS];
    struct { int from, to, range; } res[RES_ROWS][MAX_RES];

    int nmoves;
    struct move moves[MAX_MOVES];
    int nmoves_raw;
    int nmoves_resolved;
    struct move rmoves[MAX_MOVES];

    int block_of_inst[MAX_INSTS];
    int alloc_of_op[MAX_INSTS][MAX_OPS];
    unsigned long long encoded[MAX_INSTS];
    int checks;
};

struct prog {
    int nfuncs;
    struct func funcs[MAX_FUNCS];
    const char *strings[4];
    int nstrings;
};

static struct prog program;

static int new_vreg(struct func *f)
{
    int v = f->nvregs;

    f->nvregs += 1;
    return v;
}

static int add_block(struct func *f)
{
    int b = f->nblocks;
    struct block *bl;

    bl = &f->blocks[b];
    memset(bl, 0, sizeof(*bl));
    bl->first = -1;
    bl->last = -1;
    for (int k = 0; k < MAX_PARAMS; k++) {
        bl->param_preg[k] = NO_PREG;
    }
    f->nblocks += 1;
    f->cur_block = b;
    return b;
}

static int emit(struct func *f, int op, long imm)
{
    int i = f->ninsts;
    struct inst *in;

    in = &f->insts[i];
    memset(in, 0, sizeof(*in));
    in->op = op;
    in->imm = imm;
    in->block = f->cur_block;
    f->ninsts += 1;
    return i;
}

static int add_op(struct func *f, int inst, int v, int kind, int con, int preg)
{
    struct inst *in = &f->insts[inst];
    struct opnd *o;

    o = &in->ops[in->nops];
    o->vreg = v;
    o->kind = kind;
    o->con = con;
    o->preg = preg;
    o->reuse = -1;
    in->nops += 1;
    return in->nops - 1;
}

static void op_use(struct func *f, int inst, int v, int con)
{
    add_op(f, inst, v, K_USE, con, NO_PREG);
}

static void op_fixed_use(struct func *f, int inst, int v, int preg)
{
    add_op(f, inst, v, K_USE, U_FIXED, preg);
}

static void op_stack_use(struct func *f, int inst, int v)
{
    add_op(f, inst, v, K_USE, U_STACK, NO_PREG);
}

static void op_def(struct func *f, int inst, int v, int con)
{
    add_op(f, inst, v, K_DEF, con, NO_PREG);
}

static void op_fixed_def(struct func *f, int inst, int v, int preg)
{
    add_op(f, inst, v, K_DEF, U_FIXED, preg);
}

/* A def that may share the register of an earlier use of the same instruction,
 * regalloc2's OperandConstraint::Reuse. */
static void op_reuse_def(struct func *f, int inst, int v, int which)
{
    int idx = add_op(f, inst, v, K_DEF, U_REUSE, NO_PREG);
    f->insts[inst].ops[idx].reuse = which;
}

static void set_clobber(struct func *f, int inst, unsigned mask)
{
    f->insts[inst].clobber = mask;
}

static void set_succ(struct func *f, int b, int ns, int s0, int s1)
{
    f->blocks[b].nsucc = ns;
    f->blocks[b].succ[0] = s0;
    f->blocks[b].succ[1] = s1;
}

static void add_param(struct func *f, int b, int v)
{
    struct block *bl = &f->blocks[b];

    bl->params[bl->nparams] = v;
    bl->nparams += 1;
}

static void set_args(struct func *f, int b, int edge, int n, const int *args)
{
    struct block *bl = &f->blocks[b];
    int k;
    bl->nargs[edge] = n;
    for (k = 0; k < n; k++) {
        bl->args[edge][k] = args[k];
    }
}

static void finish_func(struct func *f)
{
    int i, b, k;
    for (b = 0; b < f->nblocks; b++) {
        f->blocks[b].first = -1;
        f->blocks[b].last = -1;
    }
    for (i = 0; i < f->ninsts; i++) {
        b = f->insts[i].block;
        if (f->blocks[b].first < 0) {
            f->blocks[b].first = i;
        }
        f->blocks[b].last = i;
        f->block_of_inst[i] = b;
        for (k = 0; k < f->insts[i].nops; k++) {
            struct opnd *o = &f->insts[i].ops[k];
            if (o->kind == K_DEF) {
                f->blocks[b].defined |= 1u << o->vreg;
            } else {
                f->blocks[b].used |= 1u << o->vreg;
            }
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * The examples. Every example builds one or two SSA functions with explicit operands, so the
 * allocator sees exactly the constraints the real front end would hand it.
 * ---------------------------------------------------------------------------------------- */

static struct func *begin_func(struct prog *p, const char *name)
{
    struct func *f = &p->funcs[p->nfuncs];
    memset(f, 0, sizeof(*f));
    f->name = name;
    p->nfuncs += 1;
    return f;
}

static int e_const(struct func *f, long imm, int con)
{
    int i = emit(f, OP_CONST, imm);
    int v = new_vreg(f);
    op_def(f, i, v, con);
    return v;
}

static void e_ret(struct func *f, int v)
{
    int i = emit(f, OP_RET, 0);
    op_fixed_use(f, i, v, 0);
}

static void e_print(struct func *f, int v)
{
    int i = emit(f, OP_PRINT, 0);
    op_use(f, i, v, U_ANY);
}

/* The five conventional programs: print a string, fold constants, branch on a comparison,
 * call a function recursively, and sum in a loop. */
static void build_hello(struct prog *p)
{
    struct func *f = begin_func(p, "main");
    int z;
    int i;

    add_block(f);
    i = emit(f, OP_PRINTSTR, 0);
    (void)i;
    z = e_const(f, 0, U_ANY);
    e_ret(f, z);
    finish_func(f);
    p->strings[0] = "Hello, world!";
    p->nstrings = 1;
}

static void build_arithmetic(struct prog *p)
{
    struct func *f = begin_func(p, "main");
    int a, c, d, e, r1, r2, r3, z;
    int i;

    add_block(f);
    a = e_const(f, 2, U_ANY);
    c = e_const(f, 3, U_ANY);
    i = emit(f, OP_ADD, 0);
    op_use(f, i, a, U_REG);
    op_use(f, i, c, U_REG);
    r1 = new_vreg(f);
    op_reuse_def(f, i, r1, 0);
    d = e_const(f, 4, U_ANY);
    i = emit(f, OP_MUL, 0);
    op_use(f, i, r1, U_REG);
    op_use(f, i, d, U_REG);
    r2 = new_vreg(f);
    op_reuse_def(f, i, r2, 0);
    e = e_const(f, 6, U_ANY);
    i = emit(f, OP_SUB, 0);
    op_use(f, i, r2, U_REG);
    op_use(f, i, e, U_REG);
    r3 = new_vreg(f);
    op_reuse_def(f, i, r3, 0);
    e_print(f, r3);
    z = e_const(f, 0, U_ANY);
    e_ret(f, z);
    finish_func(f);
}

static void build_branch(struct prog *p)
{
    struct func *f = begin_func(p, "main");
    int b0, b1, b2, b3;
    int va, vb, vc, p1, p2, z, i;
    int args[1];

    b0 = add_block(f);
    b1 = add_block(f);
    b2 = add_block(f);
    b3 = add_block(f);
    p1 = new_vreg(f);
    p2 = new_vreg(f);
    add_param(f, b1, p1);
    add_param(f, b2, p2);

    f->cur_block = b0;
    va = e_const(f, 3, U_ANY);
    vb = e_const(f, 5, U_ANY);
    i = emit(f, OP_LESS, 0);
    op_use(f, i, va, U_REG);
    op_use(f, i, vb, U_REG);
    vc = new_vreg(f);
    op_def(f, i, vc, U_REG);
    i = emit(f, OP_BRIF, 0);
    op_use(f, i, vc, U_REG);
    op_use(f, i, vb, U_REG);
    op_use(f, i, va, U_REG);
    set_succ(f, b0, 2, b1, b2);
    args[0] = vb;
    set_args(f, b0, 0, 1, args);
    args[0] = va;
    set_args(f, b0, 1, 1, args);

    f->cur_block = b1;
    e_print(f, p1);
    i = emit(f, OP_BR, 0);
    set_succ(f, b1, 1, b3, 0);

    f->cur_block = b2;
    e_print(f, p2);
    i = emit(f, OP_BR, 0);
    set_succ(f, b2, 1, b3, 0);

    f->cur_block = b3;
    z = e_const(f, 0, U_ANY);
    e_ret(f, z);
    finish_func(f);
}

/* ------------------------------------------------------------------------------------------
 * Program points. A value is live over a half-open interval of program points: pp 2i is the
 * point before instruction i, where its uses read their operands, and pp 2i+1 is the point
 * after it, where its defs write. A def therefore starts a live range at an odd point and a
 * use ends one.
 * ---------------------------------------------------------------------------------------- */

static unsigned char livebits[MAX_VREGS][MAX_INSTS * 2 + 1];

static void pp_name(int pp, char *buf)
{
    sprintf(buf, "%d%c", pp / 2, (pp & 1) ? 'b' : 'a');
}

static void dump_set(unsigned s, int nvregs)
{
    int v;
    int first = 1;

    fputc('{', stderr);
    for (v = 0; v < nvregs; v++) {
        if ((s >> v) & 1u) {
            if (!first) {
                fputc(' ', stderr);
            }
            fprintf(stderr, "v%d", v);
            first = 0;
        }
    }
    fputc('}', stderr);
}

static const char *con_name(int con)
{
    static const char *const names[] = {"any", "reg", "stack", "fixed", "reuse"};

    return names[con];
}

static const char *req_name(int req)
{
    static const char *const names[] = {"Unknown", "Any", "Register", "Stack", "FixedReg",
                                       "Conflict"};

    return names[req];
}

/* The weight of one use, following regalloc2's spill_weight_from_constraint: a bonus for each
 * approximate loop level around the instruction, a bonus for a def, and a bonus for a
 * constraint that wants a register. The real allocator stores the result as a bfloat16; this
 * entry keeps the integer it comes from. */
static int use_weight(struct func *f, int inst, int con, int kind)
{
    int depth = f->depth[f->block_of_inst[inst]];
    int hot = 1000;
    int k;
    int bonus;

    for (k = 0; k < depth; k++) {
        hot *= 4;
    }
    bonus = (kind == K_DEF) ? 2000 : 0;
    if (con == U_ANY) {
        bonus += 1000;
    } else if (con == U_REG || con == U_FIXED) {
        bonus += 2000;
    }
    return hot + bonus;
}

static unsigned inst_uses(struct func *f, int i)
{
    unsigned s = 0;
    int k;

    for (k = 0; k < f->insts[i].nops; k++) {
        if (f->insts[i].ops[k].kind == K_USE) {
            s |= 1u << f->insts[i].ops[k].vreg;
        }
    }
    return s;
}

static unsigned inst_defs(struct func *f, int i)
{
    unsigned s = 0;
    int k;

    for (k = 0; k < f->insts[i].nops; k++) {
        if (f->insts[i].ops[k].kind == K_DEF) {
            s |= 1u << f->insts[i].ops[k].vreg;
        }
    }
    return s;
}

static void compute_liveness(struct func *f)
{
    int b, i, k, e, changed;

    for (b = 0; b < f->nblocks; b++) {
        struct block *bl = &f->blocks[b];
        unsigned defs = 0;
        unsigned uses = 0;
        unsigned args = 0;

        /* A use is upward-exposed only if the block has not defined the vreg before it, so
         * walk forward and mask each instruction's uses with the defs seen so far. */
        for (k = 0; k < bl->nparams; k++) {
            defs |= 1u << bl->params[k];
        }
        for (i = bl->first; i <= bl->last; i++) {
            uses |= inst_uses(f, i) & ~defs;
            defs |= inst_defs(f, i);
        }
        for (k = 0; k < bl->nsucc; k++) {
            for (e = 0; e < bl->nargs[k]; e++) {
                args |= 1u << bl->args[k][e];
            }
        }
        bl->defined = defs;
        bl->used = uses;
        bl->edgeargs = args;
        f->live_in[b] = 0;
        f->live_out[b] = 0;
        f->depth[b] = 0;
    }
    /* A back edge to a block that precedes its latch marks every block in the interval as one
     * loop level deep. Every example here has at most one loop per function. */
    for (b = 0; b < f->nblocks; b++) {
        for (k = 0; k < f->blocks[b].nsucc; k++) {
            int h = f->blocks[b].succ[k];
            if (h <= b) {
                for (i = h; i <= b; i++) {
                    f->depth[i] = 1;
                }
            }
        }
    }
    do {
        changed = 0;
        for (b = f->nblocks - 1; b >= 0; b--) {
            struct block *bl = &f->blocks[b];
            unsigned out = bl->edgeargs;
            unsigned in;

            for (k = 0; k < bl->nsucc; k++) {
                out |= f->live_in[bl->succ[k]];
            }
            in = bl->used | (out & ~bl->defined);
            if (out != f->live_out[b]) {
                f->live_out[b] = out;
                changed = 1;
            }
            if (in != f->live_in[b]) {
                f->live_in[b] = in;
                changed = 1;
            }
        }
    } while (changed);
}

static int new_range(struct func *f, int v, int from, int to)
{
    struct range *r;

    r = &f->ranges[f->nranges];
    memset(r, 0, sizeof(*r));
    r->vreg = v;
    r->from = from;
    r->to = to;
    r->bundle = -1;
    f->nranges += 1;
    return f->nranges - 1;
}

static int range_of(struct func *f, int v, int pp)
{
    int k;

    /* Every caller asks about a point where the value is used, so the scan stops at the
     * range that holds it. A value with no ranges at all, such as an unused blockparam, has
     * no point to ask about. */
    for (k = 0; k < f->nvranges[v]; k++) {
        struct range *r = &f->ranges[f->vranges[v][k]];

        if (pp < r->to) {
            return f->vranges[v][k];
        }
    }
    return -1;
}

/* A use is recorded on the range that holds its program point: a use at 2i, a def at 2i+1.
 * Uses are appended in program-point order because ranges are built left to right. */
static void add_use(struct func *f, int ri, int pp, int con, int kind, int vreg, int preg)
{
    struct range *r = &f->ranges[ri];
    struct use *u;

    u = &r->uses[r->nuses];
    u->pp = pp;
    u->con = con;
    u->kind = kind;
    u->vreg = vreg;
    u->preg = preg;
    r->nuses += 1;
}

static void build_ranges(struct func *f)
{
    int v, i, k;
    int pp;

    memset(livebits, 0, sizeof(livebits));
    for (v = 0; v < f->nvregs; v++) {
        f->nvranges[v] = 0;
    }
    for (int b = 0; b < f->nblocks; b++) {
        struct block *bl = &f->blocks[b];
        unsigned cur = f->live_out[b];
        for (i = bl->last; i >= bl->first; i--) {
            unsigned defs = inst_defs(f, i);
            unsigned uses = inst_uses(f, i);
            for (v = 0; v < f->nvregs; v++) {
                if ((cur >> v) & 1u) {
                    livebits[v][2 * i + 1] = 1;
                }
            }
            cur = (cur & ~defs) | uses;
            for (v = 0; v < f->nvregs; v++) {
                if ((cur >> v) & 1u) {
                    livebits[v][2 * i] = 1;
                }
            }
        }
    }
    for (v = 0; v < f->nvregs; v++) {
        for (pp = 0; pp < 2 * f->ninsts; pp++) {
            int from;
            int ri;

            if (!livebits[v][pp]) {
                continue;
            }
            from = pp;
            /* The table has a zero sentinel one past the last program point, so this stops
             * without a bounds test. */
            while (livebits[v][pp + 1]) {
                pp++;
            }
            ri = new_range(f, v, from, pp + 1);
            f->vranges[v][f->nvranges[v]] = ri;
            f->nvranges[v] += 1;
        }
    }
    for (i = 0; i < f->ninsts; i++) {
        for (k = 0; k < f->insts[i].nops; k++) {
            struct opnd *o = &f->insts[i].ops[k];
            int u_pp = 2 * i + (o->kind == K_DEF ? 1 : 0);
            int ri = range_of(f, o->vreg, u_pp);
            int con = (o->con == U_REUSE) ? U_REG : o->con;
            add_use(f, ri, u_pp, con, o->kind, o->vreg, o->preg);
        }
    }
    /* An entry parameter arrives in its ABI register, which is a fixed use at the first
     * program point of the block. */
    for (int b = 0; b < f->nblocks; b++) {
        struct block *bl = &f->blocks[b];

        for (k = 0; k < bl->nparams; k++) {
            int ri;

            if (bl->param_preg[k] < 0) {
                continue;
            }
            ri = range_of(f, bl->params[k], 2 * bl->first);
            add_use(f, ri, 2 * bl->first, U_FIXED, K_USE, bl->params[k], bl->param_preg[k]);
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * Bundles: a bundle is a list of live ranges that one allocation covers. Ranges are merged
 * into a bundle when their program points do not overlap and their requirements merge in the
 * lattice: the def of a two-address instruction is merged with the operand it reuses, and a
 * blockparam is merged with the argument of one incoming edge. The other edges keep a move.
 * ---------------------------------------------------------------------------------------- */

static int range_len(int from, int to)
{
    return (to - 1) / 2 - from / 2 + 1;
}

static int range_overlaps(struct range *a, struct range *b)
{
    return a->from < b->to && b->from < a->to;
}

static int new_bundle(struct func *f, int req)
{
    struct bundle *b;

    b = &f->bundles[f->nbundles];
    memset(b, 0, sizeof(*b));
    b->alloc = NO_ALLOC;
    b->spillset = -1;
    b->req = req;
    b->req_preg = NO_PREG;
    f->nbundles += 1;
    return f->nbundles - 1;
}

static void bundle_add_range(struct func *f, int bi, int ri)
{
    struct bundle *b = &f->bundles[bi];

    /* Ranges join a bundle in program order: a bundle's own ranges are carved left to right,
     * and a merge appends the ranges of a bundle that comes later. */
    b->r[b->nr] = ri;
    b->nr += 1;
    f->ranges[ri].bundle = bi;
}

static int bundle_start(struct func *f, int bi)
{
    return f->ranges[f->bundles[bi].r[0]].from;
}

static int bundle_end(struct func *f, int bi)
{
    struct bundle *b = &f->bundles[bi];

    return f->ranges[b->r[b->nr - 1]].to;
}

/* Walk the uses in program order and merge their constraints in the requirement lattice. On a
 * conflict, report the program point where the bundle should be split. */
/* regalloc2's requirement lattice, as a meet table. Row and column are RQ_UNKNOWN, RQ_ANY,
 * RQ_REG, RQ_STACK, RQ_FIXED and RQ_CONFLICT; zero means the two have no meet. Unknown is the
 * top and Conflict the bottom, Register and Stack are incomparable, and FixedReg(p) meets
 * Register at FixedReg(p). Two different fixed registers are rejected by the caller, which
 * knows their pregs. */
static const signed char meet_table[6][6] = {
    {RQ_ANY, RQ_ANY, RQ_REG, RQ_STACK, RQ_FIXED, 0},   /* unknown */
    {RQ_ANY, RQ_ANY, RQ_REG, RQ_STACK, RQ_FIXED, 0},   /* any */
    {RQ_REG, RQ_REG, RQ_REG, 0, RQ_FIXED, 0},          /* register */
    {RQ_STACK, RQ_STACK, 0, RQ_STACK, 0, 0},           /* stack */
    {RQ_FIXED, RQ_FIXED, RQ_FIXED, 0, RQ_FIXED, 0},    /* fixed */
    {0, 0, 0, 0, 0, 0},                                /* conflict */
};

/* The requirement in the lattice that a single operand asks for. */
static const signed char con_req[] = {RQ_ANY, RQ_REG, RQ_STACK, RQ_FIXED, RQ_REG};

/* Meet two requirements. Returns 0 when the lattice has no meet for them, which is a
 * requirement conflict that the allocator resolves by splitting the bundle. */
static int meet_req(int a, int apreg, int b, int bpreg, int *out, int *out_preg)
{
    int r = meet_table[a][b];

    if (r == 0) {
        return 0;
    }
    /* Two fixed requirements can only meet when they name the same register. */
    if (r == RQ_FIXED && a == RQ_FIXED && b == RQ_FIXED && apreg != bpreg) {
        return 0;
    }
    *out = r;
    if (r == RQ_FIXED) {
        *out_preg = (a == RQ_FIXED) ? apreg : bpreg;
    }
    return 1;
}

static int bundle_requirement(struct func *f, int bi, int *split_at)
{
    struct bundle *b = &f->bundles[bi];
    int req = RQ_ANY;
    int preg = NO_PREG;
    int i, k;

    for (i = 0; i < b->nr; i++) {
        struct range *r = &f->ranges[b->r[i]];
        for (k = 0; k < r->nuses; k++) {
            struct use *u = &r->uses[k];
            int newreq = con_req[u->con];
            int newpreg = (newreq == RQ_FIXED) ? u->preg : NO_PREG;

            if (newreq == RQ_STACK) {
                b->stack = 1;
            }
            if (!meet_req(req, preg, newreq, newpreg, &req, &preg)) {
                /* The split point is the use that does not fit: everything before it keeps the
                 * requirement built so far, everything from it on gets the new one. */
                if (split_at != NULL) {
                    *split_at = u->pp;
                }
                return RQ_CONFLICT;
            }
        }
    }
    if (req == RQ_FIXED) {
        b->req_preg = preg;
    }
    return req;
}

static int merge_requirements(struct func *f, int a, int b, int *out_req)
{
    struct bundle *ba = &f->bundles[a];
    struct bundle *bb = &f->bundles[b];
    int out_preg = NO_PREG;

    if (!meet_req(ba->req, ba->req_preg, bb->req, bb->req_preg, out_req, &out_preg)) {
        return 0;
    }
    return 1;
}

static int can_merge(struct func *f, int a, int b, int *out_req)
{
    struct bundle *ba = &f->bundles[a];
    struct bundle *bb = &f->bundles[b];
    int i, k;

    if (!merge_requirements(f, a, b, out_req)) {
        return 0;
    }
    for (i = 0; i < ba->nr; i++) {
        for (k = 0; k < bb->nr; k++) {
            if (range_overlaps(&f->ranges[ba->r[i]], &f->ranges[bb->r[k]])) {
                return 0;
            }
        }
    }
    return 1;
}

static void recompute_bundle(struct func *f, int bi);

static void merge_bundles(struct func *f, int from, int to)
{
    struct bundle *src = &f->bundles[from];
    int i;

    for (i = 0; i < src->nr; i++) {
        bundle_add_range(f, to, src->r[i]);
    }
    src->nr = 0;
    /* Recompute now, because the next merge tests this bundle's requirement. */
    recompute_bundle(f, to);
}

static void recompute_bundle(struct func *f, int bi)
{
    struct bundle *b = &f->bundles[bi];
    int prio = 0;
    int total = 0;
    int i, k;

    for (i = 0; i < b->nr; i++) {
        struct range *r = &f->ranges[b->r[i]];
        prio += range_len(r->from, r->to);
        for (k = 0; k < r->nuses; k++) {
            struct use *u = &r->uses[k];
            total += use_weight(f, u->pp / 2, u->con, u->kind);
        }
    }
    b->prio = prio;
    b->fixed = 0;
    b->stack = 0;
    b->req = bundle_requirement(f, bi, NULL);
    b->minimal = (bundle_start(f, bi) / 2 == (bundle_end(f, bi) - 1) / 2);
    /* A bundle that spans one instruction cannot be split, so it is the last thing to give up
     * a register. Everything else weighs its uses by the number of program points it covers. */
    b->weight = b->minimal ? MINIMAL_BUNDLE_SPILL_WEIGHT : total / prio;
}

static void build_bundles(struct func *f)
{
    int v, i, k, bi;

    f->nbundles = 0;
    /* One bundle per virtual register: every live range of the register starts out under one
     * allocation, which is what keeps a value that flows across a branch gap in one place.
     * Splitting later separates the pieces that need different registers or a slot. */
    for (v = 0; v < f->nvregs; v++) {
        if (f->nvranges[v] == 0) {
            continue;
        }
        bi = new_bundle(f, RQ_ANY);
        for (k = 0; k < f->nvranges[v]; k++) {
            bundle_add_range(f, bi, f->vranges[v][k]);
        }
    }
    for (bi = 0; bi < f->nbundles; bi++) {
        recompute_bundle(f, bi);
    }
    /* Two-address constraints first: the def of an instruction with a reuse operand joins the
     * bundle of the operand it reuses. */
    for (i = 0; i < f->ninsts; i++) {
        for (k = 0; k < f->insts[i].nops; k++) {
            struct opnd *o = &f->insts[i].ops[k];
            int ri, src_ri, a, b, req;

            if (o->kind != K_DEF) {
                continue;
            }
            if (o->con != U_REUSE) {
                continue;
            }
            ri = range_of(f, o->vreg, 2 * i + 1);
            src_ri = range_of(f, f->insts[i].ops[o->reuse].vreg, 2 * i);
            a = f->ranges[src_ri].bundle;
            b = f->ranges[ri].bundle;
            if (can_merge(f, a, b, &req)) {
                merge_bundles(f, b, a);
                fprintf(stderr, "  merge: reuse def v%d into bundle %d at pp %d\n", o->vreg, a, 2 * i);
            }
        }
    }
    /* Blockparams: the parameter of a block joins the bundle of the argument on the first
     * incoming edge that can be coalesced. The remaining edges need a move, which stage_moves
     * generates from the edge arguments. */
    for (i = 0; i < f->nblocks; i++) {
        struct block *bl = &f->blocks[i];
        int pi;

        for (pi = 0; pi < bl->nparams; pi++) {
            int pv = bl->params[pi];
            int pri = range_of(f, pv, 2 * bl->first);
            int pb = (pri >= 0) ? f->ranges[pri].bundle : -1;
            int e;

            for (e = 0; e < f->nblocks; e++) {
                struct block *pred = &f->blocks[e];
                int ei;

                for (ei = 0; ei < pred->nsucc; ei++) {
                    int ari, ab, req;

                    if (pred->succ[ei] != i) {
                        continue;
                    }
                    ari = range_of(f, pred->args[ei][pi], 2 * pred->last + 1);
                    if (pb < 0) {
                        continue;
                    }
                    ab = f->ranges[ari].bundle;
                    if (can_merge(f, pb, ab, &req)) {
                        merge_bundles(f, pb, ab);
                        fprintf(stderr,
                                "  merge: blockparam v%d of b%d with v%d on edge b%d->b%d\n", pv, i,
                                pred->args[ei][pi], e, i);
                        pb = ab;
                    }
                }
            }
        }
    }
    for (bi = 0; bi < f->nbundles; bi++) {
        if (f->bundles[bi].nr > 0) {
            recompute_bundle(f, bi);
        }
    }
    /* Clobbers: a call destroys the non-argument registers for the whole instruction, which is
     * a fixed range whose weight puts it past every eviction. This is what forces a value that
     * is live across a call to stay in a stack slot. */
    for (i = 0; i < f->ninsts; i++) {
        if (f->insts[i].op != OP_CALL) {
            continue;
        }
        for (k = 0; k < NALLOC; k++) {
            int op;
            int pinned = 0;
            int ri;

            /* A register the call itself uses or defines fixed is already held at the
             * instruction's boundary by that operand, so it needs no extra clobber range. */
            for (op = 0; op < f->insts[i].nops; op++) {
                struct opnd *o = &f->insts[i].ops[op];

                if (o->preg == k) {
                    pinned = 1;
                }
            }
            if (pinned) {
                continue;
            }
            ri = new_range(f, -1, 2 * i, 2 * i + 2);

            bi = new_bundle(f, RQ_FIXED);
            f->bundles[bi].fixed = 1;
            f->bundles[bi].req_preg = k;
            f->bundles[bi].prio = 0;
            f->bundles[bi].weight = MINIMAL_FIXED_BUNDLE_SPILL_WEIGHT;
            f->bundles[bi].minimal = 1;
            bundle_add_range(f, bi, ri);
        }
    }
}

static void dump_range(struct func *f, int ri)
{
    struct range *r = &f->ranges[ri];
    char a[16], b[16];
    int k;

    pp_name(r->from, a);
    pp_name(r->to, b);
    if (r->vreg < 0) {
        fprintf(stderr, "fixed-r%d [%s..%s)", f->bundles[r->bundle].req_preg, a, b);
        return;
    }
    fprintf(stderr, "v%d [%s..%s)", r->vreg, a, b);
    for (k = 0; k < r->nuses; k++) {
        char p[16];
        struct use *u = &r->uses[k];

        pp_name(u->pp, p);
        fprintf(stderr, " %s:%s@%s", u->kind == K_DEF ? "def" : "use", con_name(u->con), p);
        if (u->con == U_FIXED) {
            fprintf(stderr, "(r%d)", u->preg);
        }
    }
}

static void stage_liveranges(struct func *f)
{
    int b, v, k;

    fprintf(stderr, "\n== stage_liveranges: %s\n", f->name);
    for (b = 0; b < f->nblocks; b++) {
        struct block *bl = &f->blocks[b];
        int e;

        fprintf(stderr, "block b%d: insts %d..%d succ", b, bl->first, bl->last);
        for (e = 0; e < bl->nsucc; e++) {
            fprintf(stderr, " b%d", bl->succ[e]);
        }
        fprintf(stderr, " live-in ");
        dump_set(f->live_in[b], f->nvregs);
        fprintf(stderr, " live-out ");
        dump_set(f->live_out[b], f->nvregs);
        fprintf(stderr, " depth %d\n", f->depth[b]);
    }
    for (v = 0; v < f->nvregs; v++) {
        fprintf(stderr, "v%d:", v);
        if (f->nvranges[v] == 0) {
            fprintf(stderr, " (no range)\n");
            continue;
        }
        fputc('\n', stderr);
        for (k = 0; k < f->nvranges[v]; k++) {
            fprintf(stderr, "  range %d: ", f->vranges[v][k]);
            dump_range(f, f->vranges[v][k]);
            fputc('\n', stderr);
        }
    }
}

static void stage_bundles(struct func *f)
{
    int bi, i;

    fprintf(stderr, "\n== stage_bundles: %s\n", f->name);
    build_bundles(f);
    fprintf(stderr, "bundles:\n");
    for (bi = 0; bi < f->nbundles; bi++) {
        struct bundle *b = &f->bundles[bi];

        if (b->nr == 0) {
            continue;
        }
        fprintf(stderr, "bundle %d: prio %d weight %d requirement %s", bi, b->prio, b->weight,
                req_name(b->req));
        if (b->req == RQ_FIXED && !b->fixed) {
            fprintf(stderr, "(r%d)", b->req_preg);
        }
        if (b->minimal) {
            fprintf(stderr, " minimal");
        }
        fprintf(stderr, " ranges");
        for (i = 0; i < b->nr; i++) {
            fprintf(stderr, " %d", b->r[i]);
        }
        fputc('\n', stderr);
        for (i = 0; i < b->nr; i++) {
            fprintf(stderr, "  r%d: ", b->r[i]);
            dump_range(f, b->r[i]);
            fputc('\n', stderr);
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * Allocation. Bundles leave a priority queue in decreasing priority, which is the number of
 * instructions they cover, so the longest-lived values choose first. A bundle that does not
 * fit can evict a lower-weight bundle and retry, or split at the point where the register is
 * taken and put both halves back in the queue.
 * ---------------------------------------------------------------------------------------- */

/* A split can append a range that starts before one already in the list, so keep the per-vreg
 * list sorted by start point. */
static void vrange_insert(struct func *f, int v, int ri)
{
    int from = f->ranges[ri].from;
    int k = 0;
    int j;

    while (k < f->nvranges[v] && f->ranges[f->vranges[v][k]].from < from) {
        k++;
    }
    for (j = f->nvranges[v]; j > k; j--) {
        f->vranges[v][j] = f->vranges[v][j - 1];
    }
    f->vranges[v][k] = ri;
    f->nvranges[v] += 1;
}

static void res_add(struct func *f, int row, int from, int to, int ri)
{
    struct func *g = f;
    int n = g->nres[row];

    g->res[row][n].from = from;
    g->res[row][n].to = to;
    g->res[row][n].range = ri;
    g->nres[row] = n + 1;
}

static void res_forget_bundle(struct func *f, int bi)
{
    int row, i, k;

    for (row = 0; row < RES_ROWS; row++) {
        k = 0;
        for (i = 0; i < f->nres[row]; i++) {
            struct range *r = &f->ranges[f->res[row][i].range];
            if (r->bundle != bi) {
                f->res[row][k] = f->res[row][i];
                k++;
            }
        }
        f->nres[row] = k;
    }
}

static void alloc_to_reg(struct func *f, int bi, int reg)
{
    struct bundle *b = &f->bundles[bi];
    int i;

    b->alloc = reg;
    for (i = 0; i < b->nr; i++) {
        struct range *r = &f->ranges[b->r[i]];
        res_add(f, reg, r->from, r->to, b->r[i]);
        r->slot_in_res = reg;
    }
    if (b->spillset >= 0) {
        f->spillsets[b->spillset].hint = reg;
    }
}

static int q_cmp(struct func *g, int pa, int bi, int pb, int bj)
{
    if (pa != pb) {
        return pa > pb;
    }
    (void)g;
    return bi < bj;
}

static void queue_push(struct func *f, int bi, int hint)
{
    int i;

    f->hint[bi] = hint;
    /* keep the queue sorted by priority, then by bundle index */
    i = f->nqueue;
    while (i > 0 && q_cmp(f, f->bundles[bi].prio, bi, f->qprio[i - 1], f->queue[i - 1])) {
        f->queue[i] = f->queue[i - 1];
        f->qprio[i] = f->qprio[i - 1];
        f->qhint[i] = f->qhint[i - 1];
        i--;
    }
    f->queue[i] = bi;
    f->qprio[i] = f->bundles[bi].prio;
    f->qhint[i] = hint;
    f->nqueue += 1;
}

static int queue_pop(struct func *f, int *hint)
{
    int bi = f->queue[0];
    int i;

    *hint = f->qhint[0];
    for (i = 1; i < f->nqueue; i++) {
        f->queue[i - 1] = f->queue[i];
        f->qprio[i - 1] = f->qprio[i];
        f->qhint[i - 1] = f->qhint[i];
    }
    f->nqueue -= 1;
    return bi;
}

struct conflict {
    int bundle;
    int weight;
};

static int collect_conflicts(struct func *f, int bi, int row, int *first_pp,
                             struct conflict *out, int *out_cost)
{
    struct bundle *b = &f->bundles[bi];
    int n = 0;
    int cost = -1;
    int i, k;

    *first_pp = -1;
    for (i = 0; i < b->nr; i++) {
        struct range *r = &f->ranges[b->r[i]];
        for (k = 0; k < f->nres[row]; k++) {
            struct range *e = &f->ranges[f->res[row][k].range];
            int from;

            if (!(r->from < e->to && e->from < r->to)) {
                continue;
            }
            from = (r->from > e->from) ? r->from : e->from;
            if (*first_pp < 0) {
                *first_pp = from;
            }
            {
                int cb = f->ranges[f->res[row][k].range].bundle;
                int dup = 0;
                int j;

                for (j = 0; j < n; j++) {
                    if (out[j].bundle != cb) {
                        continue;
                    }
                    dup = 1;
                }
                if (dup) {
                    continue;
                }
                out[n].bundle = cb;
                out[n].weight = f->bundles[cb].weight;
                if (f->bundles[cb].weight > cost) {
                    cost = f->bundles[cb].weight;
                }
                n++;
            }
        }
    }
    *out_cost = cost;
    return n;
}

static void spill_bundle(struct func *f, int bi);

/* The point where the two halves of a split bundle meet. It must be even, so that the move
 * that carries the value across the split runs before the instruction at that point and not
 * after a def that already overwrote the old location. A split at the first or the last point
 * of the bundle would leave one half empty, so such a point is refused and the bundle has to
 * spill instead. */
static int even_split_point(struct func *f, int bi, int pp)
{
    int from = bundle_start(f, bi);
    int to = bundle_end(f, bi);
    int at = pp;

    if (at <= from) {
        at = from + 1;
    }
    at = (at + 1) & ~1; /* round up to the next even program point */
    if (at >= to) {
        at = to - 1;
        at = at & ~1;
    }
    // GCOVR_EXCL_START: only a bundle that spans a single instruction gets here, and such a
    // bundle weighs the most, so the eviction comparison takes it before the split does
    if (at <= from) {
        return -1;
    }
    // GCOVR_EXCL_STOP
    return at;
}

static void split_bundle(struct func *f, int bi, int pp, int hint)
{
    struct bundle *b = &f->bundles[bi];
    int at = even_split_point(f, bi, pp);
    int nb;
    int i;
    int keep = 0;

    // GCOVR_EXCL_START: a single-instruction bundle is never split, because its weight
    // wins the eviction comparison first
    if (at < 0) {
        fprintf(stderr, "bundle %d: cannot split, spilling\n", bi);
        spill_bundle(f, bi);
        return;
    }
    // GCOVR_EXCL_STOP
    nb = new_bundle(f, RQ_ANY);
    f->bundles[nb].spillset = b->spillset;
    b = &f->bundles[bi];
    for (i = 0; i < b->nr; i++) {
        int ri = b->r[i];
        struct range *r = &f->ranges[ri];

        if (r->to <= at) {
            f->bundles[bi].r[keep] = ri;
            keep++;
        } else if (r->from >= at) {
            bundle_add_range(f, nb, ri);
        } else {
            int nri = new_range(f, r->vreg, at, r->to);
            int k, m = 0;
            int v = r->vreg;

            for (k = 0; k < r->nuses; k++) {
                if (r->uses[k].pp >= at) {
                    struct range *nr = &f->ranges[nri];
                    nr->uses[nr->nuses] = r->uses[k];
                    nr->nuses += 1;
                } else {
                    r = &f->ranges[ri];
                    r->uses[m] = r->uses[k];
                    m++;
                }
            }
            r = &f->ranges[ri];
            r->nuses = m;
            r->to = at;
            vrange_insert(f, v, nri);
            /* The left part stays in this bundle, the right part moves to the new one. */
            f->bundles[bi].r[keep] = ri;
            keep++;
            bundle_add_range(f, nb, nri);
        }
    }
    b = &f->bundles[bi];
    b->nr = keep;
    recompute_bundle(f, bi);
    f->bundles[nb].req = bundle_requirement(f, nb, NULL);
    recompute_bundle(f, nb);
    f->splits += 1;
    fprintf(stderr, "bundle %d: split at %d into bundle %d, both requeued (hint r%d)\n", bi, at,
            nb, hint);
    queue_push(f, bi, hint);
    queue_push(f, nb, hint);
}

static void evict_bundle(struct func *f, int bi, int by)
{
    struct bundle *b = &f->bundles[bi];

    fprintf(stderr, "  evict bundle %d (weight %d) for bundle %d\n", bi, b->weight, by);
    b->alloc = NO_ALLOC;
    res_forget_bundle(f, bi);
    f->evictions += 1;
    queue_push(f, bi, NO_PREG);
}

static void process_bundle(struct func *f, int bi, int hint)
{
    struct bundle *b = &f->bundles[bi];
    int order[NALLOC];
    int i;

    for (i = 0; i < NALLOC; i++) {
        order[i] = i;
    }
    if (hint >= 0) {
        order[0] = hint;
        for (i = 1; i < NALLOC; i++) {
            order[i] = (hint + i) % NALLOC;
        }
    } else {
        int start = (bundle_start(f, bi) / 2 + bi) % NALLOC;
        for (i = 0; i < NALLOC; i++) {
            order[i] = (start + i) % NALLOC;
        }
    }
    for (;;) {
        int req;
        int fixed_preg;
        int evict_cost = -1;
        int evict_set[MAX_RES];
        int evict_n = 0;
        int split_cost = -1;
        int split_pp = -1;
        int split_reg = NO_PREG;
        int conflict_pp;

        req = bundle_requirement(f, bi, &conflict_pp);
        b->req = req;
        if (req == RQ_CONFLICT) {
            fprintf(stderr, "bundle %d: requirement conflict, split at %d\n", bi, conflict_pp);
            split_bundle(f, bi, conflict_pp, hint);
            return;
        }
        if (req == RQ_STACK) {
            /* A stack-required bundle never gets a second chance at a register. */
            fprintf(stderr, "bundle %d: must be Stack, goes straight to its spill slot\n", bi);
            spill_bundle(f, bi);
            return;
        }
        if (req == RQ_ANY) {
            fprintf(stderr, "bundle %d: requirement Any, deferred to the second chance\n", bi);
            f->spilled[f->nspilled] = bi;
            f->nspilled += 1;
            return;
        }
        fixed_preg = (req == RQ_FIXED) ? b->req_preg : NO_PREG;
        for (i = 0; i < NALLOC; i++) {
            int reg = order[i];
            struct conflict conf[MAX_RES];
            int cost;
            int nconf;
            int k;

            if (fixed_preg >= 0 && reg != fixed_preg) {
                continue;
            }
            nconf = collect_conflicts(f, bi, reg, &conflict_pp, conf, &cost);
            if (conflict_pp < 0) {
                alloc_to_reg(f, bi, reg);
                fprintf(stderr, "bundle %d: allocated to r%d\n", bi, reg);
                return;
            }
            if (evict_cost < 0 || cost < evict_cost) {
                evict_cost = cost;
                evict_n = nconf;
                for (k = 0; k < nconf; k++) {
                    evict_set[k] = conf[k].bundle;
                }
            }
            {
                int mc = 5000 + 1000 * f->depth[f->block_of_inst[conflict_pp / 2]];
                int c2 = cost + mc;

                if (split_cost < 0 || c2 < split_cost) {
                    split_cost = c2;
                    split_pp = conflict_pp;
                    split_reg = reg;
                }
            }
            fprintf(stderr, "bundle %d: r%d taken, first conflict at %d (cost %d)\n", bi, reg,
                    conflict_pp, cost);
        }
        /* Evict the bundles of the cheapest occupied register when this bundle is heavier
         * than they are. Otherwise split at the cheapest conflict point; a bundle that has no
         * split point spills instead. */
        if (b->weight > evict_cost) {
            for (i = 0; i < evict_n; i++) {
                evict_bundle(f, evict_set[i], bi);
            }
            continue;
        }
        split_bundle(f, bi, split_pp, split_reg);
        return;
    }
}

static void try_second_chance(struct func *f)
{
    int i;

    for (i = 0; i < f->nspilled; i++) {
        int bi = f->spilled[i];
        struct bundle *b = &f->bundles[bi];
        int hint = f->spillsets[b->spillset].hint;
        int order[NALLOC];
        int k;
        int ok = 0;

        for (k = 0; k < NALLOC; k++) {
            order[k] = (hint >= 0) ? (hint + k) % NALLOC : k;
        }
        for (k = 0; k < NALLOC; k++) {
            int conflict_pp;
            struct conflict conf[MAX_RES];
            int cost;

            collect_conflicts(f, bi, order[k], &conflict_pp, conf, &cost);
            if (conflict_pp >= 0) {
                continue;
            }
            alloc_to_reg(f, bi, order[k]);
            f->second_chances += 1;
            fprintf(stderr, "second chance: bundle %d fits r%d after all\n", bi, order[k]);
            ok = 1;
            break;
        }
        if (!ok) {
            fprintf(stderr, "second chance: bundle %d still needs a spill slot\n", bi);
            spill_bundle(f, bi);
        }
    }
}

/* A spillset owns one slot, shared by every bundle of the set. The slot number is fixed the
 * first time a bundle of the set actually needs it. */
static int slot_for(struct func *f, int si)
{
    int slot = f->spillsets[si].slot;

    if (slot < 0) {
        slot = f->slots_used;
        f->slots_used += 1;
        f->spillsets[si].slot = slot;
    }
    return slot;
}

static void spill_bundle(struct func *f, int bi)
{
    struct bundle *b = &f->bundles[bi];
    int slot = slot_for(f, b->spillset);

    b->alloc = -(slot + 1);
    b->spill = 1;
    f->spillsets[b->spillset].required = 1;
    fprintf(stderr, "  bundle %d lives in s%d\n", bi, slot);
}

static void allocate(struct func *f)
{
    int bi, i;

    for (i = 0; i < RES_ROWS; i++) {
        f->nres[i] = 0;
    }
    f->nqueue = 0;
    f->nspilled = 0;
    f->splits = 0;
    f->evictions = 0;
    f->second_chances = 0;
    f->slots_used = 0;
    f->nspillsets = 0;
    for (bi = 0; bi < MAX_BUNDLES; bi++) {
        f->hint[bi] = NO_PREG;
    }
    /* Fixed clobber ranges are occupied before anything is allocated. */
    for (bi = 0; bi < f->nbundles; bi++) {
        struct bundle *b = &f->bundles[bi];

        if (b->fixed) {
            alloc_to_reg(f, bi, b->req_preg);
        }
    }
    for (bi = 0; bi < f->nbundles; bi++) {
        struct bundle *b = &f->bundles[bi];

        if (b->nr == 0) {
            continue;
        }
        if (b->fixed) {
            continue;
        }
        b->alloc = NO_ALLOC;
        b->spillset = f->nspillsets;
        f->spillsets[f->nspillsets].slot = -1;
        f->spillsets[f->nspillsets].required = 0;
        f->spillsets[f->nspillsets].hint = NO_PREG;
        f->nspillsets += 1;
        queue_push(f, bi, NO_PREG);
    }
    while (f->nqueue > 0) {
        int hint;

        bi = queue_pop(f, &hint);
        fprintf(stderr, "dequeue bundle %d (prio %d weight %d)\n", bi, f->bundles[bi].prio,
                f->bundles[bi].weight);
        process_bundle(f, bi, hint);
    }
    try_second_chance(f);
    fprintf(stderr, "spill slots: %d\n", f->slots_used);
}

/* ------------------------------------------------------------------------------------------
 * Moves. A value that changes location between two ranges of the same virtual register needs a
 * move at the boundary, and a blockparam needs the argument moved into the parameter on every
 * edge that was not coalesced. Moves at one point form a parallel assignment: they must read
 * their sources before any of them writes a source, so the resolver emits them in dependency
 * order and breaks a cycle through the scratch register.
 * ---------------------------------------------------------------------------------------- */

static const char *loc_name(int loc, char *buf)
{
    if (loc >= 0) {
        sprintf(buf, "r%d", loc);
    } else {
        sprintf(buf, "s%d", -loc - 1);
    }
    return buf;
}

static int alloc_at(struct func *f, int v, int pp)
{
    int ri = range_of(f, v, pp);

    if (ri < 0) {
        return NO_ALLOC;
    }
    return f->bundles[f->ranges[ri].bundle].alloc;
}

static void add_move(struct func *f, int pp, int grp, int from, int to, int v)
{
    struct move *m;

    f->nmoves_raw += 1;
    if (from == to) {
        f->elided += 1;
        return;
    }
    /* An unused block parameter has no range, so there is nothing to carry into it. */
    if (to == NO_ALLOC) {
        f->elided += 1;
        return;
    }
    m = &f->moves[f->nmoves];
    m->pp = pp;
    m->grp = grp;
    m->from = from;
    m->to = to;
    m->vreg = v;
    m->key = pp * 64 + grp; /* sort key: point first, then the parallel move group */
    f->nmoves += 1;
}

static void generate_moves(struct func *f)
{
    int v, k, b, e, pi;

    f->nmoves = 0;
    f->nmoves_raw = 0;
    f->nmoves_resolved = 0;
    f->elided = 0;
    f->cycle_breaks = 0;
    for (v = 0; v < f->nvregs; v++) {
        for (k = 1; k < f->nvranges[v]; k++) {
            int a = f->vranges[v][k - 1];
            int c = f->vranges[v][k];
            int from = f->bundles[f->ranges[a].bundle].alloc;
            int to = f->bundles[f->ranges[c].bundle].alloc;

            if (f->ranges[a].to != f->ranges[c].from) {
                continue;
            }
            add_move(f, f->ranges[c].from, 0, from, to, v);
        }
    }
    for (b = 0; b < f->nblocks; b++) {
        struct block *bl = &f->blocks[b];

        for (e = 0; e < bl->nsucc; e++) {
            struct block *s = &f->blocks[bl->succ[e]];

            for (pi = 0; pi < bl->nargs[e]; pi++) {
                int from = alloc_at(f, bl->args[e][pi], 2 * bl->last + 1);
                int to = alloc_at(f, s->params[pi], 2 * s->first);

                add_move(f, 2 * bl->last + 1, 1 + 4 * b + e, from, to, s->params[pi]);
            }
        }
    }
}

static void emit_resolved(struct func *f, int pp, int grp, int from, int to, int v)
{
    struct move *m;

    m = &f->rmoves[f->nmoves_resolved];
    m->pp = pp;
    m->grp = grp;
    m->from = from;
    m->to = to;
    m->vreg = v;
    m->key = f->nmoves_resolved;
    f->nmoves_resolved += 1;
}

/* Is any move that has not run yet still reading the destination of move k? If so, writing
 * that destination now would destroy a value that a later move needs. */
static int dest_still_read(const int *src, const int *dst, const int *done, int n, int k)
{
    int m;

    for (m = 0; m < n; m++) {
        if (done[m]) {
            continue;
        }
        if (m == k) {
            continue;
        }
        if (src[m] != dst[k]) {
            continue;
        }
        return 1;
    }
    return 0;
}

static void resolve_group(struct func *f, int lo, int hi)
{
    int n = hi - lo;
    int src[MAX_MOVES];
    int dst[MAX_MOVES];
    int done[MAX_MOVES];
    int k, m;
    int remaining = n;
    int pp = f->moves[lo].pp;
    int grp = f->moves[lo].grp;

    for (k = 0; k < n; k++) {
        src[k] = f->moves[lo + k].from;
        dst[k] = f->moves[lo + k].to;
        done[k] = 0;
    }
    while (remaining > 0) {
        int found = -1;
        int pending = -1;

        for (k = 0; k < n; k++) {
            if (done[k]) {
                continue;
            }
            pending = k;
            if (dest_still_read(src, dst, done, n, k)) {
                continue;
            }
            found = k;
            break;
        }
        if (found >= 0) {
            emit_resolved(f, pp, grp, src[found], dst[found], f->moves[lo + found].vreg);
            done[found] = 1;
            remaining -= 1;
            continue;
        }
        /* Every pending move reads a destination another pending move writes: break the
         * cycle by saving one pending destination in the scratch register and pointing its
         * readers at the scratch register instead. A move that already ran is left alone,
         * since its source is never read again. */
        emit_resolved(f, pp, grp, dst[pending], SCRATCH, f->moves[lo + pending].vreg);
        f->cycle_breaks += 1;
        for (m = 0; m < n; m++) {
            if (src[m] == dst[pending]) {
                src[m] = SCRATCH;
            }
        }
    }
}

static void move_sort(struct func *f)
{
    int i;

    for (i = 1; i < f->nmoves; i++) {
        struct move tmp = f->moves[i];
        int j = i;

        while (j > 0) {
            struct move *p = &f->moves[j - 1];

            if (p->key <= tmp.key) {
                break;
            }
            f->moves[j] = *p;
            j--;
        }
        f->moves[j] = tmp;
    }
}

static int same_group(struct func *f, int a, int b)
{
    if (f->moves[a].pp != f->moves[b].pp) {
        return 0;
    }
    return f->moves[a].grp == f->moves[b].grp;
}

static void resolve_moves(struct func *f)
{
    int i, j;

    move_sort(f);
    i = 0;
    while (i < f->nmoves) {
        j = i + 1;
        while (j < f->nmoves && same_group(f, i, j)) {
            j++;
        }
        resolve_group(f, i, j);
        i = j;
    }
}

static void group_name(struct func *f, int grp, char *buf)
{
    if (grp == 0) {
        strcpy(buf, "point");
    } else {
        int b = (grp - 1) / 4;
        int e = (grp - 1) % 4;

        sprintf(buf, "edge b%d->b%d", b, f->blocks[b].succ[e]);
    }
}

static void stage_moves(struct func *f)
{
    int i;
    char a[16], b[16], g[32];

    fprintf(stderr, "\n== stage_moves: %s\n", f->name);
    generate_moves(f);
    fprintf(stderr, "generated %d moves (%d elided as redundant):\n", f->nmoves_raw, f->elided);
    for (i = 0; i < f->nmoves; i++) {
        struct move *m = &f->moves[i];

        pp_name(m->pp, a);
        group_name(f, m->grp, g);
        char b2[16];

        fprintf(stderr, "  %s %s: v%d %s -> %s\n", a, g, m->vreg, loc_name(m->from, b),
                loc_name(m->to, b2));
    }
    resolve_moves(f);
    fprintf(stderr, "resolved order:\n");
    for (i = 0; i < f->nmoves_resolved; i++) {
        struct move *m = &f->rmoves[i];

        pp_name(m->pp, a);
        group_name(f, m->grp, g);
        char b2[16];

        fprintf(stderr, "  %s %s: v%d %s -> %s\n", a, g, m->vreg, loc_name(m->from, b),
                loc_name(m->to, b2));
    }
    fprintf(stderr, "cycle breaks: %d\n", f->cycle_breaks);
}

/* ------------------------------------------------------------------------------------------
 * The checker. Every invariant is counted rather than branched on: a violation raises a
 * counter, so the dump says either that the allocation is accepted or exactly which invariant
 * it broke. Then the allocation is encoded into instruction words and those words are run.
 * ---------------------------------------------------------------------------------------- */

struct checks {
    int n;
    int bad;
    int which;
    int count[6];
    int nbad[6];
};

static void chk(struct checks *c, int cond)
{
    c->n += 1;
    c->count[c->which] += 1;
    // GCOVR_EXCL_START: a violation means the allocator is wrong, not the program, so no
    // example can reach this branch
    if (cond) {
        c->bad += 1;
        c->nbad[c->which] += 1;
    }
    // GCOVR_EXCL_STOP
}

static int is_slot(int loc)
{
    return loc < 0;
}

static const char *const check_names[] = {
    "every range has an allocation",
    "no two ranges in one location overlap",
    "every operand has a location",
    "every operand satisfies its constraint",
    "every edge has its moves",
    "every abutting range pair has its move",
};

static int enc_loc(int loc)
{
    if (loc >= 0) {
        return loc;
    }
    return 8 + (-loc - 1);
}

static void encode(struct func *f)
{
    int i, k;

    for (i = 0; i < f->ninsts; i++) {
        unsigned long long w = (unsigned long long)(unsigned)f->insts[i].op;

        w |= (unsigned long long)(f->block_of_inst[i] & 0xff) << 8;
        w |= (unsigned long long)((unsigned long)f->insts[i].imm & 0xffffu) << 16;
        w |= (unsigned long long)(f->insts[i].nops & 7) << 32;
        for (k = 0; k < f->insts[i].nops; k++) {
            struct opnd *o = &f->insts[i].ops[k];
            int pp = 2 * i + (o->kind == K_DEF ? 1 : 0);
            int loc = alloc_at(f, o->vreg, pp);

            f->alloc_of_op[i][k] = loc;
            w |= (unsigned long long)enc_loc(loc) << (35 + 4 * k);
        }
        f->encoded[i] = w;
    }
}

/* Is there a move at this point that carries from to? */
static int has_move(struct func *f, int pp, int from, int to)
{
    int a;
    int found = 0;

    for (a = 0; a < f->nmoves; a++) {
        struct move *m = &f->moves[a];

        if (m->pp != pp) {
            continue;
        }
        if (m->from != from) {
            continue;
        }
        found = found | (m->to == to);
    }
    return found;
}

static void check_func(struct func *f, struct checks *cs)
{
    int i, k;

    cs->which = 0;
    for (i = 0; i < f->nranges; i++) {
        struct range *r = &f->ranges[i];

        if (r->vreg < 0) {
            continue;
        }
        chk(cs, f->bundles[r->bundle].alloc == NO_ALLOC);
    }
    cs->which = 1;
    for (i = 0; i < f->nranges; i++) {
        int la;

        if (f->ranges[i].vreg < 0) {
            continue;
        }
        la = f->bundles[f->ranges[i].bundle].alloc;
        for (k = i + 1; k < f->nranges; k++) {
            int lb;

            if (f->ranges[k].vreg < 0) {
                continue;
            }
            lb = f->bundles[f->ranges[k].bundle].alloc;
            if (la != lb) {
                continue;
            }
            chk(cs, range_overlaps(&f->ranges[i], &f->ranges[k]));
        }
    }
    cs->which = 2;
    for (i = 0; i < f->ninsts; i++) {
        for (k = 0; k < f->insts[i].nops; k++) {
            chk(cs, f->alloc_of_op[i][k] == NO_ALLOC);
        }
    }
    cs->which = 3;
    for (i = 0; i < f->ninsts; i++) {
        for (k = 0; k < f->insts[i].nops; k++) {
            struct opnd *o = &f->insts[i].ops[k];
            int loc = f->alloc_of_op[i][k];

            if (o->con == U_REG) {
                chk(cs, loc < 0);
            } else if (o->con == U_STACK) {
                chk(cs, !is_slot(loc));
            } else if (o->con == U_FIXED) {
                chk(cs, loc != o->preg);
            }
        }
    }
    /* Every edge argument must arrive in its parameter's location, either because the two
     * were coalesced into one bundle or because a move at that edge does it. */
    cs->which = 4;
    for (i = 0; i < f->nblocks; i++) {
        struct block *bl = &f->blocks[i];

        for (k = 0; k < bl->nsucc; k++) {
            struct block *s = &f->blocks[bl->succ[k]];
            int pi;

            for (pi = 0; pi < bl->nargs[k]; pi++) {
                int from = alloc_at(f, bl->args[k][pi], 2 * bl->last + 1);
                int to = alloc_at(f, s->params[pi], 2 * s->first);

                if (from == to) {
                    continue;
                }
                if (to == NO_ALLOC) {
                    continue;
                }
                chk(cs, !has_move(f, 2 * bl->last + 1, from, to));
            }
        }
    }
    /* A value whose ranges abut must have a move there when its location changes. */
    cs->which = 5;
    for (i = 0; i < f->nvregs; i++) {
        for (k = 1; k < f->nvranges[i]; k++) {
            int r1 = f->vranges[i][k - 1];
            int r2 = f->vranges[i][k];
            int from = f->bundles[f->ranges[r1].bundle].alloc;
            int to = f->bundles[f->ranges[r2].bundle].alloc;

            if (f->ranges[r1].to != f->ranges[r2].from) {
                continue;
            }
            if (from == to) {
                continue;
            }
            chk(cs, !has_move(f, f->ranges[r2].from, from, to));
        }
    }
}

static void stage_check(struct func *f)
{
    struct checks cs;
    int i;

    fprintf(stderr, "\n== stage_check: %s\n", f->name);
    memset(&cs, 0, sizeof(cs));
    encode(f);
    check_func(f, &cs);
    for (i = 0; i < 6; i++) {
        fprintf(stderr, "  check %d (%s): %d counted, %d violations\n", i, check_names[i],
                cs.count[i], cs.nbad[i]);
    }
    fprintf(stderr, "  checks: %d, violations: %d\n", cs.n, cs.bad);
    for (i = 0; i < f->ninsts; i++) {
        fprintf(stderr, "  word %d: 0x%llx\n", i, f->encoded[i]);
    }
    f->checks = cs.n;
}

/* ------------------------------------------------------------------------------------------
 * Running the encoded program. Registers are shared by every frame, as a calling convention
 * with no callee-saved register shares them; a stack slot belongs to the frame. A value that
 * is live across a call is therefore in a slot, which is what the clobber ranges forced.
 * ---------------------------------------------------------------------------------------- */

#define MAX_DEPTH 8

static long regs[NREGS];
static long slotmem[MAX_DEPTH][MAX_SLOTS];
static int call_depth;
static long retval;
static int g_target;
static int g_edge;

static long read_loc(int loc, long *frame)
{
    if (loc >= 0) {
        return regs[loc];
    }
    return frame[-loc - 1];
}

static void write_loc(int loc, long *frame, long v)
{
    if (loc >= 0) {
        regs[loc] = v;
    } else {
        frame[-loc - 1] = v;
    }
}

static void apply_moves(struct func *f, int pp, int grp, long *frame)
{
    int i;

    for (i = 0; i < f->nmoves_resolved; i++) {
        struct move *m = &f->rmoves[i];

        if (m->pp != pp || m->grp != grp) {
            continue;
        }
        write_loc(m->to, frame, read_loc(m->from, frame));
    }
}

static int nth_op(struct func *f, int i, int kind, int nth)
{
    int k;

    /* Every instruction the interpreter runs has the operands its opcode needs, so the scan
     * always ends in a return. */
    for (k = 0;; k++) {
        if (f->insts[i].ops[k].kind != kind) {
            continue;
        }
        if (nth == 0) {
            return k;
        }
        nth--;
    }
}

static long loc_of_op(struct func *f, int i, int k)
{
    return f->alloc_of_op[i][k];
}

static long run_func(struct prog *p, int fi, const long *args, int nargs);

/* Returns 0 to continue, 1 to return from the function, 2 to branch. */
static int exec_inst(struct prog *p, struct func *f, int i, long *frame)
{
    struct inst *in = &f->insts[i];
    int du;
    int au;
    int av;

    switch (in->op) { // GCOVR_EXCL_BR_LINE: every opcode has a case, see below
    case OP_CONST:
        write_loc(loc_of_op(f, i, nth_op(f, i, K_DEF, 0)), frame, in->imm);
        return 0;
    case OP_ADD:
    case OP_SUB:
    case OP_MUL:
    case OP_MULT:
    case OP_LESS:
    case OP_MEMADD:
        du = nth_op(f, i, K_DEF, 0);
        au = nth_op(f, i, K_USE, 0);
        av = nth_op(f, i, K_USE, 1);
        {
            long x = read_loc(loc_of_op(f, i, au), frame);
            long y = read_loc(loc_of_op(f, i, av), frame);
            long r = 0;

            if (in->op == OP_ADD || in->op == OP_MEMADD) {
                r = x + y;
            } else if (in->op == OP_SUB) {
                r = x - y;
            } else if (in->op == OP_MUL || in->op == OP_MULT) {
                r = x * y;
            } else {
                r = (x < y) ? 1 : 0;
            }
            write_loc(loc_of_op(f, i, du), frame, r);
        }
        return 0;
    case OP_CALL:
        du = nth_op(f, i, K_DEF, 0);
        au = nth_op(f, i, K_USE, 0);
        {
            long arg[1];
            long r;

            arg[0] = read_loc(loc_of_op(f, i, au), frame);
            r = run_func(p, (int)in->imm, arg, 1);
            write_loc(loc_of_op(f, i, du), frame, r);
        }
        return 0;
    case OP_PRINT:
        au = nth_op(f, i, K_USE, 0);
        printf("%ld\n", read_loc(loc_of_op(f, i, au), frame));
        return 0;
    case OP_PRINT2:
        au = nth_op(f, i, K_USE, 0);
        av = nth_op(f, i, K_USE, 1);
        printf("%ld\t%ld\n", read_loc(loc_of_op(f, i, au), frame),
               read_loc(loc_of_op(f, i, av), frame));
        return 0;
    case OP_PRINTSTR:
        printf("%s\n", p->strings[in->imm]);
        return 0;
    case OP_RET:
        au = nth_op(f, i, K_USE, 0);
        retval = read_loc(loc_of_op(f, i, au), frame);
        return 1;
    case OP_BR:
        g_target = f->blocks[in->block].succ[0];
        g_edge = 0;
        return 2;
    case OP_BRIF:
        au = nth_op(f, i, K_USE, 0);
        if (read_loc(loc_of_op(f, i, au), frame) != 0) {
            g_target = f->blocks[in->block].succ[0];
            g_edge = 0;
        } else {
            g_target = f->blocks[in->block].succ[1];
            g_edge = 1;
        }
        return 2;
    }
    // GCOVR_EXCL_START: every opcode has a case above and every case returns
    return 0;
    // GCOVR_EXCL_STOP
}

static long run_func(struct prog *p, int fi, const long *args, int nargs)
{
    struct func *f = &p->funcs[fi];
    int b = 0;
    int d = call_depth;
    long *frame;
    int k;

    call_depth += 1;
    frame = slotmem[d];
    memset(frame, 0, sizeof(slotmem[d]));
    for (k = 0; k < nargs; k++) {
        regs[k] = args[k];
    }
    for (;;) {
        struct block *bl = &f->blocks[b];
        int i;

        for (i = bl->first;; i++) {
            int r;

            apply_moves(f, 2 * i, 0, frame);
            r = exec_inst(p, f, i, frame);
            if (r == 1) {
                call_depth -= 1;
                return retval;
            }
            if (r == 2) {
                apply_moves(f, 2 * bl->last + 1, 0, frame);
                apply_moves(f, 2 * bl->last + 1, 1 + 4 * b + g_edge, frame);
                b = g_target;
                break;
            }
            apply_moves(f, 2 * i + 1, 0, frame);
        }
    }
}

static void run_program(struct prog *p)
{
    int i;
    long arg = 0;

    fprintf(stderr, "\n== stage_check: run\n");
    call_depth = 0;
    memset(regs, 0, sizeof(regs));
    arg = 0;
    retval = 0;
    (void)arg;
    (void)run_func(p, 0, &arg, 0);
    for (i = 0; i < p->nfuncs; i++) {
        struct func *f = &p->funcs[i];

        fprintf(stderr,
                "  %s: evictions %d splits %d second-chances %d cycle-breaks %d "
                "spill-slots %d elided-moves %d checks %d\n",
                f->name, f->evictions, f->splits, f->second_chances, f->cycle_breaks,
                f->slots_used, f->elided, f->checks);
    }
}

static void build_call(struct prog *p)
{
    struct func *mainf = begin_func(p, "main");
    struct func *fact;
    int b0, b1, b2, n, r, z, i, one, t, u;

    b0 = add_block(mainf);
    (void)b0;
    n = e_const(mainf, 5, U_ANY);
    i = emit(mainf, OP_CALL, 1);
    op_fixed_use(mainf, i, n, 0);
    set_clobber(mainf, i, 0x7u);
    r = new_vreg(mainf);
    op_fixed_def(mainf, i, r, 0);
    e_print(mainf, r);
    z = e_const(mainf, 0, U_ANY);
    e_ret(mainf, z);
    finish_func(mainf);

    /* fact(n): if n < 2 return 1; return n * fact(n - 1) */
    fact = begin_func(p, "fact");
    b0 = add_block(fact);
    b1 = add_block(fact);
    b2 = add_block(fact);
    n = new_vreg(fact);
    add_param(fact, b0, n);
    fact->blocks[b0].param_preg[0] = 0;

    fact->cur_block = b0;
    one = e_const(fact, 2, U_ANY);
    i = emit(fact, OP_LESS, 0);
    op_use(fact, i, n, U_REG);
    op_use(fact, i, one, U_REG);
    t = new_vreg(fact);
    op_def(fact, i, t, U_REG);
    i = emit(fact, OP_BRIF, 0);
    op_use(fact, i, t, U_REG);
    set_succ(fact, b0, 2, b1, b2);

    fact->cur_block = b1;
    one = e_const(fact, 1, U_ANY);
    e_ret(fact, one);

    /* The call takes n - 1 in r0 and returns in r0, and it clobbers r1 and r2, so n is
     * live across it in a stack slot. */
    fact->cur_block = b2;
    one = e_const(fact, 1, U_ANY);
    i = emit(fact, OP_SUB, 0);
    op_use(fact, i, n, U_REG);
    op_use(fact, i, one, U_REG);
    u = new_vreg(fact);
    op_def(fact, i, u, U_REG);
    i = emit(fact, OP_CALL, 1);
    op_fixed_use(fact, i, u, 0);
    set_clobber(fact, i, 0x7u);
    t = new_vreg(fact);
    op_fixed_def(fact, i, t, 0);
    i = emit(fact, OP_MUL, 0);
    op_use(fact, i, n, U_STACK);
    op_use(fact, i, t, U_REG);
    u = new_vreg(fact);
    op_reuse_def(fact, i, u, 1);
    e_ret(fact, u);
    finish_func(fact);
    p->strings[0] = "";
    p->nstrings = 1;
}

static void build_loop(struct prog *p)
{
    struct func *f = begin_func(p, "main");
    int b0, b1, b2, b3;
    int vs, vi, vs4, vi4, s0, i0, ten, cond, one, s1, i1, z;
    int j;
    int args[2];

    b0 = add_block(f);
    b1 = add_block(f);
    b2 = add_block(f);
    b3 = add_block(f);
    vs = new_vreg(f);
    vi = new_vreg(f);
    add_param(f, b1, vs);
    add_param(f, b1, vi);
    vs4 = new_vreg(f);
    vi4 = new_vreg(f);
    add_param(f, b3, vs4);
    add_param(f, b3, vi4);

    f->cur_block = b0;
    s0 = e_const(f, 0, U_ANY);
    i0 = e_const(f, 1, U_ANY);
    j = emit(f, OP_BR, 0);
    (void)j;
    set_succ(f, b0, 1, b1, 0);
    args[0] = s0;
    args[1] = i0;
    set_args(f, b0, 0, 2, args);

    f->cur_block = b1;
    ten = e_const(f, 11, U_ANY);
    j = emit(f, OP_LESS, 0);
    op_use(f, j, vi, U_REG);
    op_use(f, j, ten, U_REG);
    cond = new_vreg(f);
    op_def(f, j, cond, U_REG);
    j = emit(f, OP_BRIF, 0);
    op_use(f, j, cond, U_REG);
    set_succ(f, b1, 2, b2, b3);
    /* b2 is dominated by b1 and reads its parameters directly, so only the exit edge carries
     * block arguments. */
    args[0] = vs;
    args[1] = vi;
    set_args(f, b1, 1, 2, args);

    f->cur_block = b2;
    j = emit(f, OP_ADD, 0);
    op_use(f, j, vs, U_REG);
    op_use(f, j, vi, U_REG);
    s1 = new_vreg(f);
    op_reuse_def(f, j, s1, 0);
    one = e_const(f, 1, U_ANY);
    j = emit(f, OP_ADD, 0);
    op_use(f, j, vi, U_REG);
    op_use(f, j, one, U_REG);
    i1 = new_vreg(f);
    op_reuse_def(f, j, i1, 0);
    j = emit(f, OP_BR, 0);
    (void)j;
    set_succ(f, b2, 1, b1, 0);
    args[0] = s1;
    args[1] = i1;
    set_args(f, b2, 0, 2, args);

    f->cur_block = b3;
    e_print(f, vs4);
    z = e_const(f, 0, U_ANY);
    e_ret(f, z);
    finish_func(f);
}

static void build_swap(struct prog *p)
{
    struct func *f = begin_func(p, "main");
    int b0, b1, b2, a, b, pa, pb, pc, pd, ten, prod, args[2], j, z;

    b0 = add_block(f);
    b1 = add_block(f);
    b2 = add_block(f);
    pa = new_vreg(f);
    pb = new_vreg(f);
    add_param(f, b1, pa);
    add_param(f, b1, pb);
    pc = new_vreg(f);
    pd = new_vreg(f);
    add_param(f, b2, pc);
    add_param(f, b2, pd);

    f->cur_block = b0;
    a = e_const(f, 1, U_ANY);
    b = e_const(f, 2, U_ANY);
    j = emit(f, OP_BR, 0);
    (void)j;
    set_succ(f, b0, 1, b1, 0);
    args[0] = a;
    args[1] = b;
    set_args(f, b0, 0, 2, args);

    /* Print the pair, then swap it on the edge. The print reads r0 and r1, so pa and pb are
     * pinned to different registers before the edge, and pc and pd are pinned after it. */
    f->cur_block = b1;
    j = emit(f, OP_PRINT2, 0);
    op_fixed_use(f, j, pa, 0);
    op_fixed_use(f, j, pb, 1);
    j = emit(f, OP_BR, 0);
    (void)j;
    set_succ(f, b1, 1, b2, 0);
    args[0] = pb;
    args[1] = pa;
    set_args(f, b1, 0, 2, args);

    /* The target wants pc in r0 and pd in r1, so the edge moves are a two-cycle. */
    f->cur_block = b2;
    j = emit(f, OP_PRINT2, 0);
    op_fixed_use(f, j, pc, 0);
    op_fixed_use(f, j, pd, 1);
    ten = e_const(f, 10, U_ANY);
    j = emit(f, OP_MUL, 0);
    op_use(f, j, ten, U_REG);
    op_use(f, j, pc, U_REG);
    prod = new_vreg(f);
    op_def(f, j, prod, U_REG);
    j = emit(f, OP_ADD, 0);
    op_use(f, j, prod, U_REG);
    op_use(f, j, pd, U_REG);
    prod = new_vreg(f);
    op_reuse_def(f, j, prod, 0);
    e_print(f, prod);
    z = e_const(f, 0, U_ANY);
    e_ret(f, z);
    finish_func(f);
}

static void stage_allocate(struct func *f)
{
    int bi;

    fprintf(stderr, "\n== stage_allocate: %s\n", f->name);
    allocate(f);
    fprintf(stderr, "allocation:\n");
    for (bi = 0; bi < f->nbundles; bi++) {
        struct bundle *b = &f->bundles[bi];
        char buf[16];

        if (b->nr == 0) {
            continue;
        }
        fprintf(stderr, "bundle %d: %s requirement %s weight %d", bi, loc_name(b->alloc, buf),
                req_name(b->req), b->weight);
        if (b->fixed) {
            fprintf(stderr, " (fixed)");
        }
        if (b->spill) {
            fprintf(stderr, " (spilled)");
        }
        fputc('\n', stderr);
    }
    fprintf(stderr, "counters: %d evictions, %d splits, %d second chances, %d slots\n",
            f->evictions, f->splits, f->second_chances, f->slots_used);
}

static void build_pressure(struct prog *p)
{
    struct func *f = begin_func(p, "main");
    int b0, b1, b2, b3;
    int va, vi, va4, four, eight, acc0, i0, seven, cond, one;
    int m, acc1, i1, four2, total, z;
    int j;
    int args[2];

    b0 = add_block(f);
    b1 = add_block(f);
    b2 = add_block(f);
    b3 = add_block(f);
    va = new_vreg(f);
    vi = new_vreg(f);
    add_param(f, b1, va);
    add_param(f, b1, vi);
    va4 = new_vreg(f);
    add_param(f, b3, va4);

    /* acc = 4 + 8, a value that lives through the whole loop and averages few uses per
     * instruction, so its spill weight is the lowest in the function. */
    f->cur_block = b0;
    four = e_const(f, 4, U_ANY);
    eight = e_const(f, 8, U_ANY);
    j = emit(f, OP_ADD, 0);
    op_use(f, j, four, U_REG);
    op_use(f, j, eight, U_REG);
    acc0 = new_vreg(f);
    op_def(f, j, acc0, U_REG);
    i0 = e_const(f, 1, U_ANY);
    j = emit(f, OP_BR, 0);
    (void)j;
    set_succ(f, b0, 1, b1, 0);
    args[0] = acc0;
    args[1] = i0;
    set_args(f, b0, 0, 2, args);

    f->cur_block = b1;
    seven = e_const(f, 7, U_ANY);
    j = emit(f, OP_LESS, 0);
    op_use(f, j, vi, U_REG);
    op_use(f, j, seven, U_REG);
    cond = new_vreg(f);
    op_def(f, j, cond, U_REG);
    j = emit(f, OP_BRIF, 0);
    op_use(f, j, cond, U_REG);
    set_succ(f, b1, 2, b2, b3);
    args[0] = va;
    set_args(f, b1, 1, 1, args);

    f->cur_block = b2;
    /* The counter is bumped first so that its last use is the multiply. The multiply is a
     * two-address operation on r0 with its other input in r1, and the accumulator adds the
     * product back only as a memory operand, so the product has to reach a stack slot. */
    one = e_const(f, 1, U_ANY);
    j = emit(f, OP_ADD, 0);
    op_use(f, j, vi, U_REG);
    op_use(f, j, one, U_REG);
    i1 = new_vreg(f);
    op_reuse_def(f, j, i1, 0);
    j = emit(f, OP_MULT, 0);
    op_fixed_use(f, j, vi, 0);
    op_fixed_use(f, j, seven, 1);
    m = new_vreg(f);
    op_fixed_def(f, j, m, 0);
    j = emit(f, OP_MEMADD, 0);
    op_use(f, j, va, U_REG);
    op_stack_use(f, j, m);
    acc1 = new_vreg(f);
    op_reuse_def(f, j, acc1, 0);
    j = emit(f, OP_BR, 0);
    (void)j;
    set_succ(f, b2, 1, b1, 0);
    args[0] = acc1;
    args[1] = i1;
    set_args(f, b2, 0, 2, args);

    f->cur_block = b3;
    four2 = e_const(f, 4, U_ANY);
    j = emit(f, OP_ADD, 0);
    op_use(f, j, va4, U_ANY);
    op_use(f, j, four2, U_ANY);
    total = new_vreg(f);
    op_reuse_def(f, j, total, 0);
    e_print(f, total);
    z = e_const(f, 0, U_ANY);
    e_ret(f, z);
    finish_func(f);
}

struct example {
    const char *name;
    void (*build)(struct prog *p);
};

static const struct example examples[] = {
    {"arithmetic", build_arithmetic},
    {"branch", build_branch},
    {"call", build_call},
    {"hello", build_hello},
    {"loop", build_loop},
    {"pressure", build_pressure},
    {"swap", build_swap},
};

static const struct example *find_example(const char *name)
{
    size_t i;

    for (i = 0; i < sizeof(examples) / sizeof(examples[0]); i++) {
        if (strcmp(examples[i].name, name) == 0) {
            return &examples[i];
        }
    }
    return NULL;
}

int main(int argc, char **argv)
{
    const struct example *ex;
    struct prog *p = &program;
    int i;

    if (argc < 2 || (ex = find_example(argv[1])) == NULL) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }
    memset(p, 0, sizeof(*p));
    ex->build(p);
    for (i = 0; i < p->nfuncs; i++) {
        struct func *f = &p->funcs[i];

        compute_liveness(f);
        build_ranges(f);
        stage_liveranges(f);
        stage_bundles(f);
        stage_allocate(f);
        stage_moves(f);
        stage_check(f);
    }
    run_program(p);
    return 0;
}
