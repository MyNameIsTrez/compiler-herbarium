/*
 * pypy: a cut-down meta-tracing JIT, after PyPy's RPython JIT.
 *
 * PyPy does not trace the guest program. It traces the interpreter that runs the guest
 * program. The interpreter author marks a jit_merge_point at the top of the dispatch loop and
 * a can_enter_jit at the back edge, and classifies the interpreter's variables into greens
 * (part of the loop key) and reds (live values carried by the trace). When a guest loop is
 * hot, the tracer records one iteration of the interpreter's own dispatch. Because the
 * bytecode position is a green, the dispatch on it is constant-folded away and the guest loop
 * body comes out as straight-line operations on the red variables. Where the trace depends on
 * the type of a red value it records a guard. A guard that fails later is the start of a
 * bridge, and a red promoted with a value guard becomes a constant in the trace.
 *
 * This entry keeps that pipeline for one kind of trace: a loop over boxed guest values.
 *
 * Usage: ./a.out <example> [code.bin]
 *   stdout is the guest program's output, stderr is the form after each stage. No machine
 *   code is written: the trace is run by an interpreter of its own operations, so code.bin
 *   is accepted for the common command line and ignored.
 *
 * Stages, in the order they run:
 *   stage_interp    the guest bytecode, the interpreter's variables and their colours
 *   stage_trace     record one iteration at the merge point; show guards, promotion, bridges
 *   stage_optimize  rewrite, pure, intbounds, virtualize, each printed on its own
 *   stage_run       run the trace, take guard exits into bridges, print the guest output
 */
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define P(...) fprintf(stderr, __VA_ARGS__)

#define NREG 8
#define NTMP 2
#define NSLOT (NREG + NTMP)
#define MAX_CODE 40
#define MAX_PROTOS 2
#define MAX_OPS 128
#define HOTLOOP 2

// GCOVR_EXCL_START: this entry handles only what the committed examples reach, and stops on
// the rest instead of carrying code no example can run.
// GCOVR_EXCL_BR_START
static void require(int ok, const char *what)
{
    if (!ok) {
        fprintf(stderr, "unsupported: %s\n", what);
        exit(1);
    }
}
// GCOVR_EXCL_BR_STOP
// GCOVR_EXCL_STOP

/* ------------------------------------------------------------------------------------------
 * The guest: boxed values, a bytecode, and the register names its interpreter uses.
 * ---------------------------------------------------------------------------------------- */

enum { V_INT, V_FLOAT, V_STR, V_FUNC, V_NIL };

struct value {
    int tag;
    long long i;
    double f;
    const char *s;
};

enum gop {
    G_LOADI, G_LOADF, G_LOADK, G_MOVE, G_ADD, G_ADDK, G_SUB, G_SUBK, G_MUL, G_LT, G_LTK,
    G_JF, G_JMP, G_PRINT, G_CALL, G_PROMOTE, G_RET
};

static const char *const gop_name[] = {
    "LOADI", "LOADF", "LOADK", "MOVE", "ADD", "ADDK", "SUB", "SUBK", "MUL",
    "LT",    "LTK",   "JF",    "JMP",  "PRINT", "CALL", "PROMOTE", "RET",
};

struct insn {
    enum gop op;
    int a, b, c, d, imm; /* registers, a constant, or a jump target */
};

struct proto {
    const char *name;
    int n;
    struct insn code[MAX_CODE];
    double fconst[4];
    int nfconst;
    const char *kconst[2];
    int nkconst;
    const char *rname[NREG];
    int red[NREG]; /* the JitDriver's reds: live across the back edge, so carried by the trace */
    int header; /* the merge point, or -1 when the proto has no backward jump */
    int ncall;  /* the index of the proto a CALL reaches */
};

static struct proto protos[MAX_PROTOS];
static int nprotos;
static int quiet;

static struct proto *new_proto(const char *name)
{
    struct proto *p = &protos[nprotos];
    nprotos++;
    memset(p, 0, sizeof *p);
    p->name = name;
    p->header = -1;
    for (int r = 0; r < NREG; r++) {
        p->rname[r] = "?";
    }
    return p;
}

static void name_reg(struct proto *p, int r, const char *name)
{
    p->rname[r] = name;
}

static void mark_red(struct proto *p, int r)
{
    p->red[r] = 1;
}

static void add_insn(struct proto *p, enum gop op, int a, int b, int c, int imm)
{
    struct insn *in = &p->code[p->n];
    p->n++;
    in->op = op;
    in->a = a;
    in->b = b;
    in->c = c;
    in->d = 0;
    in->imm = imm;
}

static void add_call(struct proto *p, int dst, int a1, int a2, int a3, int target)
{
    add_insn(p, G_CALL, dst, a1, a2, target);
    p->code[p->n - 1].d = a3;
}

/* A backward jump makes its target the loop header, which is the merge point of the trace. */
static void set_header(struct proto *p, int target)
{
    p->header = target;
}

static struct value vint(long long i)
{
    struct value v;
    v.tag = V_INT;
    v.i = i;
    v.f = 0.0;
    v.s = NULL;
    return v;
}

static void guest_print(struct value v)
{
    char buf[64];
    if (quiet) {
        return;
    }
    if (v.tag == V_INT) {
        printf("%lld\n", v.i);
    } else if (v.tag == V_FLOAT) {
        snprintf(buf, sizeof buf, "%.14g", v.f);
        if (strpbrk(buf, ".eE") == NULL) {
            strcat(buf, ".0");
        }
        printf("%s\n", buf);
    } else {
        printf("%s\n", v.s);
    }
}

/* ------------------------------------------------------------------------------------------
 * The seven guest programs, as the bytecode an RPython interpreter would dispatch on.
 * ---------------------------------------------------------------------------------------- */

