/*
 * luajc: a cut-down version of the LuaJ compiler, from Lua register bytecode to variables.
 *
 * The real luajc starts where Lua's compiler stops.  It takes a prototype of register
 * bytecode and rebuilds the variables that the registers held, inserting phi variables
 * where several predecessors reach a block with different values for one register, dropping
 * the phis that turn out to have a single value, and deciding which captured register needs
 * a shared read-write cell.  Only then does it emit code, in which every variable is a JVM
 * local.  This entry keeps that pipeline and replaces the JVM with a small stack code.
 *
 * Usage: ./a.out <example> [code.bin]
 *   Prints the program's output on stdout and the intermediate form after each stage on
 *   stderr.  No machine code is generated, so the code.bin argument is ignored.
 *
 * Stages:
 *   stage_bytecode  the hardcoded prototype, its blocks, and their edges
 *   stage_vars      one variable per register per pc, phis at block entries, phis removed
 *   stage_stack     stack code per block in which every variable is a slot or a phi copy
 *   stage_run       run the stack code, then print the counters
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------------------------------
 * Instruction shapes, from lopcodes.h of Lua 5.4
 *
 *   iABC   op:7  A:8  k:1  B:8  C:8
 *   iABx   op:7  A:8  Bx:17
 *   isJ    op:7  sJ:25
 *
 * luajc reads Lua 5.2 words, whose fields are narrower: its JMP carries sBx, and FORPREP
 * and FORLOOP carry a signed sBx.  This entry uses the 5.4 words, the same ones
 * distilled/puc-lua writes down, so that the arithmetic keeps the MMBIN that follows it.
 * ---------------------------------------------------------------------------------------- */

enum opcode {
    OP_MOVE = 0,
    OP_LOADK = 3,
    OP_GETUPVAL = 9,
    OP_SETUPVAL = 10,
    OP_ADD = 34,
    OP_SUB = 35,
    OP_MUL = 36,
    OP_MMBIN = 46,
    OP_JMP = 56,
    OP_EQ = 57,
    OP_LT = 58,
    OP_LE = 59,
    OP_TEST = 66,
    OP_CALL = 68,
    OP_RETURN = 70,
    OP_FORLOOP = 73,
    OP_FORPREP = 74,
    OP_CLOSURE = 79,
};

#define POS_A 7
#define POS_K 15
#define POS_B 16
#define POS_C 24
#define POS_BX 15
#define MAXARG_SJ ((1 << 25) - 1)
#define OFFSET_SJ (MAXARG_SJ >> 1)

#define GET_OP(i) ((int)((i) & 0x7f))
#define GET_A(i) ((int)(((i) >> POS_A) & 0xff))
#define GET_B(i) ((int)(((i) >> POS_B) & 0xff))
#define GET_C(i) ((int)(((i) >> POS_C) & 0xff))
#define GET_BX(i) ((int)((i) >> POS_BX))
#define GET_K(i) ((int)(((i) >> POS_K) & 1))
#define GET_SJ(i) ((int)((i) >> POS_A) - OFFSET_SJ)

#define ABC(op, a, b, c) \
    ((uint32_t)(op) | (uint32_t)(a) << POS_A | (uint32_t)(b) << POS_B | (uint32_t)(c) << POS_C)
#define ABX(op, a, bx) ((uint32_t)(op) | (uint32_t)(a) << POS_A | (uint32_t)(bx) << POS_BX)
#define SJ(op, j) ((uint32_t)(op) | (uint32_t)((j) + OFFSET_SJ) << POS_A)

static const char *const op_names[] = {
    [OP_MOVE] = "MOVE",         [OP_LOADK] = "LOADK",     [OP_GETUPVAL] = "GETUPVAL",
    [OP_SETUPVAL] = "SETUPVAL", [OP_ADD] = "ADD",         [OP_SUB] = "SUB",
    [OP_MUL] = "MUL",           [OP_MMBIN] = "MMBIN",     [OP_JMP] = "JMP",
    [OP_EQ] = "EQ",             [OP_LT] = "LT",           [OP_LE] = "LE",
    [OP_TEST] = "TEST",         [OP_CALL] = "CALL",       [OP_RETURN] = "RETURN",
    [OP_FORLOOP] = "FORLOOP",   [OP_FORPREP] = "FORPREP", [OP_CLOSURE] = "CLOSURE",
};

#define MAXPROTO 4
#define MAXCHILD 2
#define MAXCODE 32
#define MAXREG 8
#define MAXK 8
#define MAXUPS 2
#define MAXBLOCKS 16
#define MAXPRED 8
#define MAXSUCC 2
#define MAXVAR 512
#define MAXCELLS 64
#define MAXCLOSURES 64
#define MAXSTACK 32
#define MAXSCODE 256
#define MAXBIND 8

/* ------------------------------------------------------------------------------------------
 * Values and prototypes
 * ---------------------------------------------------------------------------------------- */

enum vtype { VT_NIL, VT_INT, VT_BOOL, VT_STR, VT_BUILTIN, VT_CLOSURE, VT_CELL };

struct cell;
struct closure;

struct value {
    enum vtype t;
    long long i;
    const char *s;
    struct cell *cell;
    struct closure *cl;
};

struct cell {
    struct value v;
};

struct closure {
    int proto;
    struct value ups[MAXUPS];
};

static struct value vnil(void)
{
    struct value v;
    v.t = VT_NIL;
    v.i = 0;
    v.s = "nil";
    v.cell = NULL;
    v.cl = NULL;
    return v;
}

struct proto {
    const char *name;
    const uint32_t *code;
    int ncode;
    const struct value *k;
    int nk;
    int nparams;
    int maxstack;
    int nups;
    const int *upidx; /* register of the enclosing function each upvalue captures */
    int nchild;
    const int *child; /* indices into the prototype table */
};

static struct proto G_protos[MAXPROTO];
static int G_nprotos;

/* Constant-table entries, written as initializers. */
#define VI(n) { VT_INT, (n), NULL, NULL, NULL }
#define VS(s) { VT_STR, 0, (s), NULL, NULL }
#define VB(s) { VT_BUILTIN, 0, (s), NULL, NULL }
#define VTRUE { VT_BOOL, 1, "true", NULL, NULL }

/* ------------------------------------------------------------------------------------------
 * The hardcoded prototypes, one writer per example.  They are written the way a front end
 * would emit them for the example's program.lua, without constant folding: arithmetic stays
 * as ADD/SUB/MUL, while real luac would have folded or used the immediate forms ADDI, LTI
 * and LOADI.
 * ---------------------------------------------------------------------------------------- */

/* hello: print("Hello, world!"), 2 registers */
static const uint32_t code_hello[] = {
    ABX(OP_LOADK, 0, 0), ABX(OP_LOADK, 1, 1), ABC(OP_CALL, 0, 2, 1), ABC(OP_RETURN, 0, 1, 1),
};
static const struct value k_hello[] = { VB("print"), VS("Hello, world!") };

/* arithmetic: print((2 + 3) * 4 - 6), 2 registers */
static const uint32_t code_arithmetic[] = {
    ABX(OP_LOADK, 0, 0), ABX(OP_LOADK, 1, 1),  ABC(OP_ADD, 0, 0, 1), ABC(OP_MMBIN, 0, 1, 6),
    ABX(OP_LOADK, 1, 2), ABC(OP_MUL, 0, 0, 1),    ABC(OP_MMBIN, 0, 1, 8), ABX(OP_LOADK, 1, 3),
    ABC(OP_SUB, 0, 0, 1), ABC(OP_MMBIN, 0, 1, 7), ABC(OP_MOVE, 1, 0, 0), ABX(OP_LOADK, 0, 4),
    ABC(OP_CALL, 0, 2, 1), ABC(OP_RETURN, 0, 1, 1),
};
static const struct value k_arithmetic[] = { VI(2), VI(3), VI(4), VI(6), VB("print") };

