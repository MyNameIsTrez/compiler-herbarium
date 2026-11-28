/*
 * winch: a cut-down version of Winch, the baseline JIT of Wasmtime.
 *
 * Winch compiles WebAssembly to machine code in a single forward pass. It builds no IR and runs
 * no separate register allocation pass: while it walks the Wasm operators it keeps an abstract
 * stack (the "shadow stack") whose entries say where each value is (a constant, a local, a
 * register or a stack slot), and it emits machine code for each operator as it sees it. A
 * register request that cannot be satisfied spills the live values to memory; a constant operand
 * becomes an immediate instead of a register. The only target abstraction is a macro assembler.
 *
 * This entry starts from a small Wasm-like stack function, written down by hand instead of
 * parsed. It validates the function with an abstract stack of value types, then makes the single
 * pass that emits a machine-independent instruction list, then interprets that list.
 *
 * Usage: ./a.out <example> [code.bin]
 *   Prints the program's output on stdout and the dump after each stage on stderr. The optional
 *   path is accepted for the repository contract and ignored: this entry writes no machine code.
 *
 * Stages:
 *   stage_wasm     build the function and validate it with a stack of value types
 *   stage_compile  the single pass: shadow stack, folding, spills and register choice
 *   stage_emit     print the instruction list the macro assembler received in that pass
 *   stage_run      interpret the list and print the output plus the counters
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define P(...) fprintf(stderr, __VA_ARGS__)

/* ------------------------------------------------------------------------------------------
 * The input: something close to a Wasm function.
 * ---------------------------------------------------------------------------------------- */

enum ty { TY_I32, TY_I64, TY_F32 };

enum op {
    /* constants: the three value types of the typed stack */
    OP_I32_CONST, OP_I64_CONST, OP_F32_CONST,
    OP_LOCAL_GET, OP_LOCAL_SET,
    /* arithmetic and comparison, named as in Wasm */
    OP_I32_ADD, OP_I32_SUB, OP_I32_MUL,
    OP_I32_EQ, OP_I32_LT, OP_I32_EQZ,
    OP_F32_EQ, OP_F32_LT,
    /* structured control */
    OP_BLOCK, OP_LOOP, OP_IF, OP_ELSE, OP_END, OP_BR, OP_BR_IF,
    /* calls and the rest */
    OP_CALL, OP_RETURN, OP_DROP, OP_PRINT, OP_PRINT_STR
};

struct insn {
    enum op op;
    long long imm;      /* constant bits, local index, label depth or function index */
};

struct local {
    const char *name;
    enum ty ty;
    bool param;
};

struct func {
    const char *name;
    const struct local *locals;
    int nlocals;
    enum ty result;     /* TY_I32 when the function returns a value */
    bool has_result;
    const struct insn *code;
    int ncode;
};

struct example {
    const char *name;
    const char *strings[4];
    const struct func *funcs;
    int nfuncs;
};

/* ------------------------------------------------------------------------------------------
 * Helpers shared by the stages.
 * ---------------------------------------------------------------------------------------- */

static const char *ty_name(enum ty t)
{
    static const char *const names[] = {"i32", "i64", "f32"};
    return names[t];
}

static const char *op_name(enum op op)
{
    static const char *const names[] = {
        "i32.const", "i64.const", "f32.const",
        "local.get", "local.set",
        "i32.add", "i32.sub", "i32.mul",
        "i32.eq", "i32.lt_s", "i32.eqz",
        "f32.eq", "f32.lt",
        "block", "loop", "if", "else", "end", "br", "br_if",
        "call", "return", "drop", "print", "print_str",
    };
    return names[op];
}

/* ------------------------------------------------------------------------------------------
 * The examples, as Wasm-like functions. The five conventional programs are the Lua files in
 * examples/, translated by hand; the last two exercise folding and spilling.
 * ---------------------------------------------------------------------------------------- */

#define I32(v) {OP_I32_CONST, (v)}
#define GET(i) {OP_LOCAL_GET, (i)}
#define SET(i) {OP_LOCAL_SET, (i)}

/* print("Hello, world!") */
static const struct insn hello_code[] = {
    {OP_PRINT_STR, 0},
};

/* print((2 + 3) * 4 - 6) */
static const struct insn arithmetic_code[] = {
    I32(2), I32(3), {OP_I32_ADD, 0}, I32(4), {OP_I32_MUL, 0},
    I32(6), {OP_I32_SUB, 0}, {OP_PRINT, 0},
};

/* local a = 3; local b = 5; if a < b then print(b) else print(a) end */
static const struct local branch_locals[] = {
    {"a", TY_I32, false},
    {"b", TY_I32, false},
};
static const struct insn branch_code[] = {
    I32(3), SET(0),
    I32(5), SET(1),
    GET(0), GET(1), {OP_I32_LT, 0},
    {OP_IF, 0},
    GET(1), {OP_PRINT, 0},
    {OP_ELSE, 0},
    GET(0), {OP_PRINT, 0},
    {OP_END, 0},
};

/* local sum = 0; local i = 1; while i < 11 do sum = sum + i; i = i + 1 end; print(sum) */
static const struct local loop_locals[] = {
    {"sum", TY_I32, false},
    {"i", TY_I32, false},
};
static const struct insn loop_code[] = {
    I32(0), SET(0),
    I32(1), SET(1),
    {OP_BLOCK, 0},
    {OP_LOOP, 0},
    GET(1), I32(11), {OP_I32_LT, 0},
    {OP_I32_EQZ, 0},
    {OP_BR_IF, 1},
    GET(0), GET(1), {OP_I32_ADD, 0}, SET(0),
    GET(1), I32(1), {OP_I32_ADD, 0}, SET(1),
    {OP_BR, 0},
    {OP_END, 0},
    {OP_END, 0},
    GET(0), {OP_PRINT, 0},
};

/* local function fact(n) if n < 2 then return 1 end
 * return n * fact(n - 1) end
 * print(fact(5)) */
static const struct local fact_locals[] = {
    {"n", TY_I32, true},
};
static const struct insn fact_code[] = {
    GET(0), I32(2), {OP_I32_LT, 0},
    {OP_IF, 0},
    I32(1),
    {OP_RETURN, 0},
    {OP_END, 0},
    GET(0),
    GET(0), I32(1), {OP_I32_SUB, 0},
    {OP_CALL, 1},
    {OP_I32_MUL, 0},
    {OP_RETURN, 0},
};
static const struct insn call_main_code[] = {
    I32(5),
    {OP_CALL, 1},
    {OP_PRINT, 0},
};
static const struct func call_funcs[] = {
    {"main", NULL, 0, TY_I32, false, call_main_code,
     (int)(sizeof call_main_code / sizeof call_main_code[0])},
    {"fact", fact_locals, 1, TY_I32, true, fact_code,
     (int)(sizeof fact_code / sizeof fact_code[0])},
};