static void build_hello(void)
{
    struct proto *p = new_proto("main");
    p->nkconst = 1;
    p->kconst[0] = "Hello, world!";
    name_reg(p, 0, "msg");
    add_insn(p, G_LOADK, 0, 0, 0, 0);
    add_insn(p, G_PRINT, 0, 0, 0, 0);
    add_insn(p, G_RET, 0, 0, 0, 0);
}

static void build_arithmetic(void)
{
    struct proto *p = new_proto("main");
    name_reg(p, 0, "two");
    name_reg(p, 1, "three");
    name_reg(p, 2, "acc");
    name_reg(p, 3, "six");
    add_insn(p, G_LOADI, 0, 0, 0, 2);
    add_insn(p, G_LOADI, 1, 0, 0, 3);
    add_insn(p, G_ADD, 2, 0, 1, 0);
    add_insn(p, G_LOADI, 3, 0, 0, 4);
    add_insn(p, G_MUL, 2, 2, 3, 0);
    add_insn(p, G_LOADI, 3, 0, 0, 6);
    add_insn(p, G_SUB, 2, 2, 3, 0);
    add_insn(p, G_PRINT, 2, 0, 0, 0);
    add_insn(p, G_RET, 2, 0, 0, 0);
}

static void build_branch(void)
{
    struct proto *p = new_proto("main");
    name_reg(p, 0, "a");
    name_reg(p, 1, "b");
    name_reg(p, 2, "a_lt_b");
    add_insn(p, G_LOADI, 0, 0, 0, 3);
    add_insn(p, G_LOADI, 1, 0, 0, 5);
    add_insn(p, G_LT, 2, 0, 1, 0);
    add_insn(p, G_JF, 2, 0, 0, 6);
    add_insn(p, G_PRINT, 1, 0, 0, 0);
    add_insn(p, G_JMP, 0, 0, 0, 7);
    add_insn(p, G_PRINT, 0, 0, 0, 0);
    add_insn(p, G_RET, 0, 0, 0, 0);
}

static void build_loop(void)
{
    struct proto *p = new_proto("main");
    name_reg(p, 0, "sum");
    name_reg(p, 1, "i");
    name_reg(p, 2, "i_lt_11");
    add_insn(p, G_LOADI, 0, 0, 0, 0);
    add_insn(p, G_LOADI, 1, 0, 0, 1);
    add_insn(p, G_LTK, 2, 1, 0, 11);
    add_insn(p, G_JF, 2, 0, 0, 7);
    add_insn(p, G_ADD, 0, 0, 1, 0);
    add_insn(p, G_ADDK, 1, 1, 0, 1);
    add_insn(p, G_JMP, 0, 0, 0, 2);
    add_insn(p, G_PRINT, 0, 0, 0, 0);
    add_insn(p, G_RET, 0, 0, 0, 0);
    mark_red(p, 0); /* sum */
    mark_red(p, 1); /* i */
    set_header(p, 2);
}

static void build_call(void)
{
    struct proto *p = new_proto("main");
    name_reg(p, 0, "n");
    name_reg(p, 1, "result");
    add_insn(p, G_LOADI, 0, 0, 0, 5);
    add_call(p, 1, 0, 0, 0, 1);
    add_insn(p, G_PRINT, 1, 0, 0, 0);
    add_insn(p, G_RET, 1, 0, 0, 0);
    p->ncall = 1;

    struct proto *f = new_proto("fact");
    name_reg(f, 0, "n");
    name_reg(f, 1, "n_minus_1");
    name_reg(f, 2, "acc");
    name_reg(f, 3, "sub");
    add_insn(f, G_LOADI, 2, 0, 0, 2);
    add_insn(f, G_LT, 3, 0, 2, 0);
    add_insn(f, G_JF, 3, 0, 0, 5);
    add_insn(f, G_LOADI, 2, 0, 0, 1);
    add_insn(f, G_RET, 2, 0, 0, 0);
    add_insn(f, G_SUBK, 1, 0, 0, 1);
    add_call(f, 3, 1, 0, 0, 1);
    add_insn(f, G_MUL, 2, 0, 3, 0);
    add_insn(f, G_RET, 2, 0, 0, 0);
}

/* n and limit never change, so the PROMOTEs at the loop head turn them from reds that are
 * re-read every iteration into constants: guard_value n == 10 and guard_value limit == 100.
 * The body then has one provable guard, "t < limit" with t = i + 1 and i < n, which intbounds
 * removes, plus unprovable ones that exercise the other arms of that proof: a bound from an
 * unknown register, a bound that does not imply the test, and an addition of two registers. */
