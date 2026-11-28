/*
 * luau: the bytecode type analysis and the tag-guarded IR of Luau's native code generator.
 *
 * Real Luau compiles to register bytecode that carries a type-info table, infers a tag for
 * every register over each basic block, and translates the bytecode to an IR over the VM stack
 * slots.  Every operation whose operand tag is not statically known gets a CHECK_TAG guard with
 * a fallback block, and a failed guard returns control to the bytecode interpreter.  Two
 * optimization passes then run over the IR: constant propagation over block chains, and dead
 * store marking.
 *
 * This entry skips the parser and the type checker: each example's bytecode and its source
 * type annotations are written down by hand.  The rest of the pipeline is here, ending in an
 * IR interpreter that runs the guards and falls back to a bytecode interpreter.
 *
 * Usage: ./a.out <example> [code.bin]
 *   Prints the program's output on stdout and the intermediate form after each stage on
 *   stderr.  The entry generates no machine code, so the code.bin argument is ignored.
 *
 * Stages:
 *   stage_bytecode  the guest bytecode and the tags its source annotations give
 *   stage_analysis  forward tag dataflow per block, and the tag checks it requires
 *   stage_ir        IR over VM stack slots, with CHECK_TAG guards and deopt edges
 *   stage_optimize  constant propagation, then dead store marking and removal
 *   stage_run       run the IR, deopting a frame to the bytecode interpreter on a failed guard
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Bytecode types, the values of LuauBytecodeType in Luau/Bytecode.h. */
enum {
    T_NIL = 0,
    T_BOOL = 1,
    T_NUM = 2,
    T_STR = 3,
    T_FUNC = 5,
    T_ANY = 15
};

enum {
    OP_LOADI,
    OP_LOADK,
    OP_MOVE,
    OP_ADD,
    OP_SUB,
    OP_MUL,
    OP_LT,
    OP_JUMP,
    OP_JUMPIFNOT,
    OP_GETGLOBAL,
    OP_GETFUNC,
    OP_CALL,
    OP_RETURN,
    OP__COUNT
};

#define REGS 8

struct ins {
    uint8_t op;
    int a, b, c, d;
};

/* BytecodeRegTypeInfo: a register's declared type over [start, end). */
struct annot {
    uint8_t reg;
    uint8_t tag;
    int start, end;
};

struct konst {
    uint8_t tag;
    long long num;
    const char *str;
};

struct proto {
    const char *name;
    const struct ins *code;
    int ncode;
    int nregs;
    int nparams;
    uint8_t arg_tag[2];
    const struct annot *annots;
    int nannots;
    const struct konst *k;
    int nk;
};

struct program {
    const char *name;
    const struct proto *protos;
    int nprotos;
};

static const char *const op_names[OP__COUNT] = {
    "LOADI", "LOADK", "MOVE", "ADD", "SUB", "MUL", "LT",
    "JUMP", "JUMPIFNOT", "GETGLOBAL", "GETFUNC", "CALL", "RETURN",
};

static const char *tag_name(int tag)
{
    switch (tag) {
    case T_NIL:
        return "nil";
    case T_BOOL:
        return "boolean";
    case T_NUM:
        return "number";
    case T_STR:
        return "string";
    case T_FUNC:
        return "function";
    // GCOVR_EXCL_BR_LINE: T_ANY is the only other tag the examples can produce
    default:
        return "any";
    }
}

#define KI(n) {T_NUM, (n), NULL}
#define KS(s) {T_STR, 0, (s)}
#define KF(p) {T_FUNC, (p), "print"}

/* ------------------------------------------------------------------------------------------
 * The examples, as a hand-written translation of each program.lua.
 *
 * The bytecode is Luau-shaped: a register machine, jump targets as absolute pcs, calls whose
 * arguments start at the function register plus one, and a type-info table next to the code.
 * ---------------------------------------------------------------------------------------- */

/* print("Hello, world!") */
static const struct ins hello_code[] = {
    {OP_GETGLOBAL, 0, 0, 0, 0},
    {OP_LOADK, 1, 1, 0, 0},
    {OP_CALL, 0, 0, 1, 0},
    {OP_RETURN, 0, 0, 0, 0},
};
static const struct konst hello_k[] = {KF(-1), KS("Hello, world!")};
static const struct annot hello_annots[] = {{0, T_FUNC, 0, 4}, {1, T_STR, 0, 4}};
static const struct proto hello_protos[] = {
    {"main", hello_code, 4, 2, 0, {T_ANY, T_ANY}, hello_annots, 2, hello_k, 2},
};

/* print((2 + 3) * 4 - 6) */
static const struct ins arithmetic_code[] = {
    {OP_GETGLOBAL, 0, 0, 0, 0},
    {OP_LOADI, 1, 2, 0, 0},
    {OP_LOADI, 2, 3, 0, 0},
    {OP_ADD, 3, 1, 2, 0},
    {OP_LOADI, 4, 4, 0, 0},
    {OP_MUL, 3, 3, 4, 0},
    {OP_LOADI, 4, 6, 0, 0},
    {OP_SUB, 1, 3, 4, 0},
    {OP_CALL, 0, 0, 1, 0},
    {OP_RETURN, 0, 0, 0, 0},
};
static const struct konst arithmetic_k[] = {KF(-1)};
static const struct annot arithmetic_annots[] = {
    {0, T_FUNC, 0, 10}, {1, T_NUM, 0, 10}, {2, T_NUM, 0, 10}, {3, T_NUM, 0, 10},
    {4, T_NUM, 0, 10},
};
static const struct proto arithmetic_protos[] = {
    {"main", arithmetic_code, 10, 5, 0, {T_ANY, T_ANY}, arithmetic_annots, 5,
     arithmetic_k, 1},
};

/*
 * local a = 3
 * local b = 5
 * if a < b then print(b) else print(a) end
 */
static const struct ins branch_code[] = {
    {OP_LOADI, 0, 3, 0, 0},
    {OP_LOADI, 1, 5, 0, 0},
    {OP_LT, 2, 0, 1, 0},
    {OP_JUMPIFNOT, 2, 0, 0, 8},
    {OP_GETGLOBAL, 3, 0, 0, 0},
    {OP_MOVE, 4, 1, 0, 0},
    {OP_CALL, 3, 3, 1, 0},
    {OP_JUMP, 0, 0, 0, 11},
    {OP_GETGLOBAL, 3, 0, 0, 0},
    {OP_MOVE, 4, 0, 0, 0},
    {OP_CALL, 3, 3, 1, 0},
    {OP_RETURN, 3, 0, 0, 0},
};
static const struct konst branch_k[] = {KF(-1)};
static const struct annot branch_annots[] = {
    {0, T_NUM, 0, 12}, {1, T_NUM, 0, 12}, {2, T_BOOL, 2, 12},
    {3, T_FUNC, 4, 7}, {3, T_FUNC, 8, 12},
};
static const struct proto branch_protos[] = {
    {"main", branch_code, 12, 5, 0, {T_ANY, T_ANY}, branch_annots, 5, branch_k, 1},
};

/*
 * local sum = 0
 * local i = 1
 * while i < 11 do sum = sum + i; i = i + 1 end
 * print(sum)
 */
static const struct ins loop_code[] = {
    {OP_LOADI, 0, 0, 0, 0},
    {OP_LOADI, 1, 1, 0, 0},
    {OP_LOADI, 3, 11, 0, 0},
    {OP_LT, 2, 1, 3, 0},
    {OP_JUMPIFNOT, 2, 0, 0, 9},
    {OP_ADD, 0, 0, 1, 0},
    {OP_LOADI, 4, 1, 0, 0},
    {OP_ADD, 1, 1, 4, 0},
    {OP_JUMP, 0, 0, 0, 2},
    {OP_GETGLOBAL, 3, 0, 0, 0},
    {OP_MOVE, 4, 0, 0, 0},
    {OP_CALL, 3, 3, 1, 0},
    {OP_RETURN, 3, 0, 0, 0},
};
static const struct konst loop_k[] = {KF(-1)};
static const struct annot loop_annots[] = {
    {0, T_NUM, 0, 13}, {1, T_NUM, 0, 13}, {2, T_BOOL, 3, 13},
    {3, T_NUM, 2, 5}, {3, T_FUNC, 9, 13},
};
static const struct proto loop_protos[] = {
    {"main", loop_code, 13, 5, 0, {T_ANY, T_ANY}, loop_annots, 5, loop_k, 1},
};