/* local a = 6; local n = 0; local k = 0
 * if 2 * 3 + 4 < 10 then n = n + 1 else n = n + 2 end   (folds the condition to false)
 * if 7 - 3 = 4 then n = n + 10 end                      (folds to true)
 * if 1.5 < 4.0 then n = n + 100 end                     (folds an f32 comparison)
 * if 1.5 = 4.0 then n = n + 7 end                       (folds an f32 equality)
 * n = 2 * a + n
 * while 1 < 2 do k = k + 1; break end                   (condition folds true, br_if folds away,
 *                                                        br 1 leaves the block)
 * while 2 < 1 do k = k + 100 end                        (condition folds false, br_if folds to jmp)
 * print(a + n + k) */
static const struct local fold_locals[] = {
    {"a", TY_I32, false},
    {"n", TY_I32, false},
    {"k", TY_I32, false},
};
static const struct insn fold_code[] = {
    {OP_I64_CONST, 1000000},              /* an i64 value, dropped */
    {OP_DROP, 0},
    I32(6), SET(0),
    I32(0), SET(1),
    I32(2), I32(3), {OP_I32_MUL, 0},
    I32(4), {OP_I32_ADD, 0},
    I32(10), {OP_I32_LT, 0},
    {OP_IF, 0},
    GET(1), I32(1), {OP_I32_ADD, 0}, SET(1),
    {OP_ELSE, 0},
    GET(1), I32(2), {OP_I32_ADD, 0}, SET(1),
    {OP_END, 0},
    I32(7), I32(3), {OP_I32_SUB, 0},
    I32(4), {OP_I32_EQ, 0},
    {OP_IF, 0},
    GET(1), I32(10), {OP_I32_ADD, 0}, SET(1),
    {OP_END, 0},
    {OP_F32_CONST, 0x3fc00000LL},         /* 1.5f */
    {OP_F32_CONST, 0x40800000LL},         /* 4.0f */
    {OP_F32_LT, 0},
    {OP_IF, 0},
    GET(1), I32(100), {OP_I32_ADD, 0}, SET(1),
    {OP_END, 0},
    {OP_F32_CONST, 0x3fc00000LL},         /* 1.5f */
    {OP_F32_CONST, 0x40800000LL},         /* 4.0f */
    {OP_F32_EQ, 0},
    {OP_IF, 0},
    GET(1), I32(7), {OP_I32_ADD, 0}, SET(1),
    {OP_END, 0},
    I32(2), GET(0), {OP_I32_MUL, 0},
    GET(1), {OP_I32_ADD, 0}, SET(1),
    I32(0), SET(2),
    {OP_BLOCK, 0},
    {OP_LOOP, 0},
    I32(1), I32(2), {OP_I32_LT, 0},
    {OP_I32_EQZ, 0},
    {OP_BR_IF, 1},
    GET(2), I32(1), {OP_I32_ADD, 0}, SET(2),
    {OP_BR, 1},
    {OP_END, 0},
    {OP_END, 0},
    {OP_BLOCK, 0},
    {OP_LOOP, 0},
    I32(2), I32(1), {OP_I32_LT, 0},
    {OP_I32_EQZ, 0},
    {OP_BR_IF, 1},
    GET(2), I32(100), {OP_I32_ADD, 0}, SET(2),
    {OP_BR, 0},
    {OP_END, 0},
    {OP_END, 0},
    GET(0), GET(1), {OP_I32_ADD, 0},
    GET(2), {OP_I32_ADD, 0},
    {OP_PRINT, 0},
};

/* local a..h = 1..8; local half = 1.5; local other = 2.5; local n, t, u = 0
 * print(a + ((b * c) + ((d * e) + (f * g))))   (three live results, a local still latent)
 * show(id(a))                                  (a void call and a call that returns a call)
 * twice(a)                                     (a dropped result frees its register)
 * if half < other then n = n + 1 end
 * if half = other then n = n + 3 end
 * if a = b then n = n + 5 end
 * a, t = b + c, a                              (a latent local must be spilled before the store)
 * u = t                                        (a latent reference to a different local)
 * print(a * 10 + t + n + u) */
static const struct local spill_locals[] = {
    {"a", TY_I32, false}, {"b", TY_I32, false}, {"c", TY_I32, false},
    {"d", TY_I32, false}, {"e", TY_I32, false}, {"f", TY_I32, false},
    {"g", TY_I32, false}, {"h", TY_I32, false}, {"half", TY_F32, false},
    {"other", TY_F32, false}, {"n", TY_I32, false}, {"t", TY_I32, false},
    {"u", TY_I32, false},
};
static const struct insn spill_code[] = {
    I32(1), SET(0),
    I32(2), SET(1),
    I32(3), SET(2),
    I32(4), SET(3),
    I32(5), SET(4),
    I32(6), SET(5),
    I32(7), SET(6),
    I32(8), SET(7),
    {OP_F32_CONST, 0x3fc00000LL}, SET(8),
    {OP_F32_CONST, 0x40200000LL}, SET(9),
    I32(0), SET(10),
    GET(0),
    GET(1), GET(2), {OP_I32_MUL, 0},
    GET(3), GET(4), {OP_I32_MUL, 0},
    GET(5), GET(6), {OP_I32_MUL, 0},
    {OP_I32_ADD, 0},
    {OP_I32_ADD, 0},
    {OP_I32_ADD, 0},
    {OP_PRINT, 0},
    GET(0), {OP_CALL, 1}, {OP_CALL, 2},
    GET(0), {OP_CALL, 1}, {OP_DROP, 0},
    GET(8), GET(9), {OP_F32_LT, 0},
    {OP_IF, 0},
    GET(10), I32(1), {OP_I32_ADD, 0}, SET(10),
    {OP_END, 0},
    GET(8), GET(9), {OP_F32_EQ, 0},
    {OP_IF, 0},
    GET(10), I32(3), {OP_I32_ADD, 0}, SET(10),
    {OP_END, 0},
    GET(0), GET(1), {OP_I32_EQ, 0},
    {OP_IF, 0},
    GET(10), I32(5), {OP_I32_ADD, 0}, SET(10),
    {OP_END, 0},
    I32(0), SET(11),
    GET(0),
    GET(1), GET(2), {OP_I32_ADD, 0},
    SET(0),
    SET(11),
    I32(0), SET(12),
    GET(11), SET(12),
    GET(0), I32(10), {OP_I32_MUL, 0},
    GET(11), {OP_I32_ADD, 0},
    GET(10), {OP_I32_ADD, 0},
    GET(12), {OP_I32_ADD, 0},
    {OP_PRINT, 0},
};