static void build_promote(void)
{
    struct proto *p = new_proto("main");
    name_reg(p, 0, "n");
    name_reg(p, 1, "limit");
    name_reg(p, 2, "stop");
    name_reg(p, 3, "i");
    name_reg(p, 4, "sum");
    name_reg(p, 5, "t");
    name_reg(p, 6, "cond");
    name_reg(p, 7, "tmp");
    add_insn(p, G_LOADI, 0, 0, 0, 10);
    add_insn(p, G_LOADI, 1, 0, 0, 100);
    add_insn(p, G_LOADI, 2, 0, 0, 1000);
    add_insn(p, G_LOADI, 3, 0, 0, 0);
    add_insn(p, G_LOADI, 4, 0, 0, 0);
    add_insn(p, G_JMP, 0, 0, 0, 6);
    add_insn(p, G_PROMOTE, 0, 0, 0, 0);
    add_insn(p, G_PROMOTE, 1, 0, 0, 0);
    add_insn(p, G_LT, 6, 3, 0, 0);
    add_insn(p, G_JF, 6, 0, 0, 31);
    add_insn(p, G_ADDK, 5, 3, 0, 1);
    add_insn(p, G_LT, 6, 5, 1, 0);
    add_insn(p, G_JF, 6, 0, 0, 14);
    add_insn(p, G_ADD, 4, 4, 5, 0);
    add_insn(p, G_ADDK, 7, 2, 0, 1);
    add_insn(p, G_LTK, 6, 7, 0, 1000);
    add_insn(p, G_JF, 6, 0, 0, 18);
    add_insn(p, G_ADDK, 4, 4, 0, 0);
    add_insn(p, G_ADDK, 7, 3, 0, 1000);
    add_insn(p, G_LTK, 6, 7, 0, 1005);
    add_insn(p, G_JF, 6, 0, 0, 22);
    add_insn(p, G_ADDK, 4, 4, 0, 0);
    add_insn(p, G_ADD, 7, 3, 5, 0);
    add_insn(p, G_LTK, 6, 7, 0, 1000);
    add_insn(p, G_JF, 6, 0, 0, 26);
    add_insn(p, G_ADDK, 4, 4, 0, 0);
    add_insn(p, G_LT, 6, 3, 2, 0);
    add_insn(p, G_JF, 6, 0, 0, 31);
    add_insn(p, G_ADDK, 4, 4, 0, 0);
    add_insn(p, G_ADDK, 3, 3, 0, 1);
    add_insn(p, G_JMP, 0, 0, 0, 6);
    add_insn(p, G_PRINT, 4, 0, 0, 0);
    add_insn(p, G_RET, 4, 0, 0, 0);
    mark_red(p, 0); /* n */
    mark_red(p, 1); /* limit */
    mark_red(p, 2); /* stop */
    mark_red(p, 3); /* i */
    mark_red(p, 4); /* sum */
    set_header(p, 6);
}

/* sum_to keeps its loop test in a register, so the merge point starts with a guard_true on a
 * red boolean, as a PyPy-style loop test does. The body adds step, then mixes the int
 * counter into the accumulator. The first call passes an int start and step, the second a
 * float start and step, so the trace's type guards fail at the second call and a bridge is
 * recorded from the failing guard. */
static void build_bridge(void)
{
    struct proto *p = new_proto("main");
    p->nfconst = 3;
    p->fconst[0] = 0.0;
    p->fconst[1] = 1.5;
    p->fconst[2] = 1.0;
    name_reg(p, 0, "n");
    name_reg(p, 1, "start");
    name_reg(p, 2, "step");
    name_reg(p, 3, "first");
    name_reg(p, 4, "second");
    name_reg(p, 5, "third");
    add_insn(p, G_LOADI, 0, 0, 0, 4);
    add_insn(p, G_LOADI, 1, 0, 0, 0);
    add_insn(p, G_LOADI, 2, 0, 0, 1);
    add_call(p, 3, 0, 1, 2, 1);
    add_insn(p, G_PRINT, 3, 0, 0, 0);
    add_insn(p, G_LOADI, 0, 0, 0, 3);
    add_insn(p, G_LOADF, 1, 0, 0, 0);
    add_insn(p, G_LOADF, 2, 0, 0, 1);
    add_call(p, 4, 0, 1, 2, 1);
    add_insn(p, G_PRINT, 4, 0, 0, 0);
    add_insn(p, G_LOADI, 0, 0, 0, 4);
    add_insn(p, G_LOADF, 1, 0, 0, 0);
    add_insn(p, G_LOADF, 2, 0, 0, 2);
    add_call(p, 5, 0, 1, 2, 1);
    add_insn(p, G_PRINT, 5, 0, 0, 0);
    add_insn(p, G_RET, 5, 0, 0, 0);
    p->ncall = 1;

    struct proto *s = new_proto("sum_to");
    name_reg(s, 0, "n");
    name_reg(s, 1, "start");
    name_reg(s, 2, "step");
    name_reg(s, 3, "sum");
    name_reg(s, 4, "i");
    name_reg(s, 5, "cond");
    name_reg(s, 6, "old");
    add_insn(s, G_MOVE, 3, 1, 0, 0);
    add_insn(s, G_LOADI, 4, 0, 0, 0);
    add_insn(s, G_LT, 5, 4, 0, 0);
    add_insn(s, G_JF, 5, 0, 0, 11);
    add_insn(s, G_MOVE, 6, 3, 0, 0);
    add_insn(s, G_ADD, 3, 6, 2, 0);
    add_insn(s, G_ADD, 3, 4, 3, 0);
    add_insn(s, G_ADD, 3, 3, 4, 0);
    add_insn(s, G_ADDK, 4, 4, 0, 1);
    add_insn(s, G_LT, 5, 4, 0, 0);
    add_insn(s, G_JMP, 0, 0, 0, 3);
    add_insn(s, G_RET, 3, 0, 0, 0);
    mark_red(s, 0); /* n */
    mark_red(s, 2); /* step */
    mark_red(s, 3); /* sum */
    mark_red(s, 4); /* i */
    mark_red(s, 5); /* cond, the loop test, carried across the back edge */
    set_header(s, 3);
}

static const struct {
    const char *name;
    void (*build)(void);
} examples[] = {
    { "hello", build_hello },
    { "arithmetic", build_arithmetic },
    { "branch", build_branch },
    { "loop", build_loop },
    { "call", build_call },
    { "promote", build_promote },
    { "bridge", build_bridge },
};

/* ------------------------------------------------------------------------------------------
 * stage_interp: the bytecode, and the interpreter's variables classified into greens and
 * reds. The merge point's key is the green (proto, pc). A register the loop reads before it
 * writes it is a red: its incoming value is part of the state the trace starts from.
 * ---------------------------------------------------------------------------------------- */

static const char *rn(const struct proto *p, int r)
{
    return p->rname[r];
}