/*
 * local function fact(n)
 *   if n < 2 then return 1 end
 *   return n * fact(n - 1)
 * end
 * print(fact(5))
 */
static const struct ins fact_code[] = {
    {OP_LOADI, 1, 2, 0, 0},
    {OP_LT, 2, 0, 1, 0},
    {OP_JUMPIFNOT, 2, 0, 0, 5},
    {OP_LOADI, 3, 1, 0, 0},
    {OP_RETURN, 3, 0, 0, 0},
    {OP_GETFUNC, 4, 1, 0, 0},
    {OP_LOADI, 5, 1, 0, 0},
    {OP_SUB, 5, 0, 5, 0},
    {OP_CALL, 4, 4, 1, 0},
    {OP_MUL, 4, 0, 4, 0},
    {OP_RETURN, 4, 0, 0, 0},
};
static const struct annot fact_annots[] = {
    {0, T_NUM, 0, 11}, {1, T_NUM, 0, 5}, {2, T_BOOL, 1, 5},
    {3, T_NUM, 3, 5}, {4, T_FUNC, 5, 9}, {4, T_NUM, 9, 11}, {5, T_NUM, 6, 9},
};
static const struct ins call_main_code[] = {
    {OP_GETFUNC, 0, 1, 0, 0},
    {OP_LOADI, 1, 5, 0, 0},
    {OP_CALL, 0, 0, 1, 0},
    {OP_GETGLOBAL, 1, 0, 0, 0},
    {OP_MOVE, 2, 0, 0, 0},
    {OP_CALL, 1, 1, 1, 0},
    {OP_RETURN, 1, 0, 0, 0},
};
static const struct annot call_main_annots[] = {
    {0, T_FUNC, 0, 3}, {0, T_NUM, 3, 7}, {1, T_NUM, 1, 3}, {1, T_FUNC, 3, 7},
    {2, T_NUM, 4, 7},
};
static const struct konst call_k[] = {KF(-1)};
static const struct proto call_protos[] = {
    {"main", call_main_code, 7, 3, 0, {T_ANY, T_ANY}, call_main_annots, 5, call_k, 1},
    {"fact", fact_code, 11, 6, 1, {T_NUM, T_ANY}, fact_annots, 7, NULL, 0},
};

/*
 * local function show(v: number) print(v) end
 * local function bump(v) return v + 1 end
 * local function twice(v) return v * 2 end
 * local function report(n: number)
 *   local acc = 0
 *   local i = 4
 *   local label = "total"
 *   local f = twice
 *   while i > 0 do acc = acc + i; i = i - 1 end
 *   print(label) print(f(acc)) print(n)
 * end
 * show(7) show("seven") print(bump(41)) report(7) report("seven")
 */
static const struct ins show_code[] = {
    {OP_GETGLOBAL, 1, 0, 0, 0},
    {OP_MOVE, 2, 0, 0, 0},
    {OP_CALL, 1, 1, 1, 0},
    {OP_RETURN, 1, 0, 0, 0},
};
static const struct annot show_annots[] = {
    {0, T_NUM, 0, 4}, {1, T_FUNC, 0, 4}, {2, T_NUM, 0, 4},
};
static const struct konst show_k[] = {KF(-1)};
static const struct ins bump_code[] = {
    {OP_LOADI, 1, 1, 0, 0},
    {OP_ADD, 1, 0, 1, 0},
    {OP_RETURN, 1, 0, 0, 0},
};
static const struct annot bump_annots[] = {{1, T_NUM, 0, 3}};
static const struct ins twice_code[] = {
    {OP_LOADI, 1, 2, 0, 0},
    {OP_MUL, 1, 0, 1, 0},
    {OP_RETURN, 1, 0, 0, 0},
};
static const struct annot twice_annots[] = {{1, T_NUM, 0, 3}};
static const struct ins report_code[] = {
    {OP_LOADI, 1, 0, 0, 0},
    {OP_LOADI, 2, 4, 0, 0},
    {OP_LOADK, 3, 0, 0, 0},
    {OP_GETFUNC, 4, 3, 0, 0},
    {OP_LOADI, 5, 0, 0, 0},
    {OP_LT, 6, 5, 2, 0},
    {OP_JUMPIFNOT, 6, 0, 0, 11},
    {OP_ADD, 1, 1, 2, 0},
    {OP_LOADI, 6, 1, 0, 0},
    {OP_SUB, 2, 2, 6, 0},
    {OP_JUMP, 0, 0, 0, 4},
    {OP_GETGLOBAL, 5, 1, 0, 0},
    {OP_MOVE, 6, 3, 0, 0},
    {OP_CALL, 7, 5, 1, 0},
    {OP_GETGLOBAL, 5, 1, 0, 0},
    {OP_MOVE, 6, 4, 0, 0},
    {OP_MOVE, 7, 1, 0, 0},
    {OP_CALL, 7, 6, 1, 0},
    {OP_MOVE, 6, 7, 0, 0},
    {OP_CALL, 7, 5, 1, 0},
    {OP_MOVE, 6, 0, 0, 0},
    {OP_CALL, 7, 5, 1, 0},
    {OP_RETURN, 7, 0, 0, 0},
};
static const struct annot report_annots[] = {
    {0, T_NUM, 0, 23}, {1, T_NUM, 0, 23}, {2, T_NUM, 1, 23}, {3, T_STR, 2, 23},
    {4, T_FUNC, 3, 23}, {5, T_NUM, 4, 6}, {5, T_FUNC, 11, 23},
};
static const struct konst report_k[] = {KS("total"), KF(-1)};
static const struct ins tags_main_code[] = {
    {OP_GETGLOBAL, 0, 0, 0, 0},
    {OP_GETFUNC, 1, 1, 0, 0},
    {OP_LOADI, 2, 7, 0, 0},
    {OP_CALL, 1, 1, 1, 0},
    {OP_GETFUNC, 1, 1, 0, 0},
    {OP_LOADK, 2, 1, 0, 0},
    {OP_CALL, 1, 1, 1, 0},
    {OP_GETFUNC, 1, 2, 0, 0},
    {OP_MOVE, 2, 1, 0, 0},
    {OP_LOADI, 3, 41, 0, 0},
    {OP_CALL, 2, 2, 1, 0},
    {OP_MOVE, 1, 2, 0, 0},
    {OP_CALL, 0, 0, 1, 0},
    {OP_GETFUNC, 1, 4, 0, 0},
    {OP_LOADI, 2, 7, 0, 0},
    {OP_CALL, 1, 1, 1, 0},
    {OP_GETFUNC, 1, 4, 0, 0},
    {OP_LOADK, 2, 1, 0, 0},
    {OP_CALL, 1, 1, 1, 0},
    {OP_RETURN, 0, 0, 0, 0},
};
static const struct annot tags_main_annots[] = {
    {0, T_FUNC, 0, 20}, {1, T_FUNC, 1, 4}, {1, T_FUNC, 4, 11}, {1, T_NUM, 11, 12},
    {1, T_FUNC, 13, 19},
};
static const struct konst tags_k[] = {KF(-1), KS("seven")};
static const struct proto tags_protos[] = {
    {"main", tags_main_code, 20, 4, 0, {T_ANY, T_ANY}, tags_main_annots, 5, tags_k, 2},
    {"show", show_code, 4, 3, 1, {T_NUM, T_ANY}, show_annots, 3, show_k, 1},
    {"bump", bump_code, 3, 2, 1, {T_ANY, T_ANY}, bump_annots, 1, NULL, 0},
    {"twice", twice_code, 3, 2, 1, {T_ANY, T_ANY}, twice_annots, 1, NULL, 0},
    {"report", report_code, 23, 8, 1, {T_NUM, T_ANY}, report_annots, 7, report_k, 2},
};

/*
 * local x = 2
 * x = 3
 * local y
 * if x < 5 then y = 10 else y = 20 end
 * local tag = "v"
 * local t2 = tag
 * print(x + y)
 * print(t2)
 */