static const struct local twice_locals[] = {
    {"v", TY_I32, true},
};
static const struct insn twice_code[] = {
    GET(0), I32(2), {OP_I32_MUL, 0},
    {OP_RETURN, 0},
};
static const struct insn show_code[] = {
    GET(0), {OP_PRINT, 0},
    {OP_RETURN, 0},
};
static const struct insn id_code[] = {
    GET(0), {OP_CALL, 1},
    {OP_RETURN, 0},
};

static const struct example examples[] = {
    {"hello", {"Hello, world!\n"},
     (const struct func[]){{"main", NULL, 0, TY_I32, false, hello_code,
                            (int)(sizeof hello_code / sizeof hello_code[0])}}, 1},
    {"arithmetic", {NULL},
     (const struct func[]){{"main", NULL, 0, TY_I32, false, arithmetic_code,
                            (int)(sizeof arithmetic_code / sizeof arithmetic_code[0])}}, 1},
    {"branch", {NULL},
     (const struct func[]){{"main", branch_locals, 2, TY_I32, false, branch_code,
                            (int)(sizeof branch_code / sizeof branch_code[0])}}, 1},
    {"loop", {NULL},
     (const struct func[]){{"main", loop_locals, 2, TY_I32, false, loop_code,
                            (int)(sizeof loop_code / sizeof loop_code[0])}}, 1},
    {"call", {NULL}, call_funcs, 2},
    {"fold", {NULL},
     (const struct func[]){{"main", fold_locals, 3, TY_I32, false, fold_code,
                            (int)(sizeof fold_code / sizeof fold_code[0])}}, 1},
    {"spill", {NULL},
     (const struct func[]){{"main", spill_locals, 13, TY_I32, false, spill_code,
                            (int)(sizeof spill_code / sizeof spill_code[0])},
                           {"twice", twice_locals, 1, TY_I32, true, twice_code,
                            (int)(sizeof twice_code / sizeof twice_code[0])},
                           {"show", twice_locals, 1, TY_I32, false, show_code,
                            (int)(sizeof show_code / sizeof show_code[0])},
                           {"id", twice_locals, 1, TY_I32, true, id_code,
                            (int)(sizeof id_code / sizeof id_code[0])}}, 4},
};
#define NEXAMPLES ((int)(sizeof examples / sizeof examples[0]))

/* ------------------------------------------------------------------------------------------
 * stage_wasm: the function and its validation.
 *
 * Wasm validates a function by abstract interpretation over the operand stack: each operator
 * pops the types it needs and pushes the types it produces, and a control operator records the
 * height at which its block started. The same walk is what tells the compiler the type of every
 * value it will see, so this stage is also the type checker the JIT relies on.
 * ---------------------------------------------------------------------------------------- */

/* The examples are well typed by construction, so the failure side of this check never runs; it
 * exists so that the checks are real checks and not comments. */
static void expect(bool ok, const char *what, int pc)
{
    if (!ok) { /* GCOVR_EXCL_BR_LINE: the hardcoded functions are well typed */
        P("validation failed: %s at instruction %d\n", what, pc); /* GCOVR_EXCL_LINE: same */
        exit(1);                                                 /* GCOVR_EXCL_LINE: same */
    }
}

struct type_stack {
    enum ty t[64];
    int n;
};

static enum ty tpop(struct type_stack *ts, int pc)
{
    expect(ts->n > 0, "stack underflow", pc);
    ts->n--;
    return ts->t[ts->n];
}

static void tpush(struct type_stack *ts, enum ty t)
{
    ts->t[ts->n] = t;
    ts->n++;
}

static void tprint(const struct type_stack *ts)
{
    int i;
    P("[");
    for (i = 0; i < ts->n; i++) {
        if (i > 0) {
            P(" ");
        }
        P("%s", ty_name(ts->t[i]));
    }
    P("]");
}

static void print_insn(const struct example *ex, const struct func *f, int pc)
{
    const struct insn *in = &f->code[pc];
    P("  %3d  %-12s", pc, op_name(in->op));
    switch (in->op) { /* GCOVR_EXCL_BR_LINE: every operator kind has a case */
    case OP_I32_CONST:
    case OP_I64_CONST:
        P(" %lld", in->imm);
        break;
    case OP_F32_CONST:
        P(" bits %08llx", in->imm);
        break;
    case OP_LOCAL_GET:
    case OP_LOCAL_SET:
        P(" %d (%s)", (int)in->imm, f->locals[in->imm].name);
        break;
    case OP_BR:
    case OP_BR_IF:
        P(" depth %lld", in->imm);
        break;
    case OP_CALL:
        P(" %lld (%s)", in->imm, ex->funcs[in->imm].name);
        break;
    case OP_PRINT_STR:
        P(" %d", (int)in->imm);
        break;
    default:
        break;
    }
}

struct vframe {
    enum op kind;
    int height;
};

static int nparams(const struct func *f)
{
    int i, n = 0;
    for (i = 0; i < f->nlocals; i++) {
        if (f->locals[i].param) {
            n++;
        }
    }
    return n;
}