static void dump_bytecode(const struct proto *p)
{
    P("proto %s: %d instructions", p->name, p->n);
    if (p->header < 0) {
        P(", no backward jump\n");
    } else {
        P(", merge point at pc %d\n", p->header);
    }
    for (int pc = 0; pc < p->n; pc++) {
        const struct insn *in = &p->code[pc];
        P("  %2d  %-7s", pc, gop_name[in->op]);
        switch (in->op) { // GCOVR_EXCL_BR_LINE: every opcode has a case
        case G_JMP:
        case G_JF:
            P(" pc %d", in->imm);
            break;
        case G_RET:
        case G_PRINT:
            P(" %s", rn(p, in->a));
            break;
        case G_CALL:
            P(" %s, %s, %s, %s -> %s", rn(p, in->a), rn(p, in->b), rn(p, in->c),
              rn(p, in->d), protos[in->imm].name);
            break;
        case G_LOADK:
            P(" %s, %s", rn(p, in->a), p->kconst[in->imm]);
            break;
        case G_LOADI:
            P(" %s, %d", rn(p, in->a), in->imm);
            break;
        case G_LOADF:
            P(" %s, %.14g", rn(p, in->a), p->fconst[in->imm]);
            break;
        case G_ADDK:
        case G_SUBK:
        case G_LTK:
            P(" %s, %s, %d", rn(p, in->a), rn(p, in->b), in->imm);
            break;
        case G_MOVE:
            P(" %s, %s", rn(p, in->a), rn(p, in->b));
            break;
        case G_PROMOTE:
            P(" %s", rn(p, in->a));
            break;
        case G_ADD:
        case G_SUB:
        case G_MUL:
        case G_LT:
            P(" %s, %s, %s", rn(p, in->a), rn(p, in->b), rn(p, in->c));
            break;
        }
        P("\n");
    }
}

static void stage_interp(void)
{
    P("== stage_interp ==\n");
    for (int i = 0; i < nprotos; i++) {
        const struct proto *p = &protos[i];
        dump_bytecode(p);
        if (p->header < 0) {
            P("  no backward jump: jit_merge_point is never reached in %s\n", p->name);
            continue;
        }
        int jump = p->header;
        for (int pc = p->header; pc < p->n; pc++) {
            if (p->code[pc].op == G_JMP) {
                jump = pc; /* the builders put the only backward jump last in the body */
            }
        }
        P("  jit_merge_point: green (proto %s, pc %d)\n", p->name, p->header);
        P("  reds, carried by the trace and the job of the loop key");
        for (int r = 0; r < NREG; r++) {
            if (p->red[r]) {
                P(" r%d=%s", r, p->rname[r]);
            }
        }
        P("\n  others, computed inside one iteration so never carried");
        for (int r = 0; r < NREG; r++) {
            if (!p->red[r] && strcmp(p->rname[r], "?") != 0) {
                P(" r%d=%s", r, p->rname[r]);
            }
        }
        P("\n  can_enter_jit at pc %d, back to the merge point: the pc is a green, so the\n",
          jump);
        P("  dispatch on it is constant in the trace and only the reds stay live\n");
    }
}

/* ------------------------------------------------------------------------------------------
 * The trace IR. A guard carries the guest pc it belongs to, so a failed guard can resume the
 * interpreter there, and the trace's last op is the jump back to the merge point.
 * ---------------------------------------------------------------------------------------- */

enum irop {
    I_GUARD_TYPE, I_GUARD_VALUE, I_INT_ADD, I_INT_ADD_K, I_INT_LT, I_INT_LT_K, I_TO_FLOAT,
    I_FLOAT_ADD, I_MOVE, I_NEW, I_GUARD_TRUE, I_JUMP
};

static const char *const irop_name[] = {
    "guard_type", "guard_value", "int_add", "int_add_k", "int_lt", "int_lt_k",
    "to_float",   "float_add",   "move",    "new",     "guard_true", "jump",
};

struct op {
    enum irop op;
    int dst, a, b;
    long long imm;
    int pc;
};

struct trace {
    const struct proto *proto;
    int entry_pc;
    int valid;
    int n;
    int hot; /* a trace is entered at one merge point, and this is the one */
    struct op ops[MAX_OPS];
};

struct jit {
    struct trace main;
    struct trace bridge;
    int rec;       /* 0, 1 while recording the main trace, 2 while recording a bridge */
    int armed;
    int hot;
    int main_entries;
    int bridge_entries;
    int guard_exits;
    int bridges;
};

static struct jit jstate;

static struct op *trace_emit(struct trace *t, enum irop op, int dst, int a, int b, int pc)
{
    require(t->n < MAX_OPS, "trace too long");
    struct op *o = &t->ops[t->n];
    t->n++;
    o->op = op;
    o->dst = dst;
    o->a = a;
    o->b = b;
    o->imm = 0;
    o->pc = pc;
    return o;
}

static void emit_imm(struct trace *t, enum irop op, int dst, int a, long long imm, int pc)
{
    struct op *o = trace_emit(t, op, dst, a, 0, pc);
    o->imm = imm;
}

static struct trace *current_trace(struct jit *j)
{
    if (j->rec == 1) {
        return &j->main;
    }
    return &j->bridge;
}

static const char *regname(const struct trace *t, int r)
{
    static const char *const tmpname[NTMP] = { "f0", "f1" };
    if (r >= NREG) {
        return tmpname[r - NREG];
    }
    return t->proto->rname[r];
}

static const char *tag_name(int tag)
{
    if (tag == V_INT) {
        return "int";
    }
    return "float";
}