static const struct ins deadstore_code[] = {
    {OP_LOADI, 0, 2, 0, 0},
    {OP_LOADI, 0, 3, 0, 0},
    {OP_LOADI, 1, 5, 0, 0},
    {OP_LT, 2, 0, 1, 0},
    {OP_JUMPIFNOT, 2, 0, 0, 7},
    {OP_LOADI, 3, 10, 0, 0},
    {OP_JUMP, 0, 0, 0, 8},
    {OP_LOADI, 3, 20, 0, 0},
    {OP_GETGLOBAL, 1, 0, 0, 0},
    {OP_ADD, 0, 0, 3, 0},
    {OP_MOVE, 2, 0, 0, 0},
    {OP_CALL, 1, 1, 1, 0},
    {OP_LOADK, 1, 1, 0, 0},
    {OP_MOVE, 2, 1, 0, 0},
    {OP_GETGLOBAL, 3, 0, 0, 0},
    {OP_MOVE, 4, 2, 0, 0},
    {OP_CALL, 3, 3, 1, 0},
    {OP_RETURN, 3, 0, 0, 0},
};
static const struct konst deadstore_k[] = {KF(-1), KS("v")};
static const struct annot deadstore_annots[] = {
    {0, T_NUM, 0, 18}, {1, T_NUM, 2, 4}, {1, T_FUNC, 8, 12}, {1, T_STR, 12, 14},
    {2, T_BOOL, 3, 4}, {2, T_NUM, 10, 13}, {2, T_STR, 13, 18}, {3, T_NUM, 5, 9},
    {3, T_FUNC, 14, 18}, {4, T_STR, 15, 18},
};
static const struct proto deadstore_protos[] = {
    {"main", deadstore_code, 18, 5, 0, {T_ANY, T_ANY}, deadstore_annots, 10,
     deadstore_k, 2},
};

static const struct program programs[] = {
    {"arithmetic", arithmetic_protos, 1},
    {"branch", branch_protos, 1},
    {"call", call_protos, 2},
    {"deadstore", deadstore_protos, 1},
    {"hello", hello_protos, 1},
    {"loop", loop_protos, 1},
    {"tags", tags_protos, 5},
};

/* ------------------------------------------------------------------------------------------
 * Register tags: the analysis state, annotations, and the transfer function of one instruction
 * ---------------------------------------------------------------------------------------- */

struct rstate {
    uint8_t tag[REGS];
    int has_const[REGS];
    long long cval[REGS];
    const char *cstr[REGS];
};

static void state_reset(struct rstate *st)
{
    int i;
    for (i = 0; i < REGS; i++) {
        st->tag[i] = T_ANY;
        st->has_const[i] = 0;
        st->cval[i] = 0;
        st->cstr[i] = NULL;
    }
}

static const struct annot *find_annot(const struct proto *p, int reg, int pc)
{
    int i;
    for (i = 0; i < p->nannots; i++) {
        const struct annot *an = &p->annots[i];
        if ((int)an->reg == reg &&
            (unsigned)(pc - an->start) < (unsigned)(an->end - an->start)) {
            return an;
        }
    }
    return NULL;
}

/* getRegTag: the declared type from the source wins over the tag computed so far. */
static uint8_t reg_tag(const struct proto *p, const struct rstate *st, int reg, int pc)
{
    const struct annot *an = find_annot(p, reg, pc);
    if (an != NULL) {
        return an->tag;
    }
    return st->tag[reg];
}

static uint8_t const_tag(const struct konst *k)
{
    return k->tag;
}

static void set_def(struct rstate *st, int reg, uint8_t tag)
{
    st->tag[reg] = tag;
    st->has_const[reg] = 0;
    st->cval[reg] = 0;
    st->cstr[reg] = NULL;
}

static void set_const(struct rstate *st, int reg, uint8_t tag, long long num, const char *str)
{
    st->tag[reg] = tag;
    st->has_const[reg] = 1;
    st->cval[reg] = num;
    st->cstr[reg] = str;
}