/* branch: if a < b then print(b) else print(a) end, 4 registers */
static const uint32_t code_branch[] = {
    ABX(OP_LOADK, 0, 0), ABX(OP_LOADK, 1, 1), ABC(OP_LT, 0, 1, 0),
    SJ(OP_JMP, 4),       ABX(OP_LOADK, 2, 2),    ABC(OP_MOVE, 3, 1, 0),
    ABC(OP_CALL, 2, 2, 1), SJ(OP_JMP, 3),        ABX(OP_LOADK, 2, 2),
    ABC(OP_MOVE, 3, 0, 0), ABC(OP_CALL, 2, 2, 1), ABC(OP_RETURN, 2, 1, 1),
};
static const struct value k_branch[] = { VI(3), VI(5), VB("print") };

/* call: local function fact(n) ... end; print(fact(5)), 4 and 3 registers */
static const uint32_t code_call_main[] = {
    ABX(OP_CLOSURE, 0, 0), ABX(OP_LOADK, 1, 0), ABC(OP_CALL, 0, 2, 2),
    ABC(OP_MOVE, 2, 0, 0), ABX(OP_LOADK, 3, 1), ABC(OP_CALL, 3, 2, 1),
    ABC(OP_RETURN, 3, 1, 1),
};
static const struct value k_call_main[] = { VI(5), VB("print") };
static const uint32_t code_call_fact[] = {
    ABX(OP_LOADK, 1, 0),  ABC(OP_LT, 0, 1, 0),  SJ(OP_JMP, 2),
    ABX(OP_LOADK, 1, 1),  ABC(OP_RETURN, 1, 2, 0), ABC(OP_GETUPVAL, 1, 0, 0),
    ABX(OP_LOADK, 2, 1),  ABC(OP_SUB, 2, 0, 2), ABC(OP_MMBIN, 0, 2, 7),
    ABC(OP_CALL, 1, 2, 2), ABC(OP_MUL, 1, 0, 1), ABC(OP_MMBIN, 0, 1, 8),
    ABC(OP_RETURN, 1, 2, 0),
};
static const struct value k_call_fact[] = { VI(2), VI(1) };
static const int ups_call_fact[] = { 0 };
static const int child_call_main[] = { 1 };

/* loop: sum = 0; i = 1; while i < 11 do sum = sum + i; i = i + 1 end; print(sum) */
static const uint32_t code_loop[] = {
    ABX(OP_LOADK, 0, 0), ABX(OP_LOADK, 1, 1), ABX(OP_LOADK, 2, 2),
    ABC(OP_LT, 1, 2, 0), SJ(OP_JMP, 6),         ABC(OP_ADD, 0, 0, 1),
    ABC(OP_MMBIN, 0, 1, 6), ABX(OP_LOADK, 3, 3), ABC(OP_ADD, 1, 1, 3),
    ABC(OP_MMBIN, 1, 3, 6), SJ(OP_JMP, -8),     ABX(OP_LOADK, 2, 4),
    ABC(OP_MOVE, 3, 0, 0), ABC(OP_CALL, 2, 2, 1), ABC(OP_RETURN, 2, 1, 1),
};
static const struct value k_loop[] = { VI(0), VI(1), VI(11), VI(1), VB("print") };

/* phis: a guarded numeric for, so the body has two predecessors and the accumulator needs
 * a phi while the step does not, 8 registers */
static const uint32_t code_phis[] = {
    ABX(OP_LOADK, 0, 0), ABX(OP_LOADK, 1, 1), ABX(OP_LOADK, 2, 2),
    ABC(OP_TEST, 2, 0, 0), SJ(OP_JMP, 9),       ABX(OP_LOADK, 3, 3),
    ABX(OP_LOADK, 4, 4), ABX(OP_LOADK, 5, 5), ABX(OP_FORPREP, 3, 5),
    ABC(OP_MUL, 7, 6, 1), ABC(OP_MMBIN, 6, 1, 8), ABC(OP_ADD, 0, 0, 7),
    ABC(OP_MMBIN, 0, 7, 6), ABX(OP_FORLOOP, 3, 5), ABX(OP_LOADK, 2, 6),
    ABC(OP_MOVE, 3, 0, 0), ABC(OP_CALL, 2, 2, 1), ABC(OP_RETURN, 2, 1, 1),
};
static const struct value k_phis[] = {
    VI(0), VI(2), VTRUE, VI(1), VI(3), VI(1), VB("print"),
};

/* upvals: a closure that reads a local, one that writes another, and two guards, 7 registers */
static const uint32_t code_upvals_main[] = {
    ABX(OP_LOADK, 0, 0), ABX(OP_LOADK, 1, 1), ABX(OP_CLOSURE, 2, 0),
    ABX(OP_CLOSURE, 3, 1), ABX(OP_LOADK, 4, 2), ABC(OP_MOVE, 5, 2, 0),
    ABC(OP_CALL, 5, 1, 2), ABC(OP_CALL, 4, 2, 1), ABX(OP_LOADK, 4, 2),
    ABC(OP_MOVE, 5, 3, 0), ABX(OP_LOADK, 6, 3), ABX(OP_LOADK, 7, 1),
    ABC(OP_CALL, 5, 3, 2), ABC(OP_CALL, 4, 2, 1), ABX(OP_LOADK, 4, 2),
    ABC(OP_MOVE, 5, 1, 0),
    ABC(OP_CALL, 4, 2, 1), ABX(OP_LOADK, 4, 2), ABX(OP_LOADK, 5, 4),
    ABC(OP_EQ, 0, 1, 0),   SJ(OP_JMP, 3),       ABX(OP_LOADK, 4, 2),
    ABX(OP_LOADK, 5, 4),   ABC(OP_CALL, 4, 2, 1), ABX(OP_LOADK, 5, 3),
    ABC(OP_LE, 1, 5, 0),   SJ(OP_JMP, 3),       ABX(OP_LOADK, 4, 2),
    ABX(OP_LOADK, 5, 5),   ABC(OP_CALL, 4, 2, 1), ABC(OP_RETURN, 4, 1, 1),
};
static const struct value k_upvals_main[] = {
    VI(10), VI(0), VB("print"), VI(5), VI(11), VI(12),
};
static const uint32_t code_upvals_read[] = {
    ABC(OP_GETUPVAL, 0, 0, 0), ABC(OP_RETURN, 0, 2, 0),
};
static const uint32_t code_upvals_add[] = {
    ABC(OP_GETUPVAL, 2, 0, 0), ABC(OP_ADD, 2, 2, 0), ABC(OP_MMBIN, 2, 0, 6),
    ABC(OP_ADD, 2, 2, 1),      ABC(OP_MMBIN, 2, 1, 6), ABC(OP_SETUPVAL, 2, 0, 0),
    ABC(OP_GETUPVAL, 2, 0, 0), ABC(OP_GETUPVAL, 3, 1, 0), ABC(OP_ADD, 2, 2, 3),
    ABC(OP_MMBIN, 2, 3, 6),    ABC(OP_RETURN, 2, 2, 0),
};
static const int ups_upvals_read[] = { 0 };
static const int ups_upvals_add[] = { 1, 0 };
static const int child_upvals_main[] = { 1, 2 };

#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))

static void put_proto(int i, const char *name, const uint32_t *code, int ncode,
                      const struct value *k, int nk, int nparams, int maxstack,
                      const int *upidx, int nups, const int *child, int nchild)
{
    G_protos[i].name = name;
    G_protos[i].code = code;
    G_protos[i].ncode = ncode;
    G_protos[i].k = k;
    G_protos[i].nk = nk;
    G_protos[i].nparams = nparams;
    G_protos[i].maxstack = maxstack;
    G_protos[i].upidx = upidx;
    G_protos[i].nups = nups;
    G_protos[i].child = child;
    G_protos[i].nchild = nchild;
}