static void dump_trace(const char *title, const struct trace *t)
{
    P("%s: %d ops, entry (proto %s, pc %d)\n", title, t->n, t->proto->name, t->entry_pc);
    for (int i = 0; i < t->n; i++) {
        const struct op *o = &t->ops[i];
        P("  %2d  ", i);
        switch (o->op) { // GCOVR_EXCL_BR_LINE: every trace op has a case
        case I_GUARD_TYPE:
            P("guard_type %s == %s", regname(t, o->a), tag_name((int)o->imm));
            break;
        case I_GUARD_VALUE:
            P("guard_value %s == %lld", regname(t, o->a), o->imm);
            break;
        case I_INT_ADD:
            P("int_add %s, %s, %s", regname(t, o->dst), regname(t, o->a), regname(t, o->b));
            break;
        case I_INT_ADD_K:
            P("int_add_k %s, %s, %lld", regname(t, o->dst), regname(t, o->a), o->imm);
            break;
        case I_INT_LT:
            P("int_lt %s, %s, %s", regname(t, o->dst), regname(t, o->a), regname(t, o->b));
            break;
        case I_INT_LT_K:
            P("int_lt_k %s, %s, %lld", regname(t, o->dst), regname(t, o->a), o->imm);
            break;
        case I_TO_FLOAT:
            P("to_float %s, %s", regname(t, o->dst), regname(t, o->a));
            break;
        case I_FLOAT_ADD:
            P("float_add %s, %s, %s", regname(t, o->dst), regname(t, o->a), regname(t, o->b));
            break;
        case I_MOVE:
            P("move %s, %s", regname(t, o->dst), regname(t, o->a));
            break;
        case I_NEW:
            P("new %s, %s", regname(t, o->dst), tag_name((int)o->imm));
            break;
        case I_GUARD_TRUE:
            P("guard_true %s", regname(t, o->a));
            break;
        case I_JUMP:
            P("jump pc %lld", o->imm);
            break;
        }
        P("   ; pc %d\n", o->pc);
    }
}

/* Run one iteration of a trace. Returns -1 after its closing jump, else the index of the
 * failed guard, with *pcp set to the guest instruction to resume at. */
static int run_trace(struct value *r, struct trace *t, int *pcp)
{
    for (int i = 0; i < t->n; i++) { // GCOVR_EXCL_BR_LINE: the closing jump always returns
        const struct op *o = &t->ops[i];
        switch (o->op) { // GCOVR_EXCL_BR_LINE: every trace op has a case
        case I_GUARD_TYPE:
            if (r[o->a].tag != (int)o->imm) {
                *pcp = o->pc;
                return i;
            }
            break;
        case I_GUARD_VALUE:
            // A promoted value is loop-invariant, so this entry never sees its value guard
            // fail; a real PyPy would invalidate the loop, which this entry leaves out (see
            // FIDELITY.md).
            if (r[o->a].i != o->imm) { // GCOVR_EXCL_BR_LINE: see above
                *pcp = o->pc; // GCOVR_EXCL_LINE
                return i;     // GCOVR_EXCL_LINE
            }
            break;
        case I_INT_ADD:
            r[o->dst].tag = V_INT;
            r[o->dst].i = r[o->a].i + r[o->b].i;
            break;
        case I_INT_ADD_K:
            r[o->dst].tag = V_INT;
            r[o->dst].i = r[o->a].i + o->imm;
            break;
        case I_INT_LT:
            r[o->dst].tag = V_INT;
            r[o->dst].i = r[o->a].i < r[o->b].i;
            break;
        case I_INT_LT_K:
            r[o->dst].tag = V_INT;
            r[o->dst].i = r[o->a].i < o->imm;
            break;
        case I_TO_FLOAT:
            r[o->dst].tag = V_FLOAT;
            r[o->dst].f = (double)r[o->a].i;
            break;
        case I_FLOAT_ADD:
            r[o->dst].tag = V_FLOAT;
            r[o->dst].f = r[o->a].f + r[o->b].f;
            break;
        case I_MOVE:
            r[o->dst] = r[o->a];
            break;
        case I_NEW:
            break; /* the box is virtual until something virtualize cannot see needs it */
        case I_GUARD_TRUE:
            if (r[o->a].i == 0) {
                *pcp = o->pc;
                return i;
            }
            break;
        case I_JUMP:
            *pcp = (int)o->imm;
            return -1;
        }
    }
    return -1; // GCOVR_EXCL_LINE: every trace ends with the jump emitted at its merge point
}

static double as_float(struct value v)
{
    if (v.tag == V_FLOAT) {
        return v.f;
    }
    return (double)v.i;
}

/* ------------------------------------------------------------------------------------------
 * Recording hooks, called by the interpreter just before it does each instruction. A guard on
 * the type or value of a red is what lets the trace assume it in later iterations.
 * ---------------------------------------------------------------------------------------- */

static void rec_add(struct jit *j, struct value *r, const struct insn *in, int pc)
{
    if (j->rec == 0) {
        return;
    }
    struct trace *t = current_trace(j);
    int ta = r[in->b].tag;
    int tb = r[in->c].tag;
    if (ta == V_INT && tb == V_INT) {
        emit_imm(t, I_GUARD_TYPE, -1, in->b, V_INT, pc);
        emit_imm(t, I_GUARD_TYPE, -1, in->c, V_INT, pc);
        emit_imm(t, I_NEW, in->a, 0, V_INT, pc);
        trace_emit(t, I_INT_ADD, in->a, in->b, in->c, pc);
        return;
    }
    emit_imm(t, I_GUARD_TYPE, -1, in->b, ta, pc);
    emit_imm(t, I_GUARD_TYPE, -1, in->c, tb, pc);
    int sa = in->b;
    int sb = in->c;
    if (ta == V_INT) {
        trace_emit(t, I_TO_FLOAT, NREG, in->b, 0, pc);
        sa = NREG;
    }
    if (tb == V_INT) {
        trace_emit(t, I_TO_FLOAT, NREG + 1, in->c, 0, pc);
        sb = NREG + 1;
    }
    emit_imm(t, I_NEW, in->a, 0, V_FLOAT, pc);
    trace_emit(t, I_FLOAT_ADD, in->a, sa, sb, pc);
}