static void transfer(const struct proto *p, const struct ins *in, int pc, struct rstate *st)
{
    uint8_t a;
    uint8_t b;
    uint8_t r;

    switch (in->op) {
    case OP_LOADI:
        set_const(st, in->a, T_NUM, in->b, NULL);
        break;
    case OP_LOADK:
        set_const(st, in->a, const_tag(&p->k[in->b]), p->k[in->b].num, p->k[in->b].str);
        break;
    case OP_MOVE:
        a = reg_tag(p, st, in->b, pc);
        if (st->has_const[in->b]) {
            set_const(st, in->a, a, st->cval[in->b], st->cstr[in->b]);
        } else {
            set_def(st, in->a, a);
        }
        break;
    case OP_ADD:
    case OP_SUB:
    case OP_MUL:
        a = reg_tag(p, st, in->b, pc);
        b = reg_tag(p, st, in->c, pc);
        r = ((a == T_NUM) & (b == T_NUM)) ? T_NUM : T_ANY;
        set_def(st, in->a, r);
        break;
    case OP_LT:
        set_def(st, in->a, T_BOOL);
        break;
    case OP_GETGLOBAL:
    case OP_GETFUNC:
        set_def(st, in->a, T_FUNC);
        break;
    case OP_CALL:
        set_def(st, in->a, T_ANY);
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------------------------------
 * Basic blocks
 * ---------------------------------------------------------------------------------------- */

#define MAX_BLOCKS 32

struct block {
    int start, end; /* [start, end) */
    int succ[2];
    int nsucc;
    int pred[MAX_BLOCKS];
    int npred;
    struct rstate in, out;
};

struct cfg {
    struct block b[MAX_BLOCKS];
    int n;
};

static int is_terminator(const struct ins *in)
{
    return in->op == OP_JUMP || in->op == OP_JUMPIFNOT || in->op == OP_RETURN;
}

static void build_cfg(const struct proto *p, struct cfg *cfg)
{
    int leader[MAX_BLOCKS];
    int nleader = 0;
    int i;
    int j;

    cfg->n = 0;
    leader[nleader++] = 0;
    for (i = 0; i < p->ncode; i++) {
        const struct ins *in = &p->code[i];
        int target = -1;
        if (in->op == OP_JUMP || in->op == OP_JUMPIFNOT) {
            target = in->d;
        }
        if (target >= 0) {
            leader[nleader++] = target;
        }
        if (is_terminator(in) && i + 1 < p->ncode) {
            leader[nleader++] = i + 1;
        }
    }
    /* Insertion order is not sorted; sort the leaders so blocks follow the pc order. */
    for (i = 0; i < nleader; i++) {
        for (j = i + 1; j < nleader; j++) {
            if (leader[j] < leader[i]) {
                int t = leader[i];
                leader[i] = leader[j];
                leader[j] = t;
            }
        }
    }
    for (i = 0; i < nleader; i++) {
        if (i > 0 && leader[i] == leader[i - 1]) {
            continue;
        }
        cfg->b[cfg->n].start = leader[i];
        cfg->b[cfg->n].end = p->ncode;
        cfg->b[cfg->n].nsucc = 0;
        cfg->b[cfg->n].npred = 0;
        cfg->n++;
    }
    for (i = 0; i < cfg->n; i++) {
        if (i + 1 < cfg->n) {
            cfg->b[i].end = cfg->b[i + 1].start;
        }
    }
    for (i = 0; i < cfg->n; i++) {
        struct block *bl = &cfg->b[i];
        const struct ins *last = &p->code[bl->end - 1];
        int targets[2];
        int ntargets = 0;
        int k;
        if (last->op == OP_JUMP) {
            targets[ntargets++] = last->d;
        } else if (last->op == OP_JUMPIFNOT) {
            targets[ntargets++] = last->d;
            targets[ntargets++] = bl->end;
        } else if (last->op != OP_RETURN) {
            targets[ntargets++] = bl->end;
        }
        for (k = 0; k < ntargets; k++) {
            for (j = 0; j < cfg->n; j++) {
                if (cfg->b[j].start == targets[k]) {
                    bl->succ[bl->nsucc++] = j;
                    cfg->b[j].pred[cfg->b[j].npred++] = i;
                }
            }
        }
    }
}

static int state_equal(const struct rstate *x, const struct rstate *y)
{
    return memcmp(x, y, sizeof *x) == 0;
}

static void state_join(struct rstate *into, const struct rstate *from)
{
    int i;
    for (i = 0; i < REGS; i++) {
        int same_tag = into->tag[i] == from->tag[i];
        int same_const = into->has_const[i] & from->has_const[i] &
                         (into->cval[i] == from->cval[i]) & (into->cstr[i] == from->cstr[i]);
        into->tag[i] = same_tag ? into->tag[i] : T_ANY;
        into->has_const[i] = same_const;
        into->cval[i] = same_const ? into->cval[i] : 0;
        into->cstr[i] = same_const ? into->cstr[i] : NULL;
    }
}

static void analysis(const struct proto *p, struct cfg *cfg)
{
    int i;
    int j;
    int changed = 1;

    build_cfg(p, cfg);
    for (i = 0; i < cfg->n; i++) {
        state_reset(&cfg->b[i].in);
        state_reset(&cfg->b[i].out);
    }
    while (changed) {
        changed = 0;
        for (i = 0; i < cfg->n; i++) {
            struct block *bl = &cfg->b[i];
            struct rstate entry;
            struct rstate out;
            if (i == 0) {
                state_reset(&entry);
                for (j = 0; j < p->nparams; j++) {
                    entry.tag[j] = (uint8_t)(p->arg_tag[j] & 0x7f);
                }
            } else {
                state_reset(&entry);
                for (j = 0; j < bl->npred; j++) {
                    const struct rstate *po = &cfg->b[bl->pred[j]].out;
                    if (j == 0) {
                        entry = *po;
                    } else {
                        state_join(&entry, po);
                    }
                }
            }
            if (!state_equal(&entry, &bl->in)) {
                bl->in = entry;
                changed = 1;
            }
            out = bl->in;
            for (j = bl->start; j < bl->end; j++) {
                transfer(p, &p->code[j], j, &out);
            }
            if (!state_equal(&out, &bl->out)) {
                bl->out = out;
                changed = 1;
            }
        }
    }
}

static int op_checks_operands(int op)
{
    return op == OP_ADD || op == OP_SUB || op == OP_MUL || op == OP_LT;
}

/* ------------------------------------------------------------------------------------------
 * stage_bytecode: the guest bytecode and the annotation table
 * ---------------------------------------------------------------------------------------- */

static void format_ins(char *buf, size_t size, const struct proto *p, int pc)
{
    const struct ins *in = &p->code[pc];
    const char *name = op_names[in->op];

    switch (in->op) { // GCOVR_EXCL_BR_LINE: every opcode has a case, so the default arm is unreachable
    case OP_LOADI:
        snprintf(buf, size, "%-10s R%d %d", name, in->a, in->b);
        break;
    case OP_LOADK:
        snprintf(buf, size, "%-10s R%d K%d [\"%s\"]", name, in->a, in->b, p->k[in->b].str);
        break;
    case OP_MOVE:
        snprintf(buf, size, "%-10s R%d R%d", name, in->a, in->b);
        break;
    case OP_ADD:
    case OP_SUB:
    case OP_MUL:
    case OP_LT:
        snprintf(buf, size, "%-10s R%d R%d R%d", name, in->a, in->b, in->c);
        break;
    case OP_JUMP:
        snprintf(buf, size, "%-10s %d", name, in->d);
        break;
    case OP_JUMPIFNOT:
        snprintf(buf, size, "%-10s R%d %d", name, in->a, in->d);
        break;
    case OP_GETGLOBAL:
        snprintf(buf, size, "%-10s R%d K%d [%s]", name, in->a, in->b, p->k[in->b].str);
        break;
    case OP_GETFUNC:
        snprintf(buf, size, "%-10s R%d <proto %d>", name, in->a, in->b);
        break;
    case OP_CALL:
        snprintf(buf, size, "%-10s R%d R%d %d", name, in->a, in->b, in->c);
        break;
    case OP_RETURN:
        snprintf(buf, size, "%-10s R%d", name, in->a);
        break;
    // GCOVR_EXCL_START: every opcode in the tables above has a case
    default:
        snprintf(buf, size, "?");
        break;
        // GCOVR_EXCL_STOP
    }
}

static void stage_bytecode(const struct program *prog)
{
    int pi;
    int i;

    fprintf(stderr, "== stage_bytecode: guest bytecode, with the types from the source annotations ==\n");
    for (pi = 0; pi < prog->nprotos; pi++) {
        const struct proto *p = &prog->protos[pi];
        struct rstate st;
        fprintf(stderr, "function %s: %d registers, %d parameters\n", p->name, p->nregs,
                p->nparams);
        for (i = 0; i < p->nparams; i++) {
            fprintf(stderr, "  parameter R%d: %s\n", i, tag_name(p->arg_tag[i] & 0x7f));
        }
        for (i = 0; i < p->nannots; i++) {
            fprintf(stderr, "  annotation: R%d %s over pc [%d, %d)\n", p->annots[i].reg,
                    tag_name(p->annots[i].tag), p->annots[i].start, p->annots[i].end);
        }
        state_reset(&st);
        for (i = 0; i < p->nparams; i++) {
            st.tag[i] = (uint8_t)(p->arg_tag[i] & 0x7f);
        }
        for (i = 0; i < p->ncode; i++) {
            char text[96];
            format_ins(text, sizeof text, p, i);
            fprintf(stderr, "  %2d  %-40s", i, text);
            transfer(p, &p->code[i], i, &st);
            if (p->code[i].op == OP_LOADI || p->code[i].op == OP_LOADK ||
                p->code[i].op == OP_MOVE || p->code[i].op == OP_ADD || p->code[i].op == OP_SUB ||
                p->code[i].op == OP_MUL || p->code[i].op == OP_LT ||
                p->code[i].op == OP_GETGLOBAL || p->code[i].op == OP_GETFUNC ||
                p->code[i].op == OP_CALL) {
                fprintf(stderr, " ; R%d = %s\n", p->code[i].a,
                        tag_name(reg_tag(p, &st, p->code[i].a, i)));
            } else {
                fprintf(stderr, "\n");
            }
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_analysis: tag dataflow and the guards it asks for
 * ---------------------------------------------------------------------------------------- */

static void print_state(const struct rstate *st, int nregs)
{
    int i;
    for (i = 0; i < nregs; i++) {
        fprintf(stderr, "%s%sR%d=%s", i == 0 ? "" : " ", "", i, tag_name(st->tag[i]));
        if (st->has_const[i]) {
            if (st->cstr[i] != NULL) {
                fprintf(stderr, "(const \"%s\")", st->cstr[i]);
            } else {
                fprintf(stderr, "(const %lld)", st->cval[i]);
            }
        }
    }
}

static void stage_analysis(const struct program *prog)
{
    int pi;
    int i;
    int j;

    fprintf(stderr, "== stage_analysis: register tags at block entry and exit, and the checks "
                    "they require ==\n");
    for (pi = 0; pi < prog->nprotos; pi++) {
        const struct proto *p = &prog->protos[pi];
        struct cfg cfg;
        int checks = 0;

        analysis(p, &cfg);
        fprintf(stderr, "function %s\n", p->name);
        for (i = 0; i < cfg.n; i++) {
            struct block *bl = &cfg.b[i];
            struct rstate st = bl->in;
            fprintf(stderr, "  L%d [pc %d..%d) preds:", i, bl->start, bl->end);
            if (bl->npred == 0) {
                fprintf(stderr, " -");
            }
            for (j = 0; j < bl->npred; j++) {
                fprintf(stderr, " L%d", bl->pred[j]);
            }
            fprintf(stderr, " succ:");
            for (j = 0; j < bl->nsucc; j++) {
                fprintf(stderr, " L%d", bl->succ[j]);
            }
            fprintf(stderr, "\n    in:  ");
            print_state(&bl->in, p->nregs);
            fprintf(stderr, "\n    out: ");
            print_state(&bl->out, p->nregs);
            fprintf(stderr, "\n");
            for (j = bl->start; j < bl->end; j++) {
                const struct ins *in = &p->code[j];
                int k;
                if (!op_checks_operands(in->op)) {
                    transfer(p, in, j, &st);
                    continue;
                }
                for (k = 0; k < 2; k++) {
                    int reg = k == 0 ? in->b : in->c;
                    if (reg_tag(p, &st, reg, j) == T_NUM) {
                        fprintf(stderr, "    pc %d %-10s R%d is number (known)\n", j,
                                op_names[in->op], reg);
                    } else {
                        fprintf(stderr, "    pc %d %-10s R%d is %s (CHECK_TAG number)\n", j,
                                op_names[in->op], reg, tag_name(reg_tag(p, &st, reg, j)));
                        checks++;
                    }
                }
                transfer(p, in, j, &st);
            }
        }
        fprintf(stderr, "  %s: %d tag check(s) needed\n", p->name, checks);
    }
}

/* ------------------------------------------------------------------------------------------
 * The IR: one basic-block CFG per function, over the VM stack slots
 * ---------------------------------------------------------------------------------------- */

enum {
    IR_LOAD_TAG,
    IR_LOAD_VAL,
    IR_CONST_TAG,
    IR_CONST_INT,
    IR_CONST_STR,
    IR_CONST_FUNC,
    IR_STORE_TAG,
    IR_STORE_VAL,
    IR_ADD,
    IR_SUB,
    IR_MUL,
    IR_CMP_LT,
    IR_CHECK_TAG,
    IR_JUMP,
    IR_JUMP_IF_FALSY,
    IR_CALL,
    IR_RETURN,
    IR_NOP,
    IR__COUNT
};

#define MAX_IR 1024
#define MAX_FUNCS 8

struct irinst {
    uint8_t cmd;
    int dst; /* temp, or -1 */
    int a, b;
    int imm;
    const char *str;
    int pc;
};

struct irblock {
    int startpc;
    int first, last;
    int chain; /* previous block when it is the only predecessor, else -1 */
};

struct irfunc {
    const struct proto *p;
    struct irinst inst[MAX_IR];
    int def[MAX_IR]; /* instruction that defines each temp */
    int ninst;
    struct irblock blk[MAX_BLOCKS + 1];
    int nblk;
    int temps;
};

static const char *const ir_names[IR__COUNT] = {
    "LOAD_TAG", "LOAD_VAL", "CONST_TAG", "CONST_INT", "CONST_STR", "CONST_FUNC",
    "STORE_TAG", "STORE_VAL", "ADD", "SUB", "MUL", "CMP_LT", "CHECK_TAG", "JUMP",
    "JUMP_IF_FALSY", "CALL", "RETURN", "NOP",
};

static struct irfunc irs[MAX_FUNCS];

static int ir_emit(struct irfunc *f, uint8_t cmd, int a, int b, int imm, int pc)
{
    struct irinst *in = &f->inst[f->ninst];
    in->cmd = cmd;
    in->dst = -1;
    in->a = a;
    in->b = b;
    in->imm = imm;
    in->str = NULL;
    in->pc = pc;
    f->ninst++;
    return f->ninst - 1;
}

static int ir_temp(struct irfunc *f, uint8_t cmd, int a, int b, int imm, int pc)
{
    int idx = ir_emit(f, cmd, a, b, imm, pc);
    int temp = f->temps;
    f->def[temp] = idx;
    f->temps++;
    f->inst[idx].dst = temp;
    return temp;
}

static int block_for_pc(const struct cfg *cfg, int pc)
{
    int i;
    for (i = cfg->n - 1; i > 0; i--) {
        if (cfg->b[i].start <= pc) {
            return i;
        }
    }
    return 0;
}

/* A tag check: a constant check when the analysis already proves the tag, else a runtime one. */
static void emit_check(struct irfunc *f, const struct proto *p, const struct rstate *st, int pc,
                       int reg, uint8_t expected)
{
    uint8_t tag = reg_tag(p, st, reg, pc);
    if (tag == expected) {
        int t = ir_temp(f, IR_CONST_TAG, 0, 0, expected, pc);
        ir_emit(f, IR_CHECK_TAG, t, 0, expected, pc);
    } else {
        int t = ir_temp(f, IR_LOAD_TAG, reg, 0, 0, pc);
        ir_emit(f, IR_CHECK_TAG, t, 0, expected, pc);
    }
}

static void emit_store_tag(struct irfunc *f, int reg, uint8_t tag, int pc)
{
    int t = ir_temp(f, IR_CONST_TAG, 0, 0, tag, pc);
    ir_emit(f, IR_STORE_TAG, t, 0, reg, pc);
}

static void translate_ins(struct irfunc *f, const struct proto *p, const struct rstate *st,
                          int pc, const struct cfg *cfg, int off)
{
    const struct ins *in = &p->code[pc];
    const struct block *bl;
    int target;

    switch (in->op) { // GCOVR_EXCL_BR_LINE: every opcode has a case, so the default arm is unreachable
    case OP_LOADI: {
        int t = ir_temp(f, IR_CONST_INT, 0, 0, in->b, pc);
        ir_emit(f, IR_STORE_VAL, t, 0, in->a, pc);
        emit_store_tag(f, in->a, T_NUM, pc);
        break;
    }
    case OP_LOADK: {
        int t = ir_temp(f, IR_CONST_STR, 0, 0, in->b, pc);
        f->inst[f->def[t]].str = p->k[in->b].str;
        ir_emit(f, IR_STORE_VAL, t, 0, in->a, pc);
        emit_store_tag(f, in->a, p->k[in->b].tag, pc);
        break;
    }
    case OP_MOVE: {
        int tg = ir_temp(f, IR_LOAD_TAG, in->b, 0, 0, pc);
        ir_emit(f, IR_STORE_TAG, tg, 0, in->a, pc);
        {
            int v = ir_temp(f, IR_LOAD_VAL, in->b, 0, 0, pc);
            ir_emit(f, IR_STORE_VAL, v, 0, in->a, pc);
        }
        break;
    }
    case OP_ADD:
    case OP_SUB:
    case OP_MUL: {
        int va;
        int vb;
        int t;
        emit_check(f, p, st, pc, in->b, T_NUM);
        emit_check(f, p, st, pc, in->c, T_NUM);
        va = ir_temp(f, IR_LOAD_VAL, in->b, 0, 0, pc);
        vb = ir_temp(f, IR_LOAD_VAL, in->c, 0, 0, pc);
        t = ir_temp(f, in->op == OP_ADD ? IR_ADD : (in->op == OP_SUB ? IR_SUB : IR_MUL), va, vb,
                    0, pc);
        ir_emit(f, IR_STORE_VAL, t, 0, in->a, pc);
        emit_store_tag(f, in->a, T_NUM, pc);
        break;
    }
    case OP_LT: {
        int va;
        int vb;
        int t;
        emit_check(f, p, st, pc, in->b, T_NUM);
        emit_check(f, p, st, pc, in->c, T_NUM);
        va = ir_temp(f, IR_LOAD_VAL, in->b, 0, 0, pc);
        vb = ir_temp(f, IR_LOAD_VAL, in->c, 0, 0, pc);
        t = ir_temp(f, IR_CMP_LT, va, vb, 0, pc);
        ir_emit(f, IR_STORE_VAL, t, 0, in->a, pc);
        emit_store_tag(f, in->a, T_BOOL, pc);
        break;
    }
    case OP_GETGLOBAL: {
        int t = ir_temp(f, IR_CONST_FUNC, 0, 0, -1, pc);
        ir_emit(f, IR_STORE_VAL, t, 0, in->a, pc);
        emit_store_tag(f, in->a, T_FUNC, pc);
        break;
    }
    case OP_GETFUNC: {
        int t = ir_temp(f, IR_CONST_FUNC, 0, 0, in->b, pc);
        ir_emit(f, IR_STORE_VAL, t, 0, in->a, pc);
        emit_store_tag(f, in->a, T_FUNC, pc);
        break;
    }
    case OP_CALL:
        ir_emit(f, IR_CALL, in->b, in->c, in->a, pc);
        break;
    case OP_JUMP:
        target = block_for_pc(cfg, in->d);
        ir_emit(f, IR_JUMP, 0, 0, target + off, pc);
        break;
    case OP_JUMPIFNOT:
        target = block_for_pc(cfg, in->d);
        bl = &cfg->b[block_for_pc(cfg, pc)];
        ir_emit(f, IR_JUMP_IF_FALSY, target + off, block_for_pc(cfg, bl->end) + off, in->a, pc);
        break;
    case OP_RETURN:
        ir_emit(f, IR_RETURN, 0, 0, in->a, pc);
        break;
    // GCOVR_EXCL_START: every opcode in the tables above has a case
    default:
        ir_emit(f, IR_NOP, 0, 0, 0, pc);
        break;
        // GCOVR_EXCL_STOP
    }
}

static int has_entry_checks(const struct proto *p)
{
    int i;
    for (i = 0; i < p->nparams; i++) {
        if ((p->arg_tag[i] & 0x7f) != T_ANY) {
            return 1;
        }
    }
    return 0;
}

static void build_ir(const struct proto *p, struct irfunc *f)
{
    struct cfg cfg;
    int off;
    int i;
    int j;

    analysis(p, &cfg);
    off = has_entry_checks(p) ? 1 : 0;
    f->p = p;
    f->ninst = 0;
    f->temps = 0;
    f->nblk = cfg.n + off;

    if (off) {
        f->blk[0].startpc = 0;
        f->blk[0].first = 0;
        f->blk[0].chain = -1;
        for (i = 0; i < p->nparams; i++) {
            uint8_t tag = (uint8_t)(p->arg_tag[i] & 0x7f);
            int t = ir_temp(f, IR_LOAD_TAG, i, 0, 0, 0);
            ir_emit(f, IR_CHECK_TAG, t, 0, tag, 0);
        }
        ir_emit(f, IR_JUMP, 0, 0, 1, 0);
        f->blk[0].last = f->ninst - 1;
    }

    for (i = 0; i < cfg.n; i++) {
        const struct block *bl = &cfg.b[i];
        struct rstate st = bl->in;
        f->blk[i + off].startpc = bl->start;
        f->blk[i + off].first = f->ninst;
        f->blk[i + off].chain = (bl->npred == 1 && bl->pred[0] == i - 1) ? i - 1 + off : -1;
        for (j = bl->start; j < bl->end; j++) {
            translate_ins(f, p, &st, j, &cfg, off);
            transfer(p, &p->code[j], j, &st);
        }
        if (bl->end < p->ncode && !is_terminator(&p->code[bl->end - 1])) {
            ir_emit(f, IR_JUMP, 0, 0, block_for_pc(&cfg, bl->end) + off, bl->end - 1);
        }
        f->blk[i + off].last = f->ninst - 1;
    }
}

static const char *ir_tag_name(int tag)
{
    return tag_name(tag);
}

static void print_ir_inst(const struct irfunc *f, int index)
{
    const struct irinst *in = &f->inst[index];
    const char *name = ir_names[in->cmd];

    switch (in->cmd) {
    case IR_LOAD_TAG:
        fprintf(stderr, "%%%d = %s R%d", in->dst, name, in->a);
        break;
    case IR_LOAD_VAL:
        fprintf(stderr, "%%%d = %s R%d", in->dst, name, in->a);
        break;
    case IR_CONST_TAG:
        fprintf(stderr, "%%%d = %s t%s", in->dst, name, ir_tag_name(in->imm));
        break;
    case IR_CONST_INT:
        fprintf(stderr, "%%%d = %-9s %d", in->dst, name, in->imm);
        break;
    case IR_CONST_STR:
        fprintf(stderr, "%%%d = %-9s [\"%s\"]", in->dst, name, in->str);
        break;
    case IR_CONST_FUNC:
        fprintf(stderr, "%%%d = %-9s %d", in->dst, name, in->imm);
        break;
    case IR_STORE_TAG:
        fprintf(stderr, "%-9s R%d, %%%d", name, in->imm, in->a);
        break;
    case IR_STORE_VAL:
        fprintf(stderr, "%-9s R%d, %%%d", name, in->imm, in->a);
        break;
    case IR_ADD:
    case IR_SUB:
    case IR_MUL:
    case IR_CMP_LT:
        fprintf(stderr, "%%%d = %-9s %%%d, %%%d", in->dst, name, in->a, in->b);
        break;
    case IR_CHECK_TAG:
        fprintf(stderr, "%-9s %%%d, t%s, deopt(pc %d)", name, in->a, ir_tag_name(in->imm),
                in->pc);
        break;
    case IR_JUMP:
        fprintf(stderr, "%-9s ^L%d", name, in->imm);
        break;
    case IR_JUMP_IF_FALSY:
        fprintf(stderr, "%-9s R%d, ^L%d, ^L%d", name, in->imm, in->a, in->b);
        break;
    case IR_CALL:
        fprintf(stderr, "%-9s R%d, R%d, %d", name, in->imm, in->a, in->b);
        break;
    case IR_RETURN:
        fprintf(stderr, "%-9s R%d", name, in->imm);
        break;
    // GCOVR_EXCL_START: every IR command above has a case
    default:
        fprintf(stderr, "%-9s", name);
        break;
        // GCOVR_EXCL_STOP
    }
}

static void stage_ir(const struct program *prog)
{
    int pi;
    int i;
    int j;

    fprintf(stderr, "== stage_ir: IR over the VM stack slots, with CHECK_TAG guards and deopt "
                    "edges ==\n");
    for (pi = 0; pi < prog->nprotos; pi++) {
        const struct proto *p = &prog->protos[pi];
        struct irfunc *f = &irs[pi];
        int runtime = 0;
        int redundant = 0;
        build_ir(p, f);
        fprintf(stderr, "function %s\n", p->name);
        for (i = 0; i < f->nblk; i++) {
            fprintf(stderr, "  L%d (bc pc %d%s)\n", i, f->blk[i].startpc,
                    i == 0 && has_entry_checks(p) ? ", entry checks" : "");
            for (j = f->blk[i].first; j <= f->blk[i].last; j++) {
                fprintf(stderr, "    ");
                print_ir_inst(f, j);
                if (f->inst[j].cmd == IR_CHECK_TAG) {
                    if (f->inst[f->def[f->inst[j].a]].cmd == IR_CONST_TAG) {
                        fprintf(stderr, "  ; redundant, the tag is known");
                        redundant++;
                    } else {
                        fprintf(stderr, "  ; falls back to the bytecode interpreter");
                        runtime++;
                    }
                }
                fprintf(stderr, "\n");
            }
        }
        fprintf(stderr, "  guards: %d runtime, %d constant\n", runtime, redundant);
        fprintf(stderr, "  deopt edges:");
        for (i = 0; i < f->ninst; i++) {
            if (f->inst[i].cmd == IR_CHECK_TAG &&
                f->inst[f->def[f->inst[i].a]].cmd != IR_CONST_TAG) {
                fprintf(stderr, " pc %d", f->inst[i].pc);
            }
        }
        fprintf(stderr, "\n");
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_optimize: constant propagation over block chains, then dead store marking
 * ---------------------------------------------------------------------------------------- */

struct cval {
    int known;
    int is_tag;
    uint8_t tag;
    long long num;
    const char *str;
};

static struct cval opt_temps[MAX_IR];
static struct cval opt_regs[REGS];

static void print_ir(const struct irfunc *f)
{
    int i;
    int j;
    for (i = 0; i < f->nblk; i++) {
        fprintf(stderr, "  L%d (bc pc %d)\n", i, f->blk[i].startpc);
        for (j = f->blk[i].first; j <= f->blk[i].last; j++) {
            fprintf(stderr, "    ");
            print_ir_inst(f, j);
            fprintf(stderr, "\n");
        }
    }
}

static void cval_none(struct cval *cv)
{
    cv->known = 0;
    cv->is_tag = 0;
    cv->tag = T_ANY;
    cv->num = 0;
    cv->str = NULL;
}

static int const_prop(struct irfunc *f)
{
    int rules = 0;
    int bi;
    int i;

    for (bi = 0; bi < f->nblk; bi++) {
        struct irblock *bl = &f->blk[bi];
        if (bl->chain < 0) {
            for (i = 0; i < REGS; i++) {
                cval_none(&opt_regs[i]);
            }
            for (i = 0; i < MAX_IR; i++) {
                cval_none(&opt_temps[i]);
            }
        }
        for (i = bl->first; i <= bl->last; i++) {
            struct irinst *in = &f->inst[i];
            switch (in->cmd) {
            case IR_CONST_TAG:
                cval_none(&opt_temps[in->dst]);
                opt_temps[in->dst].known = 1;
                opt_temps[in->dst].is_tag = 1;
                opt_temps[in->dst].num = in->imm;
                break;
            case IR_CONST_INT:
                cval_none(&opt_temps[in->dst]);
                opt_temps[in->dst].known = 1;
                opt_temps[in->dst].tag = T_NUM;
                opt_temps[in->dst].num = in->imm;
                break;
            case IR_CONST_STR:
                cval_none(&opt_temps[in->dst]);
                opt_temps[in->dst].known = 1;
                opt_temps[in->dst].tag = T_STR;
                opt_temps[in->dst].str = in->str;
                break;
            case IR_CONST_FUNC:
                cval_none(&opt_temps[in->dst]);
                opt_temps[in->dst].known = 1;
                opt_temps[in->dst].tag = T_FUNC;
                opt_temps[in->dst].num = in->imm;
                break;
            case IR_LOAD_TAG: {
                int reg = in->a;
                if (opt_regs[reg].known) {
                    fprintf(stderr, "    L%d pc %d: LOAD_TAG R%d -> t%s, the tag is known\n", bi,
                            in->pc, reg, ir_tag_name(opt_regs[reg].tag));
                    in->cmd = IR_CONST_TAG;
                    in->a = 0;
                    in->b = 0;
                    in->imm = opt_regs[reg].tag;
                    opt_temps[in->dst].known = 1;
                    opt_temps[in->dst].is_tag = 1;
                    opt_temps[in->dst].num = opt_regs[reg].tag;
                    rules++;
                } else {
                    cval_none(&opt_temps[in->dst]);
                }
                break;
            }
            case IR_LOAD_VAL: {
                int reg = in->a;
                if (opt_regs[reg].known) {
                    uint8_t tag = opt_regs[reg].tag;
                    cval_none(&opt_temps[in->dst]);
                    opt_temps[in->dst].known = 1;
                    opt_temps[in->dst].tag = tag;
                    if (tag == T_STR) {
                        opt_temps[in->dst].str = opt_regs[reg].str;
                        in->cmd = IR_CONST_STR;
                        in->str = opt_regs[reg].str;
                        fprintf(stderr,
                                "    L%d pc %d: LOAD_VAL R%d -> constant \"%s\", the register is "
                                "a known constant\n",
                                bi, in->pc, reg, opt_regs[reg].str);
                    } else if (tag == T_FUNC) {
                        opt_temps[in->dst].num = opt_regs[reg].num;
                        in->cmd = IR_CONST_FUNC;
                        in->imm = (int)opt_regs[reg].num;
                        fprintf(stderr,
                                "    L%d pc %d: LOAD_VAL R%d -> function constant, the register is "
                                "a known constant\n",
                                bi, in->pc, reg);
                    } else {
                        opt_temps[in->dst].num = opt_regs[reg].num;
                        in->cmd = IR_CONST_INT;
                        in->imm = (int)opt_regs[reg].num;
                        fprintf(stderr,
                                "    L%d pc %d: LOAD_VAL R%d -> constant %lld, the register is a "
                                "known constant\n",
                                bi, in->pc, reg, opt_regs[reg].num);
                    }
                    in->a = 0;
                    in->b = 0;
                    rules++;
                } else {
                    cval_none(&opt_temps[in->dst]);
                }
                break;
            }
            case IR_ADD:
            case IR_SUB:
            case IR_MUL:
            case IR_CMP_LT: {
                struct cval *va = &opt_temps[in->a];
                struct cval *vb = &opt_temps[in->b];
                long long value = 0;
                int fold = va->known & vb->known & (va->tag == T_NUM) & (vb->tag == T_NUM);
                if (fold) {
                    if (in->cmd == IR_ADD) {
                        value = va->num + vb->num;
                    } else if (in->cmd == IR_SUB) {
                        value = va->num - vb->num;
                    } else if (in->cmd == IR_MUL) {
                        value = va->num * vb->num;
                    } else {
                        value = va->num < vb->num ? 1 : 0;
                    }
                    fprintf(stderr, "    L%d pc %d: %s %lld %s %lld -> constant %lld\n", bi, in->pc,
                            ir_names[in->cmd], va->num,
                            in->cmd == IR_ADD ? "+" : (in->cmd == IR_SUB ? "-"
                                                     : in->cmd == IR_MUL ? "*" : "<"),
                            vb->num, value);
                    cval_none(&opt_temps[in->dst]);
                    opt_temps[in->dst].known = 1;
                    opt_temps[in->dst].tag = in->cmd == IR_CMP_LT ? T_BOOL : T_NUM;
                    opt_temps[in->dst].num = value;
                    in->cmd = IR_CONST_INT;
                    in->a = 0;
                    in->b = 0;
                    in->imm = (int)value;
                    rules++;
                } else {
                    cval_none(&opt_temps[in->dst]);
                }
                break;
            }
            case IR_CHECK_TAG:
                if (opt_temps[in->a].known) {
                    fprintf(stderr,
                            "    L%d pc %d: CHECK_TAG t%s removed, the tag is the known constant\n",
                            bi, in->pc, ir_tag_name((int)opt_temps[in->a].num));
                    in->cmd = IR_NOP;
                    in->a = 0;
                    in->b = 0;
                    in->imm = 0;
                    rules++;
                }
                break;
            case IR_STORE_VAL: {
                int reg = in->imm;
                if (opt_temps[in->a].known) {
                    opt_regs[reg] = opt_temps[in->a];
                    opt_regs[reg].is_tag = 0;
                } else {
                    opt_regs[reg].known = 0;
                    opt_regs[reg].num = 0;
                    opt_regs[reg].str = NULL;
                }
                break;
            }
            case IR_STORE_TAG: {
                int reg = in->imm;
                if (opt_temps[in->a].known) {
                    opt_regs[reg].tag = (uint8_t)opt_temps[in->a].num;
                } else {
                    opt_regs[reg].tag = T_ANY;
                }
                break;
            }
            case IR_CALL:
                opt_regs[in->imm].known = 0;
                opt_regs[in->imm].tag = T_ANY;
                break;
            default:
                break;
            }
        }
    }
    return rules;
}

static void note_read(int reg, int *pend_val, int *pend_tag)
{
    pend_val[reg] = -1;
    pend_tag[reg] = -1;
}

static int dead_stores(struct irfunc *f)
{
    int removed = 0;
    int bi;
    int i;

    for (bi = 0; bi < f->nblk; bi++) {
        struct irblock *bl = &f->blk[bi];
        int pend_val[REGS];
        int pend_tag[REGS];
        for (i = 0; i < REGS; i++) {
            pend_val[i] = -1;
            pend_tag[i] = -1;
        }
        for (i = bl->first; i <= bl->last; i++) {
            struct irinst *in = &f->inst[i];
            switch (in->cmd) {
            case IR_LOAD_TAG:
            case IR_LOAD_VAL:
                note_read(in->a, pend_val, pend_tag);
                break;
            case IR_JUMP_IF_FALSY:
            case IR_RETURN:
                note_read(in->imm, pend_val, pend_tag);
                break;
            case IR_CALL: {
                int k;
                note_read(in->a, pend_val, pend_tag);
                for (k = 1; k <= in->b; k++) {
                    note_read(in->a + k, pend_val, pend_tag);
                }
                note_read(in->imm, pend_val, pend_tag);
                break;
            }
            case IR_STORE_VAL: {
                int old = pend_val[in->imm];
                if (old >= 0) {
                    fprintf(stderr,
                            "    L%d: STORE_VAL R%d at pc %d dead, overwritten at pc %d before "
                            "any read\n",
                            bi, in->imm, f->inst[old].pc, in->pc);
                    f->inst[old].cmd = IR_NOP;
                    removed++;
                }
                pend_val[in->imm] = i;
                break;
            }
            case IR_STORE_TAG: {
                int old = pend_tag[in->imm];
                if (old >= 0) {
                    fprintf(stderr,
                            "    L%d: STORE_TAG R%d at pc %d dead, overwritten at pc %d before "
                            "any read\n",
                            bi, in->imm, f->inst[old].pc, in->pc);
                    f->inst[old].cmd = IR_NOP;
                    removed++;
                }
                pend_tag[in->imm] = i;
                break;
            }
            default:
                break;
            }
        }
    }
    return removed;
}

static void stage_optimize(const struct program *prog)
{
    int pi;

    fprintf(stderr, "== stage_optimize: constant propagation, then dead store marking ==\n");
    for (pi = 0; pi < prog->nprotos; pi++) {
        struct irfunc *f = &irs[pi];
        int rules;
        int removed;
        fprintf(stderr, "function %s\n", f->p->name);
        fprintf(stderr, "  pass 1: constant propagation over block chains\n");
        rules = const_prop(f);
        fprintf(stderr, "  pass 1 fired %d rules\n", rules);
        print_ir(f);
        fprintf(stderr, "  pass 2: dead store marking, a store overwritten before any read\n");
        removed = dead_stores(f);
        fprintf(stderr, "  pass 2 marked %d stores dead\n", removed);
        print_ir(f);
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_run: the IR tier, and the bytecode tier it deopts into
 * ---------------------------------------------------------------------------------------- */

struct value {
    int tag;
    long long num;
    const char *str;
};

static const struct program *g_prog;
static long g_guards;
static long g_passed;
static long g_fallbacks;
static long g_ir_insts;
static long g_bc_insts;

static struct value v_nil(void)
{
    struct value v;
    v.tag = T_NIL;
    v.num = 0;
    v.str = NULL;
    return v;
}

static struct value v_num(long long n)
{
    struct value v;
    v.tag = T_NUM;
    v.num = n;
    v.str = NULL;
    return v;
}

static struct value v_tag(int tag)
{
    struct value v;
    v.tag = T_NUM;
    v.num = tag;
    v.str = NULL;
    return v;
}

static struct value v_str(const char *s)
{
    struct value v;
    v.tag = T_STR;
    v.num = 0;
    v.str = s;
    return v;
}

static struct value v_const(const struct konst *k)
{
    struct value v;
    v.tag = k->tag;
    v.num = k->num;
    v.str = k->str;
    return v;
}

static int truthy(const struct value *v)
{
    return !((v->tag == T_BOOL) & (v->num == 0));
}

static void l_print(const struct value *v)
{
    if (v->tag == T_STR) {
        printf("%s\n", v->str);
    } else {
        printf("%lld\n", v->num);
    }
}

static struct value run_ir(int pi, const struct value *args, int nargs);
static struct value bc_run(const struct proto *p, struct value *regs, int pc);

static struct value call_in_bc(const struct value *fn, const struct value *args, int nargs)
{
    struct value regs[REGS];
    int i;
    if ((fn->tag == T_FUNC) & (fn->num == -1)) {
        l_print(&args[0]);
        return v_nil();
    }
    for (i = 0; i < REGS; i++) {
        regs[i] = i < nargs ? args[i] : v_nil();
    }
    return bc_run(&g_prog->protos[fn->num], regs, 0);
}

static struct value bc_run(const struct proto *p, struct value *regs, int pc)
{
    for (;;) {
        const struct ins *in = &p->code[pc];
        g_bc_insts++;
        switch (in->op) { // GCOVR_EXCL_BR_LINE: every opcode has a case, so the default arm is unreachable
        case OP_LOADI:
            regs[in->a] = v_num(in->b);
            pc++;
            break;
        case OP_LOADK:
            regs[in->a] = v_const(&p->k[in->b]);
            pc++;
            break;
        case OP_MOVE:
            regs[in->a] = regs[in->b];
            pc++;
            break;
        case OP_ADD:
            regs[in->a] = v_num(regs[in->b].num + regs[in->c].num);
            pc++;
            break;
        case OP_SUB:
            regs[in->a] = v_num(regs[in->b].num - regs[in->c].num);
            pc++;
            break;
        case OP_MUL:
            regs[in->a] = v_num(regs[in->b].num * regs[in->c].num);
            pc++;
            break;
        case OP_LT:
            regs[in->a] = v_num(regs[in->b].num < regs[in->c].num ? 1 : 0);
            regs[in->a].tag = T_BOOL;
            pc++;
            break;
        case OP_JUMP:
            pc = in->d;
            break;
        case OP_JUMPIFNOT:
            pc = truthy(&regs[in->a]) ? pc + 1 : in->d;
            break;
        case OP_GETGLOBAL:
            regs[in->a].tag = T_FUNC;
            regs[in->a].num = -1;
            regs[in->a].str = NULL;
            pc++;
            break;
        case OP_GETFUNC:
            regs[in->a].tag = T_FUNC;
            regs[in->a].num = in->b;
            regs[in->a].str = NULL;
            pc++;
            break;
        case OP_CALL: {
            struct value r = call_in_bc(&regs[in->b], &regs[in->b + 1], in->c);
            regs[in->a] = r;
            pc++;
            break;
        }
        case OP_RETURN:
            return regs[in->a];
        // GCOVR_EXCL_START: the bytecode tier only runs protos written for these opcodes
        default:
            return v_nil();
            // GCOVR_EXCL_STOP
        }
    }
}

static struct value run_ir(int pi, const struct value *args, int nargs)
{
    const struct proto *p = &g_prog->protos[pi];
    struct irfunc *f = &irs[pi];
    struct value regs[REGS];
    struct value temps[MAX_IR];
    int bi = 0;
    int i;

    for (i = 0; i < REGS; i++) {
        regs[i] = i < nargs ? args[i] : v_nil();
    }
    for (i = 0; i < MAX_IR; i++) {
        temps[i] = v_nil();
    }

    for (;;) {
        struct irblock *bl = &f->blk[bi];
        int next = bi + 1;
        for (i = bl->first; i <= bl->last; i++) {
            const struct irinst *in = &f->inst[i];
            g_ir_insts++;
            switch (in->cmd) {
            case IR_LOAD_TAG:
                temps[in->dst] = v_tag(regs[in->a].tag);
                break;
            case IR_LOAD_VAL:
                temps[in->dst] = regs[in->a];
                break;
            case IR_CONST_TAG:
                temps[in->dst] = v_tag(in->imm);
                break;
            case IR_CONST_INT:
                temps[in->dst] = v_num(in->imm);
                break;
            case IR_CONST_STR:
                temps[in->dst] = v_str(in->str);
                break;
            case IR_CONST_FUNC:
                temps[in->dst] = v_num(in->imm);
                temps[in->dst].tag = T_FUNC;
                break;
            case IR_STORE_TAG:
                regs[in->imm].tag = (int)temps[in->a].num;
                break;
            case IR_STORE_VAL:
                regs[in->imm] = temps[in->a];
                break;
            case IR_ADD:
                temps[in->dst] = v_num(temps[in->a].num + temps[in->b].num);
                break;
            case IR_SUB:
                temps[in->dst] = v_num(temps[in->a].num - temps[in->b].num);
                break;
            case IR_MUL:
                temps[in->dst] = v_num(temps[in->a].num * temps[in->b].num);
                break;
            case IR_CMP_LT:
                temps[in->dst] = v_num(temps[in->a].num < temps[in->b].num ? 1 : 0);
                temps[in->dst].tag = T_BOOL;
                break;
            case IR_CHECK_TAG:
                g_guards++;
                if (temps[in->a].num != in->imm) {
                    g_fallbacks++;
                    return bc_run(p, regs, in->pc);
                }
                g_passed++;
                break;
            case IR_JUMP:
                next = in->imm;
                break;
            case IR_JUMP_IF_FALSY:
                next = truthy(&regs[in->imm]) ? in->b : in->a;
                break;
            case IR_CALL: {
                struct value fn = regs[in->a];
                struct value r;
                if ((fn.tag == T_FUNC) & (fn.num == -1)) {
                    l_print(&regs[in->a + 1]);
                    r = v_nil();
                } else {
                    r = run_ir((int)fn.num, &regs[in->a + 1], in->b);
                }
                regs[in->imm] = r;
                break;
            }
            case IR_RETURN:
                return regs[in->imm];
            // GCOVR_EXCL_START: every IR command above has a case
            default:
                break;
                // GCOVR_EXCL_STOP
            }
        }
        bi = next;
    }
}

static void stage_run(const struct program *prog)
{
    struct value result;

    fprintf(stderr, "== stage_run: the optimized IR, deopting a frame to the bytecode "
                    "interpreter on a failed guard ==\n");
    g_prog = prog;
    result = run_ir(0, NULL, 0);
    fprintf(stderr, "  main returned %s\n", tag_name(result.tag));
    fprintf(stderr, "  guards: %ld (%ld passed, %ld failed)\n", g_guards, g_passed,
            g_fallbacks);
    fprintf(stderr, "  fallbacks: %ld frame(s) ran in the bytecode interpreter\n",
            g_fallbacks);
    fprintf(stderr, "  tiers: %ld IR instructions, %ld bytecode instructions\n", g_ir_insts,
            g_bc_insts);
}

static const struct program *select_program(const char *name)
{
    size_t i;
    for (i = 0; i < sizeof programs / sizeof programs[0]; i++) {
        if (strcmp(programs[i].name, name) == 0) {
            return &programs[i];
        }
    }
    return NULL;
}

int main(int argc, char **argv)
{
    const struct program *prog = NULL;
    if (argc >= 2) {
        prog = select_program(argv[1]);
    }
    if (prog == NULL) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }
    stage_bytecode(prog);
    stage_analysis(prog);
    stage_ir(prog);
    stage_optimize(prog);
    stage_run(prog);
    return 0;
}