static bool select_example(const char *name)
{
    if (strcmp(name, "hello") == 0) {
        G_nprotos = 1;
        put_proto(0, "main", code_hello, COUNT(code_hello), k_hello, COUNT(k_hello), 0, 2,
                  NULL, 0, NULL, 0);
    } else if (strcmp(name, "arithmetic") == 0) {
        G_nprotos = 1;
        put_proto(0, "main", code_arithmetic, COUNT(code_arithmetic), k_arithmetic,
                  COUNT(k_arithmetic), 0, 2, NULL, 0, NULL, 0);
    } else if (strcmp(name, "branch") == 0) {
        G_nprotos = 1;
        put_proto(0, "main", code_branch, COUNT(code_branch), k_branch, COUNT(k_branch), 0, 4,
                  NULL, 0, NULL, 0);
    } else if (strcmp(name, "call") == 0) {
        G_nprotos = 2;
        put_proto(0, "main", code_call_main, COUNT(code_call_main), k_call_main,
                  COUNT(k_call_main), 0, 4, NULL, 0, child_call_main, 1);
        put_proto(1, "fact", code_call_fact, COUNT(code_call_fact), k_call_fact,
                  COUNT(k_call_fact), 1, 3, ups_call_fact, 1, NULL, 0);
    } else if (strcmp(name, "loop") == 0) {
        G_nprotos = 1;
        put_proto(0, "main", code_loop, COUNT(code_loop), k_loop, COUNT(k_loop), 0, 4, NULL,
                  0, NULL, 0);
    } else if (strcmp(name, "phis") == 0) {
        G_nprotos = 1;
        put_proto(0, "main", code_phis, COUNT(code_phis), k_phis, COUNT(k_phis), 0, 8, NULL,
                  0, NULL, 0);
    } else if (strcmp(name, "upvals") == 0) {
        G_nprotos = 3;
        put_proto(0, "main", code_upvals_main, COUNT(code_upvals_main), k_upvals_main,
                  COUNT(k_upvals_main), 0, 8, NULL, 0, child_upvals_main, 2);
        put_proto(1, "readbase", code_upvals_read, COUNT(code_upvals_read), NULL, 0, 0, 2,
                  ups_upvals_read, 1, NULL, 0);
        put_proto(2, "add", code_upvals_add, COUNT(code_upvals_add), NULL, 0, 2, 4,
                  ups_upvals_add, 2, NULL, 0);
    } else {
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------------------------------
 * Basic blocks, following BasicBlock.java of luajc
 * ---------------------------------------------------------------------------------------- */

struct block {
    int pc0;
    int pc1;
    int succ[MAXSUCC];
    int nsucc;
    int pred[MAXPRED];
    int npred;
};

static bool is_cond(int op)
{
    return op == OP_EQ || op == OP_LT || op == OP_LE || op == OP_TEST;
}

/* A jump is relative to the pc after itself.  The 5.4 for instructions carry an unsigned Bx:
 * FORPREP skips forward over the loop, FORLOOP jumps back to the body. */
static int jump_target(const struct proto *p, int pc)
{
    return pc + 1 + GET_SJ(p->code[pc]);
}

static int forprep_target(const struct proto *p, int pc)
{
    return pc + 1 + GET_BX(p->code[pc]);
}

static int forloop_target(const struct proto *p, int pc)
{
    return pc + 1 - GET_BX(p->code[pc]);
}

/* luajc's branch visitor, run twice because a branch landing after a pc that used to fall
 * through makes that pc the end of a block. */
static void mark_branches(const struct proto *p, bool *isbeg, bool *isend, bool *condjmp)
{
    for (int pc = 0; pc < p->ncode; pc++) {
        int op = GET_OP(p->code[pc]);
        if (is_cond(op)) {
            int tgt = jump_target(p, pc + 1);
            isend[pc + 1] = true;
            condjmp[pc + 1] = true;
            isbeg[tgt] = true;
            isbeg[pc + 2] = true;
        } else if (op == OP_FORPREP) {
            isend[pc] = true;
            isbeg[pc + 1] = true;
            isbeg[forprep_target(p, pc)] = true;
        } else if (op == OP_FORLOOP) {
            isend[pc] = true;
            isbeg[forloop_target(p, pc)] = true;
            isbeg[pc + 1] = true;
        } else if (op == OP_JMP) {
            isend[pc] = true;
            isbeg[jump_target(p, pc)] = true;
        } else if (op == OP_RETURN) {
            isend[pc] = true;
        } else if (isbeg[pc + 1]) {
            isend[pc] = true;
        }
    }
}

/* The successors of the pc a block ends at.  A test pair has two, and so does each of the
 * two for instructions.  Every prototype ends in RETURN, which ends its block. */
static int successors(const struct proto *p, int pc, const bool *condjmp, int *out)
{
    int op = GET_OP(p->code[pc]);
    int n = 0;
    if (op == OP_JMP) {
        out[n] = jump_target(p, pc);
        n++;
        if (condjmp[pc]) {
            out[n] = pc + 1;
            n++;
        }
    } else if (op == OP_FORPREP) {
        out[n] = pc + 1;
        n++;
        out[n] = forprep_target(p, pc);
        n++;
    } else if (op == OP_FORLOOP) {
        out[n] = forloop_target(p, pc);
        n++;
        out[n] = pc + 1;
        n++;
    } else if (op != OP_RETURN) {
        out[n] = pc + 1;
        n++;
    }
    return n;
}

static int find_blocks(const struct proto *p, struct block *b, int *bofpc, bool *condjmp)
{
    bool isbeg[MAXCODE + 2];
    bool isend[MAXCODE + 2];
    for (int i = 0; i < MAXCODE + 2; i++) {
        isbeg[i] = false;
        isend[i] = false;
        condjmp[i] = false;
    }
    isbeg[0] = true;
    mark_branches(p, isbeg, isend, condjmp);
    mark_branches(p, isbeg, isend, condjmp);
    int nb = 0;
    int i = 0;
    while (i < p->ncode) {
        int start = i;
        while (!isend[i])
            i++;
        b[nb].pc0 = start;
        b[nb].pc1 = i;
        b[nb].nsucc = 0;
        b[nb].npred = 0;
        for (int j = start; j <= i; j++)
            bofpc[j] = nb;
        nb++;
        i++;
    }
    for (int from = 0; from < nb; from++) {
        int to[MAXSUCC];
        int ns = successors(p, b[from].pc1, condjmp, to);
        for (int k = 0; k < ns; k++) {
            int tb = bofpc[to[k]];
            b[from].succ[b[from].nsucc] = tb;
            b[from].nsucc++;
            b[tb].pred[b[tb].npred] = from;
            b[tb].npred++;
        }
    }
    return nb;
}

/* ------------------------------------------------------------------------------------------
 * Variables, following ProtoInfo.findVariables and VarInfo of luajc
 *
 * v[reg][pc] holds the variable that register `reg` holds just after pc runs.  A block's
 * first pc holds the variable that arrives from its predecessors: the parameter itself for
 * the first block, the single predecessor's last variable for a block with one predecessor,
 * a phi for several, or INVALID when any predecessor is INVALID.
 * ---------------------------------------------------------------------------------------- */

#define VAR_NULL (-1)
#define MAXPHI MAXPRED

enum vkind { V_PARAM, V_DEF, V_PHI };

struct varinfo {
    int reg;
    int pc; /* -1 for a parameter, the block entry pc for a phi, else the definition pc */
    int kind;
    int nvalues;
    int values[MAXPHI];
};

struct pctx {
    const struct proto *p;
    struct block blocks[MAXBLOCKS];
    int nblocks;
    int bofpc[MAXCODE];
    bool condjmp[MAXCODE];
    struct varinfo vars[MAXVAR];
    int nvars;
    int params[MAXREG];
    int v[MAXREG][MAXCODE];
    int pre[MAXREG][MAXCODE]; /* the state just before the pc runs */
    int boxed[MAXREG]; /* 0 none, 1 captured read-only, 2 captured read-write */
    int rmold[MAXVAR];
    int rmnew[MAXVAR];
    int nremoved;
};

static struct pctx G_ctx[MAXPROTO];

static int new_var(struct pctx *c, int kind, int reg, int pc)
{
    int id = c->nvars;
    c->nvars++;
    c->vars[id].reg = reg;
    c->vars[id].pc = pc;
    c->vars[id].kind = kind;
    c->vars[id].nvalues = 0;
    return id;
}

static void var_name(const struct pctx *c, int id, char *buf, size_t size)
{
    const struct varinfo *v = &c->vars[id];
    if (v->kind == V_PARAM) {
        snprintf(buf, size, "%d.p", v->reg);
    } else {
        snprintf(buf, size, "%d.%d", v->reg, v->pc);
    }
}

static const char *var_mark(const struct pctx *c, int id)
{
    if ((c->boxed[c->vars[id].reg] & 2) != 0)
        return "[rw]";
    if ((c->boxed[c->vars[id].reg] & 1) != 0)
        return "[C]";
    return "";
}

static void ctx_init(struct pctx *c, const struct proto *p)
{
    c->p = p;
    c->nblocks = find_blocks(p, c->blocks, c->bofpc, c->condjmp);
    c->nvars = 0;
    for (int reg = 0; reg < MAXREG; reg++) {
        c->boxed[reg] = 0;
        for (int pc = 0; pc < MAXCODE; pc++)
            c->v[reg][pc] = VAR_NULL;
    }
    c->nremoved = 0;
}

static void propagate(struct pctx *c, int pc)
{
    for (int reg = 0; reg < c->p->maxstack; reg++)
        c->v[reg][pc] = c->v[reg][pc - 1];
}

static int entry_var(struct pctx *c, const struct block *b, int reg)
{
    int var = VAR_NULL;
    if (b->npred == 0) {
        var = c->params[reg];
    } else if (b->npred == 1) {
        var = c->v[reg][c->blocks[b->pred[0]].pc1];
    }
    if (var == VAR_NULL)
        var = new_var(c, V_PHI, reg, b->pc0);
    return var;
}

static void find_vars(struct pctx *c)
{
    const struct proto *p = c->p;
    for (int reg = 0; reg < p->maxstack; reg++)
        c->params[reg] = new_var(c, V_PARAM, reg, -1);
    for (int bi = 0; bi < c->nblocks; bi++) {
        const struct block *b = &c->blocks[bi];
        for (int reg = 0; reg < p->maxstack; reg++)
            c->v[reg][b->pc0] = entry_var(c, b, reg);
        for (int pc = b->pc0; pc <= b->pc1; pc++) {
            if (pc > b->pc0)
                propagate(c, pc);
            for (int reg = 0; reg < p->maxstack; reg++)
                c->pre[reg][pc] = c->v[reg][pc];
            int ins = p->code[pc];
            int a = GET_A(ins);
            int bv = GET_B(ins);
            int cv = GET_C(ins);
            switch (GET_OP(ins)) { // GCOVR_EXCL_BR_LINE the opcode set is closed
            case OP_MOVE:      /* A B   R(A) := R(B) */
                c->v[a][pc] = new_var(c, V_DEF, a, pc);
                break;
            case OP_LOADK:     /* A Bx  R(A) := K(Bx) */
            case OP_GETUPVAL:  /* A B   R(A) := UpValue[B] */
            case OP_CLOSURE:   /* A Bx  R(A) := closure */
                c->v[a][pc] = new_var(c, V_DEF, a, pc);
                break;
            case OP_ADD:       /* A B C R(A) := R(B) op R(C) */
            case OP_SUB:
            case OP_MUL:
                c->v[a][pc] = new_var(c, V_DEF, a, pc);
                break;
            case OP_MMBIN:     /* the metamethod slow path, never taken for integers */
            case OP_SETUPVAL:  /* A B   UpValue[B] := R(A) */
            case OP_EQ:        /* A B k */
            case OP_LT:
            case OP_LE:
            case OP_TEST:      /* A k */
            case OP_RETURN:    /* A B   return R(A) ... */
                break;
            case OP_JMP:       /* sJ    the 5.4 form has no close-upvalue field */
                break;
            case OP_FORPREP:   /* A Bx  copy the initial value to the control register */
                c->v[a + 3][pc] = new_var(c, V_DEF, a + 3, pc);
                break;
            case OP_FORLOOP:   /* A Bx  R(A) += R(A+2); R(A+3) := R(A) */
                c->v[a][pc] = new_var(c, V_DEF, a, pc);
                c->v[a + 3][pc] = new_var(c, V_DEF, a + 3, pc);
                break;
            case OP_CALL:      /* A B C results in R(A)..R(A+C-2) */
                for (int j = 0; j <= cv - 2; j++)
                    c->v[a + j][pc] = new_var(c, V_DEF, a + j, pc);
                break;
            }
            (void)bv;
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * Phi resolution, following VarInfo.PhiVarInfo
 *
 * A phi's values are the variables that reach it: each predecessor's last variable for the
 * register, following through any phi it meets on the way.  If INVALID is among them the phi
 * is INVALID (a call clobbered the register somewhere on the way in); if exactly one variable
 * is, the phi is that variable and can be replaced by it, which is the phi removal luajc
 * does.  Otherwise the phi keeps its list of values and becomes a copy per predecessor.
 * ---------------------------------------------------------------------------------------- */

struct phiwork {
    struct pctx *c;
    bool visited[MAXBLOCKS];
    int found[MAXVAR];
    int nfound;
};

static void add_value(struct phiwork *w, int id)
{
    for (int i = 0; i < w->nfound; i++)
        if (w->found[i] == id)
            return;
    w->found[w->nfound] = id;
    w->nfound++;
}

/* luajc walks a phi's predecessors and collects the leaves, marking each block it enters so a
 * back edge that only reaches the phi again adds nothing.  That is what removes a loop phi
 * whose value never changes. */
static void collect_values(struct phiwork *w, int id)
{
    struct pctx *c = w->c;
    if (c->vars[id].kind != V_PHI) {
        add_value(w, id);
        return;
    }
    const struct block *b = &c->blocks[c->bofpc[c->vars[id].pc]];
    int reg = c->vars[id].reg;
    for (int i = 0; i < b->npred; i++) {
        int p = b->pred[i];
        if (w->visited[p])
            continue;
        w->visited[p] = true;
        collect_values(w, c->v[reg][c->blocks[p].pc1]);
    }
}

/* The variable a phi resolves to, or the phi itself when it keeps several values. */
static int resolve_phi(struct pctx *c, int id)
{
    struct phiwork w;
    w.c = c;
    w.nfound = 0;
    for (int i = 0; i < MAXBLOCKS; i++)
        w.visited[i] = false;
    collect_values(&w, id);
    if (w.nfound == 1)
        return w.found[0];
    c->vars[id].nvalues = w.nfound;
    for (int i = 0; i < w.nfound; i++)
        c->vars[id].values[i] = w.found[i];
    return id;
}

static void substitute(struct pctx *c, int vold, int vnew)
{
    for (int reg = 0; reg < c->p->maxstack; reg++)
        for (int pc = 0; pc < c->p->ncode; pc++) {
            if (c->v[reg][pc] == vold)
                c->v[reg][pc] = vnew;
            if (c->pre[reg][pc] == vold)
                c->pre[reg][pc] = vnew;
        }
}

static void remove_trivial_phis(struct pctx *c)
{
    for (int bi = 0; bi < c->nblocks; bi++) {
        int pc = c->blocks[bi].pc0;
        for (int reg = 0; reg < c->p->maxstack; reg++) {
            int vold = c->v[reg][pc];
            if (c->vars[vold].kind != V_PHI)
                continue;
            int vnew = resolve_phi(c, vold);
            if (vnew != vold) {
                c->rmold[c->nremoved] = vold;
                c->rmnew[c->nremoved] = vnew;
                c->nremoved++;
                substitute(c, vold, vnew);
            }
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * Upvalues, following ProtoInfo.findUpvalues and UpvalInfo
 *
 * A register that a child captures becomes an upvalue of the parent.  luajc decides whether
 * the upvalue needs shared storage: UpvalInfo counts the distinct variables that flow
 * through the slot, and sets rw when there is more than one, because then a write by one
 * closure must be seen by the others.  A read-only upvalue is a copy taken when the closure
 * is created; a read-write one is one shared cell that both sides read and write through.
 *
 * This entry keeps luajc's rule and adds the other reason to write: a child with a SETUPVAL
 * on that upvalue, which luajc reaches through the same path once the assignment is in the
 * child's own variable table.
 * ---------------------------------------------------------------------------------------- */

static bool child_writes_upvalue(const struct proto *child, int up)
{
    for (int pc = 0; pc < child->ncode; pc++)
        if (GET_OP(child->code[pc]) == OP_SETUPVAL && GET_B(child->code[pc]) == up)
            return true;
    return false;
}

static int distinct_vars(struct pctx *c, int reg)
{
    int n = 0;
    for (int pc = 0; pc < c->p->ncode; pc++) {
        int id = c->v[reg][pc];
        bool seen = false;
        for (int p2 = 0; p2 < pc; p2++)
            if (c->v[reg][p2] == id)
                seen = true;
        if (!seen)
            n++;
    }
    return n;
}

static void classify_upvalues(struct pctx *c)
{
    const struct proto *p = c->p;
    for (int pc = 0; pc < p->ncode; pc++) {
        if (GET_OP(p->code[pc]) != OP_CLOSURE)
            continue;
        const struct proto *child = &G_protos[p->child[GET_BX(p->code[pc])]];
        for (int k = 0; k < child->nups; k++) {
            int reg = child->upidx[k];
            int kind = 1;
            if (distinct_vars(c, reg) > 1)
                kind = 2;
            if (child_writes_upvalue(child, k))
                kind = 2;
            c->boxed[reg] |= kind;
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * Stack code
 *
 * luajc emits JVM bytecode in which every register slot is one JVM local, so a phi needs no
 * code: the slot already holds whatever value arrived.  This entry gives every variable its
 * own slot instead, so each phi is made explicit: at the end of a predecessor, every phi of
 * each successor is filled by a copy from the predecessor's variable for that register.
 * A boxed (read-write upvalue) register is the exception: its variables share one cell, and
 * loads and stores go through it.
 * ---------------------------------------------------------------------------------------- */

enum sop {
    S_K,      /* push constant a */
    S_VAR,    /* push variable a */
    S_STORE,  /* pop into variable a */
    S_ADD,
    S_SUB,
    S_MUL,
    S_CMPJ,   /* cmp a on variables b and c (and d for a for loop), jump to block target
                 when the result equals k, else fall through */
    S_JMP,    /* jump to block target */
    S_CALL,   /* pop a values (function and arguments), push b results */
    S_GETUP,  /* push upvalue a */
    S_SETUP,  /* pop into upvalue a, which must be a cell */
    S_CLOSURE,/* create child b, bind c bindings, store into variable a */
    S_RET,    /* pop a values, return the first */
};

enum scmp { CMP_EQ, CMP_LT, CMP_LE, CMP_TEST, CMP_FORPREP, CMP_FORLOOP };

struct binding {
    int cell; /* 1: pass the register's cell, 0: copy the variable's value */
    int var;
};

struct sinstr {
    int op;
    int a;
    int b;
    int c;
    int d;
    int e;      /* a fifth operand, used by a for-loop comparison */
    int target; /* block index */
    int k;      /* the truth value that makes S_CMPJ jump */
};

struct sproto {
    struct sinstr code[MAXSCODE];
    int ncode;
    int blockstart[MAXBLOCKS];
    struct binding bind[MAXBIND];
    int nbind;
};

static struct sproto G_sp[MAXPROTO];

static void emit(struct sproto *s, int op, int a, int b, int c, int d)
{
    struct sinstr *i = &s->code[s->ncode];
    s->ncode++;
    i->op = op;
    i->a = a;
    i->b = b;
    i->c = c;
    i->d = d;
    i->e = 0;
    i->target = -1;
    i->k = 0;
}

static void emit_var(struct sproto *s, int var)
{
    emit(s, S_VAR, var, 0, 0, 0);
}

static void emit_store(struct sproto *s, int var)
{
    emit(s, S_STORE, var, 0, 0, 0);
}

static void emit_ins(struct sproto *s, struct pctx *c, int pc)
{
    const struct proto *p = c->p;
    int ins = p->code[pc];
    int a = GET_A(ins);
    switch (GET_OP(ins)) {
    case OP_MOVE:
        emit_var(s, c->pre[GET_B(ins)][pc]);
        emit_store(s, c->v[a][pc]);
        break;
    case OP_LOADK:
        emit(s, S_K, GET_BX(ins), 0, 0, 0);
        emit_store(s, c->v[a][pc]);
        break;
    case OP_GETUPVAL:
        emit(s, S_GETUP, GET_B(ins), 0, 0, 0);
        emit_store(s, c->v[a][pc]);
        break;
    case OP_SETUPVAL:
        emit_var(s, c->pre[a][pc]);
        emit(s, S_SETUP, GET_B(ins), 0, 0, 0);
        break;
    case OP_ADD:
    case OP_SUB:
    case OP_MUL:
        emit_var(s, c->pre[GET_B(ins)][pc]);
        emit_var(s, c->pre[GET_C(ins)][pc]);
        emit(s, GET_OP(ins) == OP_ADD ? S_ADD : GET_OP(ins) == OP_SUB ? S_SUB : S_MUL, 0, 0, 0,
             0);
        emit_store(s, c->v[a][pc]);
        break;
    case OP_CALL: {
        int nb = GET_B(ins);
        int nc = GET_C(ins);
        emit_var(s, c->pre[a][pc]);
        for (int i = 1; i <= nb - 1; i++)
            emit_var(s, c->pre[a + i][pc]);
        emit(s, S_CALL, nb, nc - 1, 0, 0);
        for (int j = nc - 2; j >= 0; j--)
            emit_store(s, c->v[a + j][pc]);
        break;
    }
    case OP_CLOSURE: {
        const struct proto *child = &G_protos[p->child[GET_BX(ins)]];
        int dest = c->v[a][pc];
        int off = s->nbind;
        for (int k = 0; k < child->nups; k++) {
            int reg = child->upidx[k];
            s->bind[s->nbind].cell = (c->boxed[reg] & 2) != 0;
            s->bind[s->nbind].var = reg == a ? dest : c->pre[reg][pc];
            s->nbind++;
        }
        emit(s, S_CLOSURE, dest, p->child[GET_BX(ins)], off, child->nups);
        break;
    }
    default:
        break;
    }
}


static int emit_jump(struct sproto *s)
{
    emit(s, S_JMP, 0, 0, 0, 0);
    return s->ncode - 1;
}

/* Copy each phi at the successor's entry from this block's last variable for that register.
 * A read-write upvalue register is one shared cell, so it needs no copy. */
static void emit_edge(struct sproto *s, struct pctx *c, int from, int to)
{
    const struct block *b = &c->blocks[from];
    const struct block *t = &c->blocks[to];
    for (int reg = 0; reg < c->p->maxstack; reg++) {
        if ((c->boxed[reg] & 2) != 0)
            continue;
        int dest = c->v[reg][t->pc0];
        if (c->vars[dest].kind != V_PHI)
            continue;
        emit_var(s, c->v[reg][b->pc1]);
        emit_store(s, dest);
    }
}

/* Two outgoing edges: the comparison picks one.  The comparison jumps to the copies of its
 * own edge; the other edge's copies come first and end in a jump. */
static void emit_edges2(struct sproto *s, struct pctx *c, int from, int jsucc, int fsucc, int cmp,
                        int b, int cc, int d, int k)
{
    int at = s->ncode;
    emit(s, S_CMPJ, cmp, b, cc, d);
    s->code[at].k = k;
    emit_edge(s, c, from, fsucc);
    int jf = emit_jump(s);
    s->code[jf].target = fsucc;
    s->code[at].target = s->ncode;
    emit_edge(s, c, from, jsucc);
    int jt = emit_jump(s);
    s->code[jt].target = jsucc;
}

static void build_stack(struct pctx *c, struct sproto *s)
{
    const struct proto *p = c->p;
    s->ncode = 0;
    s->nbind = 0;
    for (int bi = 0; bi < c->nblocks; bi++) {
        const struct block *b = &c->blocks[bi];
        s->blockstart[bi] = s->ncode;
        for (int pc = b->pc0; pc < b->pc1; pc++)
            if (!is_cond(GET_OP(p->code[pc])))
                emit_ins(s, c, pc);
        int last = b->pc1;
        int op = GET_OP(p->code[last]);
        if (op == OP_RETURN) {
            int nb = GET_B(p->code[last]);
            for (int i = 0; i <= nb - 2; i++)
                emit_var(s, c->pre[GET_A(p->code[last]) + i][last]);
            emit(s, S_RET, nb - 1, 0, 0, 0);
        } else if (op == OP_JMP && c->condjmp[last]) {
            int cond = last - 1;
            int cop = GET_OP(p->code[cond]);
            int a = GET_A(p->code[cond]);
            int bv = GET_B(p->code[cond]);
            int cmp = cop == OP_EQ ? CMP_EQ : cop == OP_LT ? CMP_LT : cop == OP_LE ? CMP_LE
                                                                                 : CMP_TEST;
            int vb = c->pre[a][last];
            int vc = cmp == CMP_TEST ? 0 : c->pre[bv][last];
            emit_edges2(s, c, bi, b->succ[0], b->succ[1], cmp, vb, vc, 0, GET_K(p->code[cond]));
        } else if (op == OP_FORPREP) {
            int a = GET_A(p->code[last]);
            emit_var(s, c->pre[a][last]);
            emit_store(s, c->v[a + 3][last]);
            emit_edges2(s, c, bi, b->succ[1], b->succ[0], CMP_FORPREP, c->pre[a][last],
                        c->pre[a + 1][last], c->pre[a + 2][last], 1);
        } else if (op == OP_FORLOOP) {
            int a = GET_A(p->code[last]);
            emit_var(s, c->pre[a][last]);
            emit_var(s, c->pre[a + 2][last]);
            emit(s, S_ADD, 0, 0, 0, 0);
            emit_store(s, c->v[a][last]);
            emit_var(s, c->v[a][last]);
            emit_store(s, c->v[a + 3][last]);
            emit_edges2(s, c, bi, b->succ[0], b->succ[1], CMP_FORLOOP, c->v[a][last],
                        c->pre[a + 1][last], c->pre[a + 2][last], 1);
        } else {
            emit_ins(s, c, last);
            emit_edge(s, c, bi, b->succ[0]);
            int j = emit_jump(s);
            s->code[j].target = b->succ[0];
        }
    }
    for (int i = 0; i < s->ncode; i++)
        if (s->code[i].op == S_JMP)
            s->code[i].target = s->blockstart[s->code[i].target];
}

/* ------------------------------------------------------------------------------------------
 * Printing shared by the dumps
 * ---------------------------------------------------------------------------------------- */

static void pr_value(const struct value *v)
{
    if (v->t == VT_INT)
        fprintf(stderr, "%lld", v->i);
    else
        fprintf(stderr, "%s", v->s);
}

/* The operand text of one bytecode instruction, in luac's listing style. */
static void pr_ins(const struct proto *p, int pc)
{
    uint32_t ins = p->code[pc];
    int op = GET_OP(ins);
    int a = GET_A(ins);
    fprintf(stderr, "  %2d %-9s", pc, op_names[op]);
    if (op == OP_MOVE || op == OP_GETUPVAL || op == OP_SETUPVAL)
        fprintf(stderr, " %d %d", a, GET_B(ins));
    else if (op == OP_LOADK || op == OP_CLOSURE) {
        fprintf(stderr, " %d %d", a, GET_BX(ins));
        if (op == OP_LOADK) {
            fprintf(stderr, "        ; ");
            pr_value(&p->k[GET_BX(ins)]);
        } else {
            fprintf(stderr, "        ; %s", G_protos[p->child[GET_BX(ins)]].name);
        }
    } else if (op == OP_ADD || op == OP_SUB || op == OP_MUL || op == OP_MMBIN)
        fprintf(stderr, " %d %d %d", a, GET_B(ins), GET_C(ins));
    else if (op == OP_JMP)
        fprintf(stderr, " %+d        ; to %d", GET_SJ(ins), jump_target(p, pc));
    else if (op == OP_EQ || op == OP_LT || op == OP_LE)
        fprintf(stderr, " %d %d %d", a, GET_B(ins), GET_K(ins));
    else if (op == OP_TEST)
        fprintf(stderr, " %d %d", a, GET_K(ins));
    else if (op == OP_CALL || op == OP_RETURN)
        fprintf(stderr, " %d %d %d", a, GET_B(ins), GET_C(ins));
    else if (op == OP_FORPREP)
        fprintf(stderr, " %d %d       ; exit to %d", a, GET_BX(ins), forprep_target(p, pc));
    else
        fprintf(stderr, " %d %d       ; to %d", a, GET_BX(ins), forloop_target(p, pc));
    fprintf(stderr, "\n");
}

static void stage_bytecode(void)
{
    fprintf(stderr, "== stage_bytecode: the register bytecode a front end writes ==\n");
    for (int pi = 0; pi < G_nprotos; pi++) {
        const struct proto *p = &G_protos[pi];
        fprintf(stderr, "function %s: %d instructions, %d registers, %d constants, %d upvalues, "
                        "%d children\n",
                p->name, p->ncode, p->maxstack, p->nk, p->nups, p->nchild);
        for (int pc = 0; pc < p->ncode; pc++)
            pr_ins(p, pc);
        fprintf(stderr, "  blocks:");
        for (int bi = 0; bi < G_ctx[pi].nblocks; bi++)
            fprintf(stderr, " %d-%d", G_ctx[pi].blocks[bi].pc0, G_ctx[pi].blocks[bi].pc1);
        fprintf(stderr, "\n");
        for (int bi = 0; bi < G_ctx[pi].nblocks; bi++) {
            const struct block *b = &G_ctx[pi].blocks[bi];
            fprintf(stderr, "  block %d at %d-%d: preds", bi, b->pc0, b->pc1);
            if (b->npred == 0)
                fprintf(stderr, " entry");
            for (int i = 0; i < b->npred; i++)
                fprintf(stderr, " %d", b->pred[i]);
            fprintf(stderr, "; succs");
            if (b->nsucc == 0)
                fprintf(stderr, " exit");
            for (int i = 0; i < b->nsucc; i++)
                fprintf(stderr, " %d", b->succ[i]);
            fprintf(stderr, "\n");
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_vars: the variable table, the phis and the upvalue boxes
 * ---------------------------------------------------------------------------------------- */

static void pr_var(const struct pctx *c, int id)
{
    char buf[32];
    var_name(c, id, buf, sizeof(buf));
    fprintf(stderr, "%s%s", buf, var_mark(c, id));
}

/* The variable each register holds after each instruction of a block. */
static void pr_regs(const struct pctx *c, const struct block *b)
{
    for (int reg = 0; reg < c->p->maxstack; reg++) {
        fprintf(stderr, "  r%d", reg);
        for (int pc = b->pc0; pc <= b->pc1; pc++) {
            fprintf(stderr, " ");
            pr_var(c, c->v[reg][pc]);
        }
        fprintf(stderr, "\n");
    }
}

static void pr_phis(const struct pctx *c, const struct block *b)
{
    for (int reg = 0; reg < c->p->maxstack; reg++) {
        int id = c->v[reg][b->pc0];
        if (c->vars[id].kind != V_PHI)
            continue;
        fprintf(stderr, "  phi r%d in block %d: ", reg, (int)(b - c->blocks));
        for (int i = 0; i < c->vars[id].nvalues; i++) {
            if (i > 0)
                fprintf(stderr, " | ");
            pr_var(c, c->vars[id].values[i]);
        }
        fprintf(stderr, "\n");
    }
}

/* The prototype that owns pi; every child is listed by exactly one prototype. */
static int parent_of(int pi)
{
    int par = 0;
    for (int q = 0; q < G_nprotos; q++)
        for (int i = 0; i < G_protos[q].nchild; i++)
            if (G_protos[q].child[i] == pi)
                par = q;
    return par;
}

/* The registers this prototype's closures capture, and the upvalues it holds itself. */
static void pr_upvals(const struct pctx *c, int pi)
{
    int nboxed = 0;
    for (int reg = 0; reg < c->p->maxstack; reg++)
        if (c->boxed[reg] != 0)
            nboxed++;
    if (nboxed == 0)
        fprintf(stderr, " captured registers: none\n");
    else
        fprintf(stderr, " captured registers:\n");
    for (int reg = 0; reg < c->p->maxstack; reg++) {
        if (c->boxed[reg] == 0)
            continue;
        fprintf(stderr, "  r%d %s", reg,
                (c->boxed[reg] & 2) != 0 ? "is a shared cell (read-write)" : "is a copy (read-only)");
        for (int pc = 0; pc < c->p->ncode; pc++) {
            if (GET_OP(c->p->code[pc]) != OP_CLOSURE)
                continue;
            const struct proto *child = &G_protos[c->p->child[GET_BX(c->p->code[pc])]];
            for (int k = 0; k < child->nups; k++)
                if (child->upidx[k] == reg)
                    fprintf(stderr, " for %s upvalue %d", child->name, k);
        }
        fprintf(stderr, "\n");
    }
    if (c->p->nups == 0) {
        fprintf(stderr, " own upvalues: none\n");
        return;
    }
    fprintf(stderr, " own upvalues:\n");
    int par = parent_of(pi);
    for (int k = 0; k < c->p->nups; k++) {
        int reg = c->p->upidx[k];
        fprintf(stderr, "  up%d is a %s of r%d of %s\n", k,
                (G_ctx[par].boxed[reg] & 2) != 0 ? "shared cell" : "copy", reg,
                G_protos[par].name);
    }
}

static void stage_vars(void)
{
    fprintf(stderr, "== stage_vars: registers become variables, joins become phis ==\n");
    for (int pi = 0; pi < G_nprotos; pi++) {
        struct pctx *c = &G_ctx[pi];
        fprintf(stderr, "function %s: %d variables\n", c->p->name, c->nvars);
        for (int bi = 0; bi < c->nblocks; bi++) {
            const struct block *b = &c->blocks[bi];
            fprintf(stderr, " block %d (%d-%d)\n", bi, b->pc0, b->pc1);
            pr_regs(c, b);
            pr_phis(c, b);
        }
        fprintf(stderr, " removed trivial phis:\n");
        if (c->nremoved == 0)
            fprintf(stderr, "  none\n");
        for (int i = 0; i < c->nremoved; i++) {
            fprintf(stderr, "  ");
            pr_var(c, c->rmold[i]);
            fprintf(stderr, " becomes ");
            pr_var(c, c->rmnew[i]);
            fprintf(stderr, "\n");
        }
        pr_upvals(c, pi);
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_stack
 * ---------------------------------------------------------------------------------------- */

static const char *const sop_names[] = {
    [S_K] = "K",   [S_VAR] = "VAR",     [S_STORE] = "STORE", [S_ADD] = "ADD",
    [S_SUB] = "SUB", [S_MUL] = "MUL",   [S_CMPJ] = "CMPJ",   [S_JMP] = "JMP",
    [S_CALL] = "CALL", [S_GETUP] = "GETUP", [S_SETUP] = "SETUP", [S_CLOSURE] = "CLOSURE",
    [S_RET] = "RET",
};

static const char *const scmp_names[] = {
    [CMP_EQ] = "eq", [CMP_LT] = "lt", [CMP_LE] = "le",
    [CMP_TEST] = "test", [CMP_FORPREP] = "forprep", [CMP_FORLOOP] = "forloop",
};

static void pr_varid(const struct pctx *c, int id)
{
    if ((c->boxed[c->vars[id].reg] & 2) != 0)
        fprintf(stderr, "*");
    pr_var(c, id);
}

static void stage_stack(void)
{
    fprintf(stderr, "== stage_stack: a stack code in which every variable has a slot ==\n");
    for (int pi = 0; pi < G_nprotos; pi++) {
        struct pctx *c = &G_ctx[pi];
        struct sproto *s = &G_sp[pi];
        fprintf(stderr, "function %s: %d instructions\n", c->p->name, s->ncode);
        for (int i = 0; i < s->ncode; i++) {
            const struct sinstr *in = &s->code[i];
            fprintf(stderr, "  %3d %-7s", i, sop_names[in->op]);
            switch (in->op) {
            case S_K:
                fprintf(stderr, " k%d", in->a);
                break;
            case S_VAR:
                pr_varid(c, in->a);
                break;
            case S_STORE:
                pr_varid(c, in->a);
                break;
            case S_GETUP:
                fprintf(stderr, " up%d", in->a);
                break;
            case S_SETUP:
                fprintf(stderr, " up%d", in->a);
                break;
            case S_CMPJ:
                fprintf(stderr, " %s", scmp_names[in->a]);
                if (in->a == CMP_TEST)
                    fprintf(stderr, " ");
                else
                    fprintf(stderr, " ");
                pr_varid(c, in->b);
                if (in->a != CMP_TEST) {
                    fprintf(stderr, ", ");
                    pr_varid(c, in->c);
                }
                if (in->a == CMP_FORPREP || in->a == CMP_FORLOOP) {
                    fprintf(stderr, ", ");
                    pr_varid(c, in->d);
                }
                fprintf(stderr, "; if @%d then to %d", in->k, in->target);
                break;
            case S_JMP:
                fprintf(stderr, " to %d", in->target);
                break;
            case S_CALL:
                fprintf(stderr, " args %d results %d", in->a, in->b);
                break;
            case S_CLOSURE: {
                const struct proto *child = &G_protos[in->b];
                fprintf(stderr, " %s into ", child->name);
                pr_varid(c, in->a);
                for (int k = 0; k < child->nups; k++) {
                    const struct binding *bd = &s->bind[in->c + k];
                    fprintf(stderr, " up%d=%s", k, bd->cell ? "cell of " : "copy of ");
                    pr_varid(c, bd->var);
                }
                break;
            }
            case S_RET:
                fprintf(stderr, " %d values", in->a);
                break;
            default:
                break;
            }
            fprintf(stderr, "\n");
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_run: the stack code runs on a value stack and a frame per call
 * ---------------------------------------------------------------------------------------- */

#define MAXFRAME 16

struct frame {
    int proto;
    struct closure *cl;
    struct value slots[MAXVAR];
    struct cell *cells[MAXREG];
    struct value stack[MAXSTACK];
    int sp;
};

static struct frame G_frames[MAXFRAME];
static struct cell G_cells[MAXCELLS];
static int G_ncells;
static struct closure G_closures[MAXCLOSURES];
static int G_nclosures;
static int G_depth;
static long G_steps;

static struct value mkclosure(struct closure *cl)
{
    struct value v = vnil();
    v.t = VT_CLOSURE;
    v.cl = cl;
    return v;
}

static struct value mkcell(struct cell *c)
{
    struct value v = vnil();
    v.t = VT_CELL;
    v.cell = c;
    return v;
}

static struct value *slot_of(struct frame *f, int var)
{
    int reg = G_ctx[f->proto].vars[var].reg;
    if ((G_ctx[f->proto].boxed[reg] & 2) != 0)
        return &f->cells[reg]->v;
    return &f->slots[var];
}

static void push(struct frame *f, struct value v)
{
    f->stack[f->sp] = v;
    f->sp++;
}

static struct value pop(struct frame *f)
{
    f->sp--;
    return f->stack[f->sp];
}

static void builtin_print(struct value v)
{
    if (v.t == VT_INT)
        printf("%lld\n", v.i);
    else
        printf("%s\n", v.s);
}

static void trace_call(const struct value *fn, const struct value *args, int nargs)
{
    fprintf(stderr, "%*scall %s(", G_depth * 2, "",
            fn->t == VT_BUILTIN ? fn->s : G_protos[fn->cl->proto].name);
    const char *sep = "";
    for (int i = 0; i < nargs; i++) {
        fprintf(stderr, "%s", sep);
        sep = ", ";
        pr_value(&args[i]);
    }
    fprintf(stderr, ")\n");
}

static void exec_proto(int pi, struct closure *cl, const struct value *args, int nargs,
                       struct value *rets, int *nret)
{
    struct frame *f = &G_frames[G_depth];
    const struct pctx *c = &G_ctx[pi];
    const struct sproto *s = &G_sp[pi];
    G_depth++;
    f->proto = pi;
    f->cl = cl;
    f->sp = 0;
    for (int i = 0; i < MAXVAR; i++)
        f->slots[i] = vnil();
    for (int reg = 0; reg < MAXREG; reg++)
        f->cells[reg] = NULL;
    for (int reg = 0; reg < c->p->maxstack; reg++)
        if ((c->boxed[reg] & 2) != 0) {
            f->cells[reg] = &G_cells[G_ncells];
            G_ncells++;
            f->cells[reg]->v = vnil();
        }
    for (int i = 0; i < nargs; i++)
        *slot_of(f, c->params[i]) = args[i];
    int pc = 0;
    for (;;) {
        const struct sinstr *in = &s->code[pc];
        G_steps++;
        switch (in->op) { // GCOVR_EXCL_BR_LINE every emitted opcode is a case below
        case S_K:
            push(f, c->p->k[in->a]);
            pc++;
            break;
        case S_VAR:
            push(f, *slot_of(f, in->a));
            pc++;
            break;
        case S_STORE:
            *slot_of(f, in->a) = pop(f);
            pc++;
            break;
        case S_ADD:
        case S_SUB:
        case S_MUL: {
            struct value y = pop(f);
            struct value x = pop(f);
            if (in->op == S_ADD)
                x.i = x.i + y.i;
            else if (in->op == S_SUB)
                x.i = x.i - y.i;
            else
                x.i = x.i * y.i;
            push(f, x);
            pc++;
            break;
        }
        case S_CMPJ: {
            struct value x = *slot_of(f, in->b);
            struct value y = vnil();
            if (in->a != CMP_TEST)
                y = *slot_of(f, in->c);
            int r = 0;
            if (in->a == CMP_EQ)
                r = x.i == y.i;
            else if (in->a == CMP_LT)
                r = x.i < y.i;
            else if (in->a == CMP_LE)
                r = x.i <= y.i;
            else if (in->a == CMP_TEST)
                r = x.i != 0;
            else if (in->a == CMP_FORPREP)
                r = x.i > y.i;
            else
                r = x.i <= y.i;
            if (r == in->k)
                pc = in->target;
            else
                pc++;
            break;
        }
        case S_JMP:
            pc = in->target;
            break;
        case S_GETUP: {
            struct value v = f->cl->ups[in->a];
            if (v.t == VT_CELL)
                v = v.cell->v;
            push(f, v);
            pc++;
            break;
        }
        case S_SETUP: {
            struct value v = pop(f);
            f->cl->ups[in->a].cell->v = v;
            pc++;
            break;
        }
        case S_CLOSURE: {
            struct closure *ncl = &G_closures[G_nclosures];
            const struct proto *child = &G_protos[in->b];
            G_nclosures++;
            ncl->proto = in->b;
            *slot_of(f, in->a) = mkclosure(ncl);
            for (int k = 0; k < child->nups; k++) {
                const struct binding *bd = &s->bind[in->c + k];
                int reg = c->vars[bd->var].reg;
                if (bd->cell)
                    ncl->ups[k] = mkcell(f->cells[reg]);
                else
                    ncl->ups[k] = *slot_of(f, bd->var);
            }
            pc++;
            break;
        }
        case S_CALL: {
            int nf = in->a;
            struct value fn = f->stack[f->sp - nf];
            struct value argv[4];
            int ncall = nf - 1;
            for (int i = 0; i < ncall; i++)
                argv[i] = f->stack[f->sp - nf + 1 + i];
            f->sp -= nf;
            struct value r = vnil();
            int nres = 0;
            trace_call(&fn, argv, ncall);
            if (fn.t == VT_BUILTIN)
                builtin_print(argv[0]);
            else
                exec_proto(fn.cl->proto, fn.cl, argv, ncall, &r, &nres);
            for (int i = 0; i < in->b; i++)
                push(f, r);
            pc++;
            break;
        }
        case S_RET: {
            *nret = in->a;
            if (in->a > 0)
                *rets = f->stack[f->sp - in->a];
            G_depth--;
            return;
        }
        }
    }
}

static void stage_run(void)
{
    struct value r = vnil();
    int nret = 0;
    fprintf(stderr, "== stage_run: the stack code runs, print writes the program output ==\n");
    exec_proto(0, NULL, NULL, 0, &r, &nret);
    fprintf(stderr, "ran %ld stack instructions, main returned %d value(s)\n", G_steps, nret);
}

static int usage(const char *prog)
{
    fprintf(stderr, "usage: %s <example> [code.bin]\n", prog);
    return 2;
}

int main(int argc, char **argv)
{
    if (argc < 2)
        return usage(argv[0]);
    if (!select_example(argv[1]))
        return usage(argv[0]);
    for (int pi = 0; pi < G_nprotos; pi++) {
        ctx_init(&G_ctx[pi], &G_protos[pi]);
        find_vars(&G_ctx[pi]);
        remove_trivial_phis(&G_ctx[pi]);
        classify_upvalues(&G_ctx[pi]);
        build_stack(&G_ctx[pi], &G_sp[pi]);
    }
    stage_bytecode();
    stage_vars();
    stage_stack();
    stage_run();
    return 0;
}