static void rec_addk(struct jit *j, struct value *r, const struct insn *in, int pc)
{
    if (j->rec == 0) {
        return;
    }
    require(r[in->b].tag == V_INT, "a float immediate add in a recorded loop");
    struct trace *t = current_trace(j);
    emit_imm(t, I_GUARD_TYPE, -1, in->b, V_INT, pc);
    emit_imm(t, I_NEW, in->a, 0, V_INT, pc);
    emit_imm(t, I_INT_ADD_K, in->a, in->b, in->imm, pc);
}

static void rec_lt(struct jit *j, struct value *r, const struct insn *in, int pc)
{
    if (j->rec == 0) {
        return;
    }
    require(r[in->b].tag == V_INT, "a float comparison in a recorded loop");
    require(r[in->c].tag == V_INT, "a float comparison in a recorded loop");
    struct trace *t = current_trace(j);
    emit_imm(t, I_GUARD_TYPE, -1, in->b, V_INT, pc);
    emit_imm(t, I_GUARD_TYPE, -1, in->c, V_INT, pc);
    emit_imm(t, I_NEW, in->a, 0, V_INT, pc);
    trace_emit(t, I_INT_LT, in->a, in->b, in->c, pc);
}

static void rec_ltk(struct jit *j, struct value *r, const struct insn *in, int pc)
{
    if (j->rec == 0) {
        return;
    }
    require(r[in->b].tag == V_INT, "a float comparison in a recorded loop");
    struct trace *t = current_trace(j);
    emit_imm(t, I_GUARD_TYPE, -1, in->b, V_INT, pc);
    emit_imm(t, I_NEW, in->a, 0, V_INT, pc);
    emit_imm(t, I_INT_LT_K, in->a, in->b, in->imm, pc);
}

static void rec_jf(struct jit *j, const struct insn *in, int pc)
{
    if (j->rec == 0) {
        return;
    }
    struct trace *t = current_trace(j);
    trace_emit(t, I_GUARD_TRUE, -1, in->a, 0, pc);
}

static void rec_promote(struct jit *j, struct value *r, const struct insn *in, int pc)
{
    if (j->rec == 0) {
        return;
    }
    struct trace *t = current_trace(j);
    emit_imm(t, I_GUARD_VALUE, -1, in->a, r[in->a].i, pc);
}

static void rec_move(struct jit *j, const struct insn *in, int pc)
{
    if (j->rec == 0) {
        return;
    }
    struct trace *t = current_trace(j);
    trace_emit(t, I_MOVE, in->a, in->b, 0, pc);
}

/* ------------------------------------------------------------------------------------------
 * The interpreter. Each dispatch step asks the merge point first; the pc is the green key.
 * ---------------------------------------------------------------------------------------- */

static struct value interpret(const struct proto *p, struct value *r, int pc, struct jit *j);
static void record_bridge(struct jit *j, const struct proto *p, struct value *r, int fail_pc);

static int merge_point(struct jit *j, const struct proto *p, struct value *r, int *pcp)
{
    int pc = *pcp;
    if (j->rec != 0) {
        struct trace *t = current_trace(j);
        /* A call is refused while recording, so every merge point seen here is in t->proto. */
        if (pc != t->entry_pc) {
            return 0;
        }
        emit_imm(t, I_JUMP, -1, 0, pc, pc);
        t->valid = 1;
        int bridge = j->rec == 2;
        j->rec = 0;
        if (bridge) {
            j->bridges++;
            return 2; /* the bridge recording is complete: unwind this dispatch */
        }
        return 0; /* the main trace is complete: finish this iteration interpreted */
    }
    if (j->armed) {
        j->armed = 0; /* the jump that armed us landed here, so this is the merge point */
        j->rec = 1;
        j->main.proto = p;
        j->main.entry_pc = pc;
        j->main.n = 0;
        P("recording: (proto %s, pc %d), one interpreter iteration\n", p->name, pc);
        P("  the green pc is now a constant, so the recorded ops are the loop body only\n");
        return 0;
    }
    if (!j->main.valid || p != j->main.proto || pc != j->main.entry_pc) {
        return 0;
    }
    j->main_entries++;
    int i = run_trace(r, &j->main, pcp);
    if (i < 0) {
        return 1;
    }
    j->guard_exits++;
    const struct op *o = &j->main.ops[i];
    if (o->op == I_GUARD_TRUE) {
        /* The loop test is false. *pcp already points at the branch that ran it, so interpret
         * that instruction normally and let it take the exit edge. */
        return 0;
    }
    if (j->bridge.valid) {
        j->bridge_entries++;
        int b = run_trace(r, &j->bridge, pcp);
        require(b < 0, "a guard failure in a bridge");
        return 1;
    }
    record_bridge(j, p, r, o->pc);
    return 1;
}

static void record_bridge(struct jit *j, const struct proto *p, struct value *r, int fail_pc)
{
    P("guard failed at pc %d: a red has a new type, so a bridge is recorded\n", fail_pc);
    struct trace *b = &j->bridge;
    memset(b, 0, sizeof *b);
    b->proto = p;
    b->entry_pc = j->main.entry_pc;
    j->rec = 2;
    interpret(p, r, fail_pc, j);
    j->rec = 0;
    require(j->bridge.valid, "a bridge recording that never reached the merge point");
    P("the bridge runs from the failing guard to the merge point; it is entered at that "
      "guard from now on\n");
}

static void can_enter_jit(struct jit *j, const struct proto *p, int to)
{
    if (j->main.valid || j->rec != 0) {
        return;
    }
    j->hot--;
    if (j->hot > 0) {
        return;
    }
    j->armed = 1;
    P("hot: (proto %s, pc %d) after %d back edge(s), arming the merge point\n", p->name, to,
      HOTLOOP);
}