static void validate_function(const struct example *ex, const struct func *f)
{
    struct type_stack ts = {{TY_I32}, 0};
    struct vframe ctrl[16];
    int nctrl = 0;
    int pc;

    P("function %s (", f->name);
    if (nparams(f) > 0) {
        P("%s", ty_name(f->locals[0].ty));
    }
    P(") -> %s\n", f->has_result ? ty_name(f->result) : "void");
    if (f->nlocals == 0) {
        P("  locals: none\n");
    }
    for (pc = 0; pc < f->nlocals; pc++) {
        P("  local %d %s %s%s\n", pc, f->locals[pc].name, ty_name(f->locals[pc].ty),
          f->locals[pc].param ? " (param)" : "");
    }

    for (pc = 0; pc < f->ncode; pc++) {
        const struct insn *in = &f->code[pc];
        int i;
        print_insn(ex, f, pc);
        switch (in->op) { /* GCOVR_EXCL_BR_LINE: every operator kind has a case */
        case OP_I32_CONST: tpush(&ts, TY_I32); break;
        case OP_I64_CONST: tpush(&ts, TY_I64); break;
        case OP_F32_CONST: tpush(&ts, TY_F32); break;
        case OP_LOCAL_GET: tpush(&ts, f->locals[in->imm].ty); break;
        case OP_LOCAL_SET:
            expect(tpop(&ts, pc) == f->locals[in->imm].ty, "local.set type", pc);
            break;
        case OP_I32_ADD: case OP_I32_SUB: case OP_I32_MUL:
        case OP_I32_EQ: case OP_I32_LT:
            expect(tpop(&ts, pc) == TY_I32, "i32 operand", pc);
            expect(tpop(&ts, pc) == TY_I32, "i32 operand", pc);
            tpush(&ts, TY_I32);
            break;
        case OP_F32_EQ: case OP_F32_LT:
            expect(tpop(&ts, pc) == TY_F32, "f32 operand", pc);
            expect(tpop(&ts, pc) == TY_F32, "f32 operand", pc);
            tpush(&ts, TY_I32);
            break;
        case OP_I32_EQZ:
            expect(tpop(&ts, pc) == TY_I32, "i32.eqz operand", pc);
            tpush(&ts, TY_I32);
            break;
        case OP_BLOCK:
        case OP_LOOP:
            expect(ts.n == 0, "operand stack empty at a block boundary", pc);
            ctrl[nctrl].kind = in->op;
            ctrl[nctrl].height = ts.n;
            nctrl++;
            break;
        case OP_IF:
            expect(tpop(&ts, pc) == TY_I32, "if condition", pc);
            expect(ts.n == 0, "operand stack empty at a block boundary", pc);
            ctrl[nctrl].kind = OP_IF;
            ctrl[nctrl].height = ts.n;
            nctrl++;
            break;
        case OP_ELSE:
            expect(ts.n == ctrl[nctrl - 1].height, "else height", pc);
            break;
        case OP_END:
            expect(ts.n == ctrl[nctrl - 1].height, "end height", pc);
            nctrl--;
            break;
        case OP_BR:
            expect(ts.n == ctrl[nctrl - 1 - in->imm].height, "br height", pc);
            break;
        case OP_BR_IF:
            expect(tpop(&ts, pc) == TY_I32, "br_if condition", pc);
            expect(ts.n == ctrl[nctrl - 1 - in->imm].height, "br_if height", pc);
            break;
        case OP_CALL: {
            const struct func *callee = &ex->funcs[in->imm];
            int np = nparams(callee);
            for (i = 0; i < np; i++) {
                expect(tpop(&ts, pc) == callee->locals[np - 1 - i].ty, "call argument", pc);
            }
            if (callee->has_result) {
                tpush(&ts, callee->result);
            }
            break;
        }
        case OP_RETURN:
            if (f->has_result) {
                expect(tpop(&ts, pc) == f->result, "return type", pc);
            }
            expect(ts.n == 0, "return leaves the stack empty", pc);
            break;
        case OP_DROP: (void)tpop(&ts, pc); break;
        case OP_PRINT:
            expect(tpop(&ts, pc) == TY_I32, "print type", pc);
            break;
        case OP_PRINT_STR: break;
        }
        P("          stack: "); /* 10 spaces, to line up under the name */
        tprint(&ts);
        P("\n");
    }
}

static void stage_wasm(const struct example *ex)
{
    int i;
    P("== stage_wasm: each function, validated with a stack of value types ==\n");
    for (i = 0; i < ex->nfuncs; i++) {
        validate_function(ex, &ex->funcs[i]);
    }
}

/* ------------------------------------------------------------------------------------------
 * The macro assembler's instruction list, and the shadow stack the pass works on.
 *
 * The list is the only thing the pass hands to the target. It is machine independent on purpose:
 * an x64 or AArch64 macro assembler would turn each entry into one or more real instructions.
 * ---------------------------------------------------------------------------------------- */

enum reg { REG_R0, REG_R1, REG_R2, REG_A0, REG_A1, REG_F0, REG_F1, REG_S0, NREGS };
#define NAINT 3   /* allocatable integer registers r0..r2 */
#define NAFLT 2   /* allocatable float registers f0..f1 */

static const char *const reg_names[NREGS] = {"r0", "r1", "r2", "a0", "a1", "f0", "f1", "s0"};

enum okind { O_REG, O_IMM, O_LOCAL, O_SLOT };

struct operand {
    enum okind kind;
    long long v;
};

enum mop {
    M_MOV, M_LOAD, M_STORE, M_ADD, M_SUB, M_MUL, M_CMP, M_EQZ,
    M_JMP, M_JZ, M_JNZ, M_LABEL, M_CALL, M_RET, M_PRINT, M_PRINT_STR
};

enum cmpk { CMP_EQ, CMP_LT };

struct minsn {
    enum mop op;
    struct operand dst, a;
    long long imm;      /* label id, function index or string index */
    enum ty ty;         /* operand type, for a comparison */
    enum cmpk cmp;
};

#define MAXCODE 512
#define MAXLABELS 32
#define MAXSHADOW 64

struct compiled {
    struct minsn code[MAXCODE];
    int n;
    int label_pc[MAXLABELS];
    int nslots;
};

enum skind { SK_CONST, SK_LOCAL, SK_REG, SK_MEM };

struct sval {
    enum skind kind;
    enum ty ty;
    long long c;    /* the bits of a constant */
    int idx;        /* local index, register id, or spill slot */
};

struct cframe {
    enum op kind;
    int label;       /* branch target: the loop head, or the end of a block or if */
    int else_label;
    bool seen_else;
};

struct compiler {
    const struct example *ex;
    const struct func *f;
    struct sval sh[MAXSHADOW];
    int sp;
    unsigned used;   /* one bit per register id */
    int slots;       /* next free frame slot; locals take 0..nlocals-1 */
    int nlabels;
    struct cframe fc[16];
    int nfc;
    struct compiled *out;
};

static long long g_compiled;
static long long g_folded;
static long long g_brfold;
static long long g_spills;
static long long g_reloads;

static float f32_of_bits(long long bits)
{
    uint32_t b = (uint32_t)bits;
    float v;
    memcpy(&v, &b, sizeof v);
    return v;
}

static void print_operand(struct operand o)
{
    switch (o.kind) { /* GCOVR_EXCL_BR_LINE: every operand kind has a case */
    case O_REG: P("%s", reg_names[o.v]); break;
    case O_IMM: P("%lld", o.v); break;
    case O_LOCAL: P("[local %lld]", o.v); break;
    case O_SLOT: P("[slot %lld]", o.v); break;
    }
}