static struct value interpret(const struct proto *p, struct value *r, int pc, struct jit *j)
{
    for (;;) {
        int mp = merge_point(j, p, r, &pc);
        if (mp == 2) {
            return r[0];
        }
        if (mp == 1) {
            continue;
        }
        const struct insn *in = &p->code[pc];
        switch (in->op) { // GCOVR_EXCL_BR_LINE: every opcode has a case
        case G_LOADI:
            require(j->rec == 0, "a load in a recorded loop");
            r[in->a] = vint(in->imm);
            pc++;
            break;
        case G_LOADF:
            require(j->rec == 0, "a load in a recorded loop");
            r[in->a].tag = V_FLOAT;
            r[in->a].f = p->fconst[in->imm];
            pc++;
            break;
        case G_LOADK:
            require(j->rec == 0, "a load in a recorded loop");
            r[in->a].tag = V_STR;
            r[in->a].s = p->kconst[in->imm];
            pc++;
            break;
        case G_MOVE:
            rec_move(j, in, pc);
            r[in->a] = r[in->b];
            pc++;
            break;
        case G_ADD: {
            rec_add(j, r, in, pc);
            if (r[in->b].tag == V_INT && r[in->c].tag == V_INT) {
                r[in->a] = vint(r[in->b].i + r[in->c].i);
            } else {
                double x = as_float(r[in->b]);
                double y = as_float(r[in->c]);
                r[in->a].tag = V_FLOAT;
                r[in->a].f = x + y;
            }
            pc++;
            break;
        }
        case G_ADDK:
            rec_addk(j, r, in, pc);
            r[in->a] = vint(r[in->b].i + in->imm);
            pc++;
            break;
        case G_SUB:
            require(j->rec == 0, "a subtract in a recorded loop");
            require(r[in->b].tag == V_INT, "a float subtract");
            require(r[in->c].tag == V_INT, "a float subtract");
            r[in->a] = vint(r[in->b].i - r[in->c].i);
            pc++;
            break;
        case G_SUBK:
            require(j->rec == 0, "a subtract in a recorded loop");
            require(r[in->b].tag == V_INT, "a float subtract");
            r[in->a] = vint(r[in->b].i - in->imm);
            pc++;
            break;
        case G_MUL:
            require(j->rec == 0, "a multiply in a recorded loop");
            require(r[in->b].tag == V_INT, "a float multiply");
            require(r[in->c].tag == V_INT, "a float multiply");
            r[in->a] = vint(r[in->b].i * r[in->c].i);
            pc++;
            break;
        case G_LT:
            rec_lt(j, r, in, pc);
            r[in->a] = vint(r[in->b].i < r[in->c].i);
            pc++;
            break;
        case G_LTK:
            rec_ltk(j, r, in, pc);
            r[in->a] = vint(r[in->b].i < in->imm);
            pc++;
            break;
        case G_JF:
            rec_jf(j, in, pc);
            if (r[in->a].i == 0) {
                pc = in->imm;
            } else {
                pc++;
            }
            break;
        case G_JMP:
            if (in->imm <= pc) {
                can_enter_jit(j, p, in->imm);
            }
            pc = in->imm;
            break;
        case G_PRINT:
            require(j->rec == 0, "a print in a recorded loop");
            guest_print(r[in->a]);
            pc++;
            break;
        case G_CALL: {
            require(j->rec == 0, "a call in a recorded loop");
            struct value frame[NSLOT];
            for (int k = 0; k < NSLOT; k++) {
                frame[k] = vint(0);
            }
            frame[0] = r[in->b];
            frame[1] = r[in->c];
            frame[2] = r[in->d];
            struct value res = interpret(&protos[in->imm], frame, 0, j);
            r[in->a] = res;
            pc++;
            break;
        }
        case G_PROMOTE:
            rec_promote(j, r, in, pc);
            pc++;
            break;
        case G_RET:
            return r[in->a];
        }
    }
}

static void run_program(struct jit *j)
{
    struct value r[NSLOT];
    for (int i = 0; i < NSLOT; i++) {
        r[i] = vint(0);
    }
    interpret(&protos[0], r, 0, j);
}

/* ------------------------------------------------------------------------------------------
 * stage_optimize: the four passes, in the order the real optimizer runs them. Each rule says
 * what it matched, and the whole trace is printed after each pass.
 * ---------------------------------------------------------------------------------------- */

static void trace_drop(struct trace *t, int i)
{
    for (int k = i; k + 1 < t->n; k++) {
        t->ops[k] = t->ops[k + 1];
    }
    t->n--;
}

/* The op that last wrote r before op i. Guards write nothing, so their dst is -1. */
static int find_def(const struct trace *t, int before, int r)
{
    for (int k = before - 1; k >= 0; k--) {
        if (t->ops[k].dst == r) {
            return k;
        }
    }
    return -1;
}

static int find_guard_value(const struct trace *t, int before, int r, long long *value)
{
    for (int k = before - 1; k >= 0; k--) {
        const struct op *o = &t->ops[k];
        if (o->op != I_GUARD_VALUE) {
            continue;
        }
        if (o->a != r) {
            continue;
        }
        *value = o->imm;
        return 1;
    }
    return 0;
}

static int pass_rewrite(struct trace *t)
{
    int fired = 0;
    for (int i = 0; i < t->n; i++) {
        struct op *o = &t->ops[i];
        if (o->op != I_INT_LT) {
            continue;
        }
        long long k;
        if (!find_guard_value(t, i, o->b, &k)) {
            continue;
        }
        P("  rewrite: %s is guarded to %lld, so int_lt %s, %s becomes int_lt_k %s, %lld\n",
          regname(t, o->b), k, regname(t, o->a), regname(t, o->b), regname(t, o->a), k);
        o->op = I_INT_LT_K;
        o->imm = k;
        o->b = 0;
        fired = 1;
    }
    return fired;
}

static int guard_seen(const struct trace *t, int before, const struct op *o)
{
    for (int k = 0; k < before; k++) {
        const struct op *q = &t->ops[k];
        int same = 1;
        if (q->op != o->op) {
            same = 0;
        }
        if (q->a != o->a) {
            same = 0;
        }
        if (q->imm != o->imm) {
            same = 0;
        }
        if (same) {
            return 1;
        }
    }
    return 0;
}

static int pass_pure(struct trace *t)
{
    int fired = 0;
    int i = 0;
    while (i < t->n) {
        struct op *o = &t->ops[i];
        if (o->op != I_GUARD_TYPE && o->op != I_GUARD_VALUE) {
            i++;
            continue;
        }
        if (!guard_seen(t, i, o)) {
            i++;
            continue;
        }
        P("  pure: %s on %s is already guarded, removed\n", irop_name[o->op], regname(t, o->a));
        trace_drop(t, i);
        fired = 1;
    }
    return fired;
}

/* intbounds: a guard_true on "x < k" gives x <= k-1 for the rest of the trace. If a later
 * guard_true tests t < k2 and t = x + d, then k + d <= k2 makes it always true, so the
 * comparison and its guard are both removed. This is a one-line stand-in for the bounds
 * arithmetic the real pass runs on every int operation. */
static int pass_intbounds(struct trace *t)
{
    int fired = 0;
    long long bound[NREG];
    int known[NREG];
    for (int r = 0; r < NREG; r++) {
        known[r] = 0;
    }
    for (int i = 0; i < t->n; i++) {
        struct op *o = &t->ops[i];
        if (o->op != I_GUARD_TRUE) {
            continue;
        }
        int d = find_def(t, i, o->a);
        if (d < 0) {
            continue;
        }
        struct op *cmp = &t->ops[d];
        if (cmp->op != I_INT_LT_K) {
            continue;
        }
        int a = cmp->a;
        int add = find_def(t, d, a);
        int proved = 0;
        if (add >= 0) {
            if (t->ops[add].op == I_INT_ADD_K) {
                if (known[t->ops[add].a]) {
                    if (bound[t->ops[add].a] + t->ops[add].imm <= cmp->imm) {
                        proved = 1;
                        P("  intbounds: %s < %lld follows from %s < %lld and %s = %s + %lld, "
                          "removed the redundant guard\n", regname(t, a), cmp->imm,
                          regname(t, t->ops[add].a), bound[t->ops[add].a], regname(t, a),
                          regname(t, t->ops[add].a), t->ops[add].imm);
                    }
                }
            }
        }
        if (proved) {
            trace_drop(t, i);
            trace_drop(t, d);
            i = d - 1;
            fired = 1;
            continue;
        }
        bound[a] = cmp->imm;
        known[a] = 1;
    }
    return fired;
}

static int pass_virtualize(struct trace *t)
{
    int fired = 0;
    int i = 0;
    while (i < t->n) {
        struct op *o = &t->ops[i];
        if (o->op != I_NEW) {
            i++;
            continue;
        }
        P("  virtualize: new %s, %s is virtual, so no box is allocated and the op is removed\n",
          regname(t, o->dst), tag_name((int)o->imm));
        trace_drop(t, i);
        fired = 1;
    }
    return fired;
}

static void optimize_trace(struct trace *t, const char *label)
{
    int fired;
    P("-- %s: rewrite --\n", label);
    fired = pass_rewrite(t);
    P("  %d rule(s) fired\n", fired);
    dump_trace(label, t);
    P("-- %s: pure --\n", label);
    fired = pass_pure(t);
    P("  %d rule(s) fired\n", fired);
    dump_trace(label, t);
    P("-- %s: intbounds --\n", label);
    fired = pass_intbounds(t);
    P("  %d rule(s) fired\n", fired);
    dump_trace(label, t);
    P("-- %s: virtualize --\n", label);
    fired = pass_virtualize(t);
    P("  %d rule(s) fired\n", fired);
    dump_trace(label, t);
}

static void stage_optimize(void)
{
    P("== stage_optimize ==\n");
    if (!jstate.main.valid) {
        P("no trace to optimize\n");
        return;
    }
    optimize_trace(&jstate.main, "main trace");
    if (jstate.bridge.valid) {
        optimize_trace(&jstate.bridge, "bridge");
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_run: the same program again, this time entering the optimized traces and taking the
 * bridge when a guard fails.
 * ---------------------------------------------------------------------------------------- */

static void stage_run(void)
{
    P("== stage_run ==\n");
    jstate.main_entries = 0;
    jstate.bridge_entries = 0;
    jstate.guard_exits = 0;
    jstate.rec = 0;
    jstate.armed = 0;
    run_program(&jstate);
    P("trace entries: %d, bridge entries: %d, guard exits: %d, bridges: %d\n",
      jstate.main_entries, jstate.bridge_entries, jstate.guard_exits, jstate.bridges);
}

/* ------------------------------------------------------------------------------------------
 * stage_trace: run with the recorder on, let the hot loop record one iteration, then let a
 * failing type guard record a bridge.
 * ---------------------------------------------------------------------------------------- */

static void stage_trace(struct jit *j)
{
    P("== stage_trace ==\n");
    quiet = 1;
    run_program(j);
    quiet = 0;
    if (j->main.valid) {
        dump_trace("main trace", &j->main);
    } else {
        P("no trace: no loop became hot\n");
    }
    if (j->bridge.valid) {
        dump_trace("bridge", &j->bridge);
    } else {
        P("no bridge: no guard failed\n");
    }
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <example>\n", argv[0]);
        return 2;
    }
    int found = -1;
    for (int i = 0; i < (int)(sizeof examples / sizeof examples[0]); i++) {
        if (strcmp(argv[1], examples[i].name) == 0) {
            found = i;
        }
    }
    if (found < 0) {
        fprintf(stderr, "unknown example: %s\n", argv[1]);
        return 2;
    }
    examples[found].build();
    stage_interp();
    memset(&jstate, 0, sizeof jstate);
    jstate.hot = HOTLOOP;
    stage_trace(&jstate);
    stage_optimize();
    stage_run();
    return 0;
}