static void print_minstr(const struct minsn *in)
{
    switch (in->op) { /* GCOVR_EXCL_BR_LINE: every instruction kind has a case */
    case M_MOV:
        P("mov ");
        print_operand(in->dst);
        P(", ");
        print_operand(in->a);
        break;
    case M_LOAD:
        P("load ");
        print_operand(in->dst);
        P(", ");
        print_operand(in->a);
        break;
    case M_STORE:
        P("store ");
        print_operand(in->dst);
        P(", ");
        print_operand(in->a);
        break;
    case M_ADD: case M_SUB: case M_MUL:
        P("%s ", in->op == M_ADD ? "add" : in->op == M_SUB ? "sub" : "mul");
        print_operand(in->dst);
        P(", ");
        print_operand(in->a);
        break;
    case M_CMP:
        P("cmp.%s.%s ", ty_name(in->ty), in->cmp == CMP_EQ ? "eq" : "lt");
        print_operand(in->dst);
        P(", ");
        print_operand(in->a);
        break;
    case M_EQZ:
        P("eqz ");
        print_operand(in->dst);
        break;
    case M_JMP: P("jmp L%lld", in->imm); break;
    case M_JZ:
        P("jz ");
        print_operand(in->a);
        P(", L%lld", in->imm);
        break;
    case M_JNZ:
        P("jnz ");
        print_operand(in->a);
        P(", L%lld", in->imm);
        break;
    case M_LABEL: P("L%lld:", in->imm); break;
    case M_CALL: P("call %lld", in->imm); break;
    case M_RET: P("ret"); break;
    case M_PRINT:
        P("print ");
        print_operand(in->a);
        break;
    case M_PRINT_STR: P("print_str %lld", in->imm); break;
    }
}

static void print_shadow(const struct compiler *c)
{
    int i;
    P("[");
    for (i = 0; i < c->sp; i++) {
        const struct sval *v = &c->sh[i];
        if (i > 0) {
            P(" ");
        }
        switch (v->kind) { /* GCOVR_EXCL_BR_LINE: every shadow value kind has a case */
        case SK_CONST:
            if (v->ty == TY_F32) {
                P("#%g", (double)f32_of_bits(v->c));
            } else {
                P("#%lld", v->c);
            }
            break;
        case SK_LOCAL: P("local%d", v->idx); break;
        case SK_REG: P("%s", reg_names[v->idx]); break;
        case SK_MEM: P("slot%d", v->idx); break;
        }
        P("/%s", ty_name(v->ty));
    }
    P("]");
}

/* Emit one macro-assembler instruction. */
static void emit(struct compiler *c, struct minsn in)
{
    if (c->out->n == MAXCODE) { /* GCOVR_EXCL_BR_LINE: MAXCODE is larger than any example produces */
        P("too much code\n"); /* GCOVR_EXCL_LINE: MAXCODE is larger than any example produces */
        exit(1);              /* GCOVR_EXCL_LINE: same */
    }
    c->out->code[c->out->n] = in;
    c->out->n++;
}

static void emit_reg_reg(struct compiler *c, enum mop op, int dst, int src)
{
    struct minsn in = {op, {O_REG, dst}, {O_REG, src}, 0, TY_I32, CMP_EQ};
    emit(c, in);
}

static void emit_reg_imm(struct compiler *c, enum mop op, int dst, long long imm)
{
    struct minsn in = {op, {O_REG, dst}, {O_IMM, imm}, 0, TY_I32, CMP_EQ};
    emit(c, in);
}

static void emit_load(struct compiler *c, int dst, enum okind kind, int slot)
{
    struct minsn in = {M_LOAD, {O_REG, dst}, {kind, slot}, 0, TY_I32, CMP_EQ};
    emit(c, in);
}

static void emit_store(struct compiler *c, enum okind kind, int slot, int src)
{
    struct minsn in = {M_STORE, {kind, slot}, {O_REG, src}, 0, TY_I32, CMP_EQ};
    emit(c, in);
}

static void emit_jump(struct compiler *c, enum mop op, int reg, int label)
{
    struct minsn in = {op, {O_REG, 0}, {O_REG, reg}, label, TY_I32, CMP_EQ};
    emit(c, in);
}

static void emit_label(struct compiler *c, int label)
{
    struct minsn in = {M_LABEL, {O_REG, 0}, {O_REG, 0}, label, TY_I32, CMP_EQ};
    c->out->label_pc[label] = c->out->n;
    emit(c, in);
}

static int new_label(struct compiler *c)
{
    int l = c->nlabels;
    c->nlabels++;
    return l;
}

static void cpush(struct compiler *c, struct sval v)
{
    c->sh[c->sp] = v;
    c->sp++;
}

static struct sval cpop(struct compiler *c)
{
    c->sp--;
    return c->sh[c->sp];
}

static struct sval mk_const(enum ty ty, long long bits)
{
    struct sval v = {SK_CONST, ty, bits, 0};
    return v;
}

static struct sval mk_reg(enum ty ty, int reg)
{
    struct sval v = {SK_REG, ty, 0, reg};
    return v;
}

static struct sval mk_local(enum ty ty, int idx)
{
    struct sval v = {SK_LOCAL, ty, 0, idx};
    return v;
}

static int find_free(unsigned used, int base, int count)
{
    int i;
    for (i = 0; i < count; i++) {
        if (!(used & (1u << (base + i)))) {
            return base + i;
        }
    }
    return -1;
}

static void free_reg(struct compiler *c, int reg)
{
    c->used &= ~(1u << reg);
}

static void spill_all(struct compiler *c);

/* Allocate a register of the class the type belongs to, spilling if none is free. */
static int alloc_reg(struct compiler *c, enum ty ty)
{
    int base = ty == TY_F32 ? REG_F0 : REG_R0;
    int count = ty == TY_F32 ? NAFLT : NAINT;
    int r = find_free(c->used, base, count);
    if (r < 0) {
        spill_all(c);
        r = find_free(c->used, base, count); /* the spill freed every allocatable register */
    }
    c->used |= 1u << r;
    return r;
}

/* Move a popped value into the given register, which the caller has already claimed. */
static void move_to(struct compiler *c, struct sval *v, int dst)
{
    switch (v->kind) { /* GCOVR_EXCL_BR_LINE: every shadow value kind has a case */
    case SK_REG:
        if (v->idx != dst) {
            emit_reg_reg(c, M_MOV, dst, v->idx);
            free_reg(c, v->idx);
        }
        break;
    case SK_CONST:
        emit_reg_imm(c, M_MOV, dst, v->c);
        break;
    case SK_LOCAL:
        emit_load(c, dst, O_LOCAL, v->idx);
        break;
    case SK_MEM:
        emit_load(c, dst, O_SLOT, v->idx);
        g_reloads++;
        break;
    }
}

/* The value's register, allocating one and materializing the value if it needs it. */
static int value_reg(struct compiler *c, struct sval *v)
{
    int r;
    if (v->kind == SK_REG) {
        return v->idx;
    }
    r = alloc_reg(c, v->ty);
    move_to(c, v, r);
    return r;
}

/* Spill every register and every local that the shadow stack still holds. Winch's spill_impl
 * walks the stack bottom to top, stores a register with masm.push, and loads a local through a
 * scratch register before pushing it too; the entries become memory values. */
static void spill_all(struct compiler *c)
{
    bool started = false;
    int i;
    for (i = 0; i < c->sp; i++) {
        struct sval *v = &c->sh[i];
        int slot;
        if (v->kind != SK_REG && v->kind != SK_LOCAL) {
            continue;
        }
        slot = c->slots;
        c->slots++;
        if (!started) {
            P("      spill:");
            started = true;
        }
        if (v->kind == SK_REG) {
            emit_store(c, O_SLOT, slot, v->idx);
            P(" %s -> slot %d", reg_names[v->idx], slot);
            free_reg(c, v->idx);
        } else {
            emit_load(c, REG_S0, O_LOCAL, v->idx);
            emit_store(c, O_SLOT, slot, REG_S0);
            P(" local%d -> slot %d", v->idx, slot);
        }
        v->kind = SK_MEM;
        v->idx = slot;
        g_spills++;
    }
    if (started) {
        P("\n");
    }
}

enum bop { B_ADD, B_SUB, B_MUL, B_EQ, B_LT };

static void emit_cmp(struct compiler *c, int dst, struct operand rhs, enum ty ty, enum cmpk cmp)
{
    struct minsn in = {M_CMP, {O_REG, dst}, rhs, 0, ty, cmp};
    emit(c, in);
}

/* One binary operator: fold two constants, use an immediate for a constant right operand, or
 * materialize both operands into registers. The left operand's register becomes the result, as
 * in Winch's binop. */
static void compile_binop(struct compiler *c, enum bop op, enum ty ty)
{
    struct sval rhs = cpop(c);
    struct sval lhs = cpop(c);
    int dst, src = 0;
    struct operand o;

    if (lhs.kind == SK_CONST && rhs.kind == SK_CONST) {
        long long v = 0;
        switch (op) { /* GCOVR_EXCL_BR_LINE: every binary operator has a case */
        case B_ADD: v = (int32_t)((int32_t)lhs.c + (int32_t)rhs.c); break;
        case B_SUB: v = (int32_t)((int32_t)lhs.c - (int32_t)rhs.c); break;
        case B_MUL: v = (int32_t)((int32_t)lhs.c * (int32_t)rhs.c); break;
        case B_EQ:
            if (ty == TY_F32) {
                v = f32_of_bits(lhs.c) == f32_of_bits(rhs.c);
            } else {
                v = (int32_t)lhs.c == (int32_t)rhs.c;
            }
            break;
        case B_LT:
            if (ty == TY_F32) {
                v = f32_of_bits(lhs.c) < f32_of_bits(rhs.c);
            } else {
                v = (int32_t)lhs.c < (int32_t)rhs.c;
            }
            break;
        }
        g_folded++;
        P("        decision: the two constants fold to #%lld\n", v);
        cpush(c, mk_const(op == B_EQ || op == B_LT ? TY_I32 : ty, v));
        return;
    }

    dst = value_reg(c, &lhs);
    o = rhs.kind == SK_CONST ? (struct operand){O_IMM, rhs.c} : (struct operand){O_REG, 0};
    if (rhs.kind != SK_CONST) {
        src = value_reg(c, &rhs);
        o.v = src;
    }
    switch (op) { /* GCOVR_EXCL_BR_LINE: every binary operator has a case */
    case B_ADD: case B_SUB: case B_MUL: {
        struct minsn in = {op == B_ADD ? M_ADD : op == B_SUB ? M_SUB : M_MUL,
                           {O_REG, dst}, o, 0, ty, CMP_EQ};
        emit(c, in);
        break;
    }
    case B_EQ: case B_LT:
        emit_cmp(c, dst, o, ty, op == B_EQ ? CMP_EQ : CMP_LT);
        break;
    }
    if (rhs.kind == SK_CONST) {
        P("        decision: %s as dst, the immediate %lld as rhs\n", reg_names[dst], rhs.c);
    } else {
        P("        decision: %s as dst, %s as rhs\n", reg_names[dst], reg_names[src]);
        free_reg(c, src);
    }
    cpush(c, mk_reg(op == B_EQ || op == B_LT ? TY_I32 : ty, dst));
}

/* Does the shadow stack still hold an unmaterialized reference to this local? Like Winch's
 * Stack::contains_latent_local: if it does, the pass must spill before overwriting the local, or
 * the pending reference would later read the new value instead of the old one. */
static bool holds_local(const struct compiler *c, int idx)
{
    int i;
    for (i = 0; i < c->sp; i++) {
        if (c->sh[i].kind == SK_LOCAL && c->sh[i].idx == idx) {
            return true;
        }
    }
    return false;
}

static void compile_insn(struct compiler *c, int pc)
{
    const struct insn *in = &c->f->code[pc];

    switch (in->op) { /* GCOVR_EXCL_BR_LINE: every operator kind has a case */
    case OP_I32_CONST:
    case OP_I64_CONST:
    case OP_F32_CONST:
        cpush(c, mk_const(in->op == OP_I32_CONST ? TY_I32
                          : in->op == OP_I64_CONST ? TY_I64 : TY_F32, in->imm));
        P("        decision: stays a constant, no instruction\n");
        break;
    case OP_LOCAL_GET:
        cpush(c, mk_local(c->f->locals[in->imm].ty, (int)in->imm));
        P("        decision: stays in its local slot, no instruction\n");
        break;
    case OP_LOCAL_SET: {
        struct sval v;
        int r;
        if (holds_local(c, (int)in->imm)) {
            P("        decision: spill first, the stack still refers to local %lld\n", in->imm);
            spill_all(c);
        }
        v = cpop(c);
        r = value_reg(c, &v);
        emit_store(c, O_LOCAL, (int)in->imm, r);
        P("        decision: store from %s into local %lld\n", reg_names[r], in->imm);
        free_reg(c, r);
        break;
    }
    case OP_I32_ADD: compile_binop(c, B_ADD, TY_I32); break;
    case OP_I32_SUB: compile_binop(c, B_SUB, TY_I32); break;
    case OP_I32_MUL: compile_binop(c, B_MUL, TY_I32); break;
    case OP_I32_EQ: compile_binop(c, B_EQ, TY_I32); break;
    case OP_I32_LT: compile_binop(c, B_LT, TY_I32); break;
    case OP_F32_EQ: compile_binop(c, B_EQ, TY_F32); break;
    case OP_F32_LT: compile_binop(c, B_LT, TY_F32); break;
    case OP_I32_EQZ: {
        struct sval v = cpop(c);
        int r;
        if (v.kind == SK_CONST) {
            g_folded++;
            P("        decision: the constant folds to #%d\n", v.c == 0);
            cpush(c, mk_const(TY_I32, v.c == 0));
            break;
        }
        r = value_reg(c, &v);
        {
            struct minsn m = {M_EQZ, {O_REG, r}, {O_REG, r}, 0, TY_I32, CMP_EQ};
            emit(c, m);
        }
        P("        decision: eqz of %s, in place\n", reg_names[r]);
        cpush(c, mk_reg(TY_I32, r));
        break;
    }
    case OP_BLOCK:
        c->fc[c->nfc].kind = OP_BLOCK;
        c->fc[c->nfc].label = new_label(c);
        c->nfc++;
        P("        decision: the block's exit is L%d\n", c->fc[c->nfc - 1].label);
        break;
    case OP_LOOP: {
        int l = new_label(c);
        emit_label(c, l);
        c->fc[c->nfc].kind = OP_LOOP;
        c->fc[c->nfc].label = l;
        c->nfc++;
        P("        decision: the loop's head is L%d, bound here\n", l);
        break;
    }
    case OP_IF: {
        struct sval cond = cpop(c);
        struct cframe *fr;
        int else_l = new_label(c);
        int end_l = new_label(c);
        if (cond.kind == SK_CONST) {
            g_brfold++;
            if (cond.c != 0) {
                P("        decision: branch folded away, the condition is true\n");
            } else {
                emit_jump(c, M_JMP, 0, else_l);
                P("        decision: branch folded to jmp L%d, the condition is false\n", else_l);
            }
        } else {
            int r = value_reg(c, &cond);
            emit_jump(c, M_JZ, r, else_l);
            P("        decision: jz %s, L%d when the condition is zero\n", reg_names[r], else_l);
            free_reg(c, r);
        }
        fr = &c->fc[c->nfc];
        fr->kind = OP_IF;
        fr->label = end_l;
        fr->else_label = else_l;
        fr->seen_else = false;
        c->nfc++;
        break;
    }
    case OP_ELSE: {
        struct cframe *fr = &c->fc[c->nfc - 1];
        emit_jump(c, M_JMP, 0, fr->label);
        emit_label(c, fr->else_label);
        fr->seen_else = true;
        P("        decision: jmp L%d over the else arm, bind L%d\n", fr->label, fr->else_label);
        break;
    }
    case OP_END: {
        struct cframe *fr = &c->fc[c->nfc - 1];
        if (fr->kind == OP_IF) {
            if (!fr->seen_else) {
                emit_label(c, fr->else_label);
            }
            emit_label(c, fr->label);
            P("        decision: bind L%d\n", fr->label);
        } else if (fr->kind == OP_BLOCK) {
            emit_label(c, fr->label);
            P("        decision: bind the exit L%d\n", fr->label);
        } else {
            P("        decision: a loop end binds nothing, L%d is at the head\n", fr->label);
        }
        c->nfc--;
        break;
    }
    case OP_BR: {
        struct cframe *fr = &c->fc[c->nfc - 1 - (int)in->imm];
        emit_jump(c, M_JMP, 0, fr->label);
        P("        decision: unconditional jmp L%d\n", fr->label);
        break;
    }
    case OP_BR_IF: {
        struct sval cond = cpop(c);
        struct cframe *fr = &c->fc[c->nfc - 1 - (int)in->imm];
        if (cond.kind == SK_CONST) {
            g_brfold++;
            if (cond.c != 0) {
                emit_jump(c, M_JMP, 0, fr->label);
                P("        decision: branch folded to jmp L%d, the condition is true\n", fr->label);
            } else {
                P("        decision: branch folded away, the condition is false\n");
            }
        } else {
            int r = value_reg(c, &cond);
            emit_jump(c, M_JNZ, r, fr->label);
            P("        decision: jnz %s, L%d\n", reg_names[r], fr->label);
            free_reg(c, r);
        }
        break;
    }
    case OP_CALL: {
        const struct func *callee = &c->ex->funcs[in->imm];
        int np = nparams(callee);
        int i;
        /* Winch spills the value stack before a call, because the callee may use every
         * register; then the arguments move to the ABI registers. */
        spill_all(c);
        for (i = np - 1; i >= 0; i--) {
            struct sval arg = cpop(c);
            int ar = REG_A0 + i;
            c->used |= 1u << ar;
            move_to(c, &arg, ar);
        }
        {
            struct minsn m = {M_CALL, {O_REG, 0}, {O_REG, 0}, in->imm, TY_I32, CMP_EQ};
            emit(c, m);
        }
        for (i = 0; i < np; i++) {
            free_reg(c, REG_A0 + i);
        }
        if (callee->has_result) {
            c->used |= 1u << REG_A0;
            cpush(c, mk_reg(callee->result, REG_A0));
        }
        P("        decision: spill, arguments to a0, call %lld\n", in->imm);
        break;
    }
    case OP_RETURN: {
        if (c->f->has_result) {
            struct sval v = cpop(c);
            c->used |= 1u << REG_A0;
            move_to(c, &v, REG_A0);
            P("        decision: result to a0, ret\n");
        } else {
            P("        decision: ret\n");
        }
        {
            struct minsn m = {M_RET, {O_REG, 0}, {O_REG, 0}, 0, TY_I32, CMP_EQ};
            emit(c, m);
        }
        break;
    }
    case OP_DROP: {
        struct sval v = cpop(c);
        if (v.kind == SK_REG) {
            free_reg(c, v.idx);
            P("        decision: discard, freeing %s\n", reg_names[v.idx]);
        } else {
            P("        decision: discard, no instruction\n");
        }
        break;
    }
    case OP_PRINT: {
        struct sval v = cpop(c);
        int r = value_reg(c, &v);
        struct minsn m = {M_PRINT, {O_REG, 0}, {O_REG, r}, 0, TY_I32, CMP_EQ};
        emit(c, m);
        P("        decision: materialize into %s and print\n", reg_names[r]);
        free_reg(c, r);
        break;
    }
    case OP_PRINT_STR: {
        struct minsn m = {M_PRINT_STR, {O_REG, 0}, {O_REG, 0}, in->imm, TY_I32, CMP_EQ};
        emit(c, m);
        P("        decision: print string %lld\n", in->imm);
        break;
    }
    }
    g_compiled++;
}

static struct compiled g_code[4];

static void stage_compile(const struct example *ex)
{
    int i, pc;
    P("== stage_compile: the single forward pass, shadow stack and decisions ==\n");
    for (i = 0; i < ex->nfuncs; i++) {
        struct compiler c;
        memset(&c, 0, sizeof c);
        c.ex = ex;
        c.f = &ex->funcs[i];
        c.slots = c.f->nlocals;
        c.out = &g_code[i];
        memset(c.out, 0, sizeof *c.out);
        P("function %s\n", c.f->name);
        for (pc = 0; pc < c.f->ncode; pc++) {
            print_insn(ex, c.f, pc);
            P("\n        before ");
            print_shadow(&c);
            P("\n");
            compile_insn(&c, pc);
            P("        after  ");
            print_shadow(&c);
            P("\n");
        }
        c.out->nslots = c.slots;
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_emit: the list the macro assembler was given. It was appended by stage_compile; this
 * stage only prints it, which is the point: there is no IR to lower from.
 * ---------------------------------------------------------------------------------------- */

static void stage_emit(const struct example *ex)
{
    int i, pc;
    P("== stage_emit: the instruction list handed to the macro assembler ==\n");
    P("   (appended during the pass in stage_compile; nothing is read back from an IR)\n");
    for (i = 0; i < ex->nfuncs; i++) {
        P("function %s: %d frame slots, %d instructions\n", ex->funcs[i].name,
          g_code[i].nslots, g_code[i].n);
        for (pc = 0; pc < g_code[i].n; pc++) {
            P("  %3d  ", pc);
            print_minstr(&g_code[i].code[pc]);
            P("\n");
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_run: interpret the list. A register file, a frame per activation, and labels resolved
 * to instruction indices at bind time.
 * ---------------------------------------------------------------------------------------- */

#define MAXLOCALS 16
#define MAXSLOTS 32
#define MAXFRAMES 16

struct frame {
    long long locals[MAXLOCALS];
    long long slots[MAXSLOTS];
    long long r[NREGS];
};

static struct frame g_frames[MAXFRAMES];
static int g_depth;
static const struct example *g_ex;

static long long operand_value(const struct frame *fr, struct operand o)
{
    if (o.kind == O_REG) {
        return fr->r[o.v];
    }
    if (o.kind == O_IMM) {
        return o.v;
    }
    if (o.kind == O_LOCAL) {
        return fr->locals[o.v];
    }
    return fr->slots[o.v];
}

static void store_value(struct frame *fr, struct operand dst, long long v)
{
    if (dst.kind == O_LOCAL) {
        fr->locals[dst.v] = v;
    } else {
        fr->slots[dst.v] = v;
    }
}

static void run_function(int fi)
{
    const struct compiled *cp = &g_code[fi];
    struct frame *fr = &g_frames[g_depth];
    int pc = 0;
    int stop = 0;
    int i;

    g_depth++;
    memset(fr, 0, sizeof *fr);
    if (g_depth > 1) {
        struct frame *caller = &g_frames[g_depth - 2];
        int np = nparams(&g_ex->funcs[fi]);
        for (i = 0; i < np; i++) {
            fr->locals[i] = caller->r[REG_A0 + i];
        }
    }

    while (!stop && pc < cp->n) {
        const struct minsn *in = &cp->code[pc];
        int next = pc + 1;
        switch (in->op) { /* GCOVR_EXCL_BR_LINE: every instruction kind has a case */
        case M_MOV:
        case M_LOAD:
            fr->r[in->dst.v] = operand_value(fr, in->a);
            break;
        case M_STORE:
            store_value(fr, in->dst, fr->r[in->a.v]);
            break;
        case M_ADD:
            fr->r[in->dst.v] = fr->r[in->dst.v] + operand_value(fr, in->a);
            break;
        case M_SUB:
            fr->r[in->dst.v] = fr->r[in->dst.v] - operand_value(fr, in->a);
            break;
        case M_MUL:
            fr->r[in->dst.v] = fr->r[in->dst.v] * operand_value(fr, in->a);
            break;
        case M_CMP: {
            long long lhs = fr->r[in->dst.v];
            if (in->ty == TY_F32) {
                float x = f32_of_bits(lhs);
                float y = f32_of_bits(operand_value(fr, in->a));
                fr->r[in->dst.v] = in->cmp == CMP_EQ ? x == y : x < y;
            } else {
                long long rhs = operand_value(fr, in->a);
                fr->r[in->dst.v] = in->cmp == CMP_EQ ? lhs == rhs : lhs < rhs;
            }
            break;
        }
        case M_EQZ:
            fr->r[in->dst.v] = fr->r[in->dst.v] == 0;
            break;
        case M_JMP:
            next = cp->label_pc[in->imm];
            break;
        case M_JZ:
            if (fr->r[in->a.v] == 0) {
                next = cp->label_pc[in->imm];
            }
            break;
        case M_JNZ:
            if (fr->r[in->a.v] != 0) {
                next = cp->label_pc[in->imm];
            }
            break;
        case M_LABEL: break;
        case M_CALL:
            run_function((int)in->imm);
            break;
        case M_RET:
            stop = 1;
            break;
        case M_PRINT:
            printf("%lld\n", operand_value(fr, in->a));
            break;
        case M_PRINT_STR:
            fputs(g_ex->strings[in->imm], stdout);
            break;
        }
        pc = next;
    }

    {
        long long result = fr->r[REG_A0];
        g_depth--;
        if (g_depth > 0) {
            g_frames[g_depth - 1].r[REG_A0] = result;
        }
    }
}

static void stage_run(const struct example *ex)
{
    P("== stage_run: interpret the list, starting at main ==\n");
    g_ex = ex;
    run_function(0);
    P("counters:\n");
    P("  wasm instructions compiled: %lld\n", g_compiled);
    P("  constants folded: %lld\n", g_folded);
    P("  branches folded: %lld\n", g_brfold);
    P("  values spilled: %lld\n", g_spills);
    P("  values reloaded: %lld\n", g_reloads);
}

int main(int argc, char **argv)
{
    const struct example *ex = NULL;
    int i;

    if (argc >= 2) {
        for (i = 0; i < NEXAMPLES; i++) {
            if (strcmp(argv[1], examples[i].name) == 0) {
                ex = &examples[i];
                break;
            }
        }
    }
    if (ex == NULL) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }
    /* argv[2], a code.bin path, is accepted for the repository contract and ignored: the entry
     * interprets the list instead of writing machine code. */
    stage_wasm(ex);
    stage_compile(ex);
    stage_emit(ex);
    stage_run(ex);
    return 0;
}
