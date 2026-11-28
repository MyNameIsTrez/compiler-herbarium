/*
 * ruby: a cut-down version of YJIT, the JIT that CRuby runs beside the YARV interpreter.
 *
 * YJIT does not compile a method when it is loaded, and it does not record traces. It waits
 * until a basic block is first reached, looks at the types of the values the block is about
 * to use, and compiles that block once for those types. The compiled block starts with a
 * guard per live value: if a later entry brings a value of another type, the guard exits to
 * the interpreter, which hands the compiler the types it just saw. That entry becomes a
 * second version of the same block, with its own guards and its own side exits. This is lazy
 * basic block versioning, and it needs no type analysis: the program's own first executions
 * decide which versions exist and in which order.
 *
 * Invariants are the other half. A version that folds a constant, assumes a method target or
 * assumes a value's type is only valid while that assumption holds. YJIT keeps a table from
 * each assumption to the versions that rely on it; when the assumption is invalidated, the
 * versions are dropped and the next entry compiles a fresh one.
 *
 * This entry skips the parser and the YARV compiler. Each example is written as a small
 * stack bytecode by hand, in the shape YARV would produce. The bytecode is split into basic
 * blocks, versions are made lazily while a reference interpreter runs the program, every
 * version is lowered to a machine-independent instruction list, and the versions themselves
 * are then interpreted. No machine code is emitted, so there is no code.bin: where YJIT
 * would assemble x86-64, this entry stops at the instruction list and interprets it.
 *
 * Usage: ./a.out <example> [code.bin]
 *   stdout: the program's output. stderr: the dumps after every stage. code.bin is ignored.
 *
 * Stages:
 *   stage_bytecode    the guest bytecode, its constants and globals, and its basic blocks
 *   stage_versions    run the program lazily, creating a version at each first entry and a
 *                     new version whenever a guard side-exits with types it has not seen
 *   stage_codegen     lower every version to loads, guarded operations, branches and exits
 *   stage_invariants  the assumptions each version makes, and the invalidation and
 *                     recompilation that a store to an assumed-constant global causes
 *   stage_run         interpret the versions, follow their side exits, count the results
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_FUNCS 8
#define MAX_CONSTS 32
#define MAX_GLOBALS 8
#define MAX_FUNC_CODE 64
#define MAX_LOCALS 8
#define MAX_BLOCKS 64
#define MAX_VERSIONS 64
#define MAX_GUARDS 8
#define MAX_ASSUMPS 24
#define MAX_IR 96
#define MAX_FRAMES 32
#define STACK_SLOTS 32
#define MAX_INV_EVENTS 16
#define MAX_STRINGS 16
#define STRING_SIZE 64

/* ------------------------------------------------------------------------------------------
 * Values
 *
 * The types YJIT specializes on are the ones the examples can produce: an integer, a string,
 * and the false value that Lua's comparisons and an unset global give. An integer stands for
 * true as well, since only false is falsey. No floats and no heap objects are modelled.
 * ---------------------------------------------------------------------------------------- */

enum val_kind { VAL_INT, VAL_STR, VAL_FALSE };

struct value {
    enum val_kind kind;
    long i;
    const char *s;
};

static const char *const kind_names[] = { "int", "str", "false" };

static struct value value_int(long i)
{
    struct value v;
    v.kind = VAL_INT;
    v.i = i;
    v.s = NULL;
    return v;
}

static struct value value_str(const char *s)
{
    struct value v;
    v.kind = VAL_STR;
    v.i = 0;
    v.s = s;
    return v;
}

static struct value value_false(void)
{
    struct value v;
    v.kind = VAL_FALSE;
    v.i = 0;
    v.s = NULL;
    return v;
}

static struct value value_of_kind(enum val_kind kind)
{
    struct value v;
    v.kind = kind;
    v.i = 0;
    v.s = NULL;
    return v;
}

static int is_falsey(struct value v)
{
    return v.kind == VAL_FALSE;
}

/* ------------------------------------------------------------------------------------------
 * The guest bytecode: a stack machine with the shape of YARV's instructions.
 * ---------------------------------------------------------------------------------------- */

enum opcode {
    OP_CONST,
    OP_LOAD_LOCAL,
    OP_STORE_LOCAL,
    OP_LOAD_GLOBAL,
    OP_STORE_GLOBAL,
    OP_ADD,
    OP_CONCAT,
    OP_SUB,
    OP_MUL,
    OP_LT,
    OP_JUMP,
    OP_BRANCH_FALSE,
    OP_CALL,
    OP_PRINT,
    OP_RETURN,
    OP_HALT
};

static const char *const opcode_names[] = {
    "const", "load.local", "store.local", "load.global", "store.global", "add", "concat",
    "sub", "mul", "lt", "jump", "branch.false", "call", "print", "return", "halt"
};

struct insn {
    unsigned char op;
    int a;
    int b;
};

struct func {
    const char *name;
    int nlocals;
    enum val_kind ret_kind;
    int ncode;
    struct insn code[MAX_FUNC_CODE];
};

struct global_def {
    const char *name;
    struct value initial;
};

static struct func funcs[MAX_FUNCS];
static int nfuncs;
static struct value consts[MAX_CONSTS];
static int nconsts;
static struct global_def gdefs[MAX_GLOBALS];
static int ngdefs;
static struct value gvals[MAX_GLOBALS];

static int cur_func;

static void emit(enum opcode op, int a, int b)
{
    struct func *f = &funcs[cur_func];
    f->code[f->ncode].op = (unsigned char)op;
    f->code[f->ncode].a = a;
    f->code[f->ncode].b = b;
    f->ncode++;
}

static int add_const(struct value v)
{
    consts[nconsts] = v;
    nconsts++;
    return nconsts - 1;
}

static int add_global(const char *name, struct value initial)
{
    gdefs[ngdefs].name = name;
    gdefs[ngdefs].initial = initial;
    ngdefs++;
    return ngdefs - 1;
}

static int begin_func(const char *name, int nlocals, enum val_kind ret_kind)
{
    struct func *f = &funcs[nfuncs];
    f->name = name;
    f->nlocals = nlocals;
    f->ret_kind = ret_kind;
    f->ncode = 0;
    cur_func = nfuncs;
    nfuncs++;
    return cur_func;
}

/* ------------------------------------------------------------------------------------------
 * Basic blocks, in the order YJIT's BlockId (iseq, instruction index) would name them.
 * ---------------------------------------------------------------------------------------- */

struct block {
    int func;
    int ord;      /* position within its function, as in f0:b2 */
    int start;
    int end;
    int nsucc;
    int succ[2];
};

static struct block blocks[MAX_BLOCKS];
static int nblocks;
static unsigned char block_start[MAX_FUNCS][MAX_FUNC_CODE];
static int block_index[MAX_FUNCS][MAX_FUNC_CODE];

static void build_blocks(void)
{
    int f;
    int pc;

    nblocks = 0;
    memset(block_start, 0, sizeof block_start);
    for (f = 0; f < MAX_FUNCS; f++) {
        for (pc = 0; pc < MAX_FUNC_CODE; pc++) {
            block_index[f][pc] = -1;
        }
    }

    for (f = 0; f < nfuncs; f++) {
        struct func *fn = &funcs[f];
        int ord = 0;

        block_start[f][0] = 1;
        for (pc = 0; pc < fn->ncode; pc++) {
            enum opcode op = (enum opcode)fn->code[pc].op;

            if (op == OP_JUMP || op == OP_BRANCH_FALSE) {
                block_start[f][fn->code[pc].a] = 1;
            }
            if (op == OP_JUMP || op == OP_BRANCH_FALSE || op == OP_RETURN || op == OP_HALT) {
                if (pc + 1 < fn->ncode) {
                    block_start[f][pc + 1] = 1;
                }
            }
        }

        for (pc = 0; pc < fn->ncode; pc++) {
            struct block *b = &blocks[nblocks];
            int next;
            int last;

            if (!block_start[f][pc]) {
                continue;
            }
            last = fn->ncode - 1;
            for (next = pc + 1; next < fn->ncode; next++) {
                if (block_start[f][next]) {
                    last = next - 1;
                    break;
                }
            }
            b->func = f;
            b->ord = ord;
            b->start = pc;
            b->end = last;
            b->nsucc = 0;
            block_index[f][pc] = nblocks;
            nblocks++;
            ord++;
        }
    }

    for (f = 0; f < nblocks; f++) {
        struct block *b = &blocks[f];
        enum opcode op = (enum opcode)funcs[b->func].code[b->end].op;

        switch (op) {
        case OP_JUMP:
            b->succ[0] = block_index[b->func][funcs[b->func].code[b->end].a];
            b->nsucc = 1;
            break;
        case OP_BRANCH_FALSE:
            b->succ[0] = block_index[b->func][funcs[b->func].code[b->end].a];
            b->succ[1] = block_index[b->func][b->end + 1];
            b->nsucc = 2;
            break;
        case OP_RETURN:
        case OP_HALT:
            break;
        default:
            b->succ[0] = block_index[b->func][b->end + 1];
            b->nsucc = 1;
            break;
        }
    }
}

static void block_label(int b, char *buf, size_t size)
{
    snprintf(buf, size, "f%d:b%d", blocks[b].func, blocks[b].ord);
}

static void format_value(struct value v, char *buf, size_t size)
{
    if (v.kind == VAL_STR) {
        snprintf(buf, size, "str \"%s\"", v.s);
    } else {
        snprintf(buf, size, "int %ld", v.i);
    }
}

/* ------------------------------------------------------------------------------------------
 * The versions and the instruction list the code generator lowers them to.
 * ---------------------------------------------------------------------------------------- */

enum ir_op {
    IR_GUARD,
    IR_CONST,
    IR_LOAD_LOCAL,
    IR_STORE_LOCAL,
    IR_STORE_GLOBAL,
    IR_ADD_INT,
    IR_CONCAT_INT,
    IR_CONCAT_STR,
    IR_SUB_INT,
    IR_MUL_INT,
    IR_LT_INT,
    IR_JUMP,
    IR_BRANCH_FALSE,
    IR_CALL,
    IR_PRINT,
    IR_RETURN,
    IR_HALT
};

static const char *const ir_names[] = {
    "guard", "load.const", "load.local", "store.local", "store.global", "add.int",
    "concat.int", "concat.str", "sub.int", "mul.int", "lt.int", "jump", "branch.false",
    "call", "print", "return", "halt"
};

struct ir {
    unsigned char op;
    int a;
    int b;
    struct value val;
};

struct guard {
    int local;
    enum val_kind kind;
};

enum assump_kind { AS_TYPE, AS_CONST, AS_METHOD };

struct assump {
    enum assump_kind kind;
    int key;
    struct value val;
};

enum create_reason { CREATED_FIRST, CREATED_SIDE, CREATED_RECOMPILED };

static const char *const reason_names[] = {
    "first reach", "side exit", "recompilation"
};

struct version {
    int id;
    int block;
    int alive;
    enum create_reason reason;
    int nguards;
    struct guard guards[MAX_GUARDS];
    int nexits;
    int exit_count[MAX_GUARDS];
    int nassumps;
    struct assump assumps[MAX_ASSUMPS];
    int nir;
    struct ir ir[MAX_IR];
};

static struct version versions[MAX_VERSIONS];
static int nvers;
static int lost_versions[MAX_BLOCKS];

struct inv_event {
    int version;
    int global;
    struct value assumed;
    struct value stored;
};

static struct inv_event inv_events[MAX_INV_EVENTS];
static int ninv;

static int nside_exits;

/* The reference interpreter and the run of the finished versions have to print different
 * things to stderr, so the mode decides what the run itself emits. */
enum run_mode { MODE_QUIET, MODE_DUMP, MODE_EXEC };

static enum run_mode mode;

static char str_pool[MAX_STRINGS][STRING_SIZE];
static int str_pool_next;

static struct value value_concat(struct value a, struct value b)
{
    char *buf = str_pool[str_pool_next];

    str_pool_next = (str_pool_next + 1) % MAX_STRINGS;
    snprintf(buf, STRING_SIZE, "%s%s", a.s, b.s);
    return value_str(buf);
}

static struct value value_concat_ints(long a, long b)
{
    char *buf = str_pool[str_pool_next];

    str_pool_next = (str_pool_next + 1) % MAX_STRINGS;
    snprintf(buf, STRING_SIZE, "%ld%ld", a, b);
    return value_str(buf);
}

static void emit_ir(struct version *v, enum ir_op op, int a, int b, struct value val)
{
    v->ir[v->nir].op = (unsigned char)op;
    v->ir[v->nir].a = a;
    v->ir[v->nir].b = b;
    v->ir[v->nir].val = val;
    v->nir++;
}

static int local_is_guarded(const struct version *v, int local)
{
    int g;

    for (g = 0; g < v->nguards; g++) {
        if (v->guards[g].local == local) {
            return 1;
        }
    }
    return 0;
}

/* Compile one block with the types its locals have at this entry. The guard list is the
 * entry context: every local the block reads, with the type it holds now. */
static int compile_version(int b, const struct value *locals, enum create_reason reason)
{
    struct version *v = &versions[nvers];
    struct func *fn = &funcs[blocks[b].func];
    enum val_kind vtypes[MAX_LOCALS];
    enum val_kind tstack[STACK_SLOTS];
    int tsp = 0;
    int pc;
    int l;
    char label[16];
    int g;

    memset(v, 0, sizeof *v);
    v->id = nvers + 1;
    v->block = b;
    v->alive = 1;
    v->reason = reason;

    for (pc = blocks[b].start; pc <= blocks[b].end; pc++) {
        if (fn->code[pc].op == OP_LOAD_LOCAL && !local_is_guarded(v, fn->code[pc].a)) {
            v->guards[v->nguards].local = fn->code[pc].a;
            v->guards[v->nguards].kind = locals[fn->code[pc].a].kind;
            v->nguards++;
        }
    }
    for (l = 0; l < fn->nlocals; l++) {
        vtypes[l] = locals[l].kind;
    }
    for (g = 0; g < v->nguards; g++) {
        struct assump *a = &v->assumps[v->nassumps];

        a->kind = AS_TYPE;
        a->key = v->guards[g].local;
        a->val = value_of_kind(v->guards[g].kind);
        v->nassumps++;
        emit_ir(v, IR_GUARD, v->guards[g].local, g + 1, a->val);
    }

    for (pc = blocks[b].start; pc <= blocks[b].end; pc++) {
        struct insn *in = &fn->code[pc];

        switch ((enum opcode)in->op) { // GCOVR_EXCL_BR_LINE: every opcode has a case
        case OP_CONST:
            emit_ir(v, IR_CONST, 0, 0, consts[in->a]);
            tstack[tsp] = consts[in->a].kind;
            tsp++;
            break;
        case OP_LOAD_LOCAL:
            emit_ir(v, IR_LOAD_LOCAL, in->a, 0, value_false());
            tstack[tsp] = vtypes[in->a];
            tsp++;
            break;
        case OP_STORE_LOCAL:
            tsp--;
            vtypes[in->a] = tstack[tsp];
            emit_ir(v, IR_STORE_LOCAL, in->a, 0, value_false());
            break;
        case OP_LOAD_GLOBAL: {
            struct assump *a = &v->assumps[v->nassumps];

            a->kind = AS_CONST;
            a->key = in->a;
            a->val = gvals[in->a];
            v->nassumps++;
            emit_ir(v, IR_CONST, 0, 0, gvals[in->a]);
            tstack[tsp] = gvals[in->a].kind;
            tsp++;
            break;
        }
        case OP_STORE_GLOBAL:
            tsp--;
            emit_ir(v, IR_STORE_GLOBAL, in->a, 0, value_false());
            break;
        case OP_ADD:
            tsp -= 2;
            emit_ir(v, IR_ADD_INT, 0, 0, value_false());
            tstack[tsp] = VAL_INT;
            tsp++;
            break;
        case OP_CONCAT: {
            enum val_kind right = tstack[--tsp];
            enum val_kind left = tstack[--tsp];

            if (left == VAL_INT) {
                emit_ir(v, IR_CONCAT_INT, 0, 0, value_false());
                (void)right;
            } else {
                emit_ir(v, IR_CONCAT_STR, 0, 0, value_false());
            }
            tstack[tsp] = VAL_STR;
            tsp++;
            break;
        }
        case OP_SUB:
            tsp -= 2;
            emit_ir(v, IR_SUB_INT, 0, 0, value_false());
            tstack[tsp] = VAL_INT;
            tsp++;
            break;
        case OP_MUL:
            tsp -= 2;
            emit_ir(v, IR_MUL_INT, 0, 0, value_false());
            tstack[tsp] = VAL_INT;
            tsp++;
            break;
        case OP_LT:
            tsp -= 2;
            emit_ir(v, IR_LT_INT, 0, 0, value_false());
            tstack[tsp] = VAL_FALSE;
            tsp++;
            break;
        case OP_JUMP:
            emit_ir(v, IR_JUMP, block_index[blocks[b].func][in->a], 0, value_false());
            break;
        case OP_BRANCH_FALSE:
            emit_ir(v, IR_BRANCH_FALSE, block_index[blocks[b].func][in->a],
                    block_index[blocks[b].func][pc + 1], value_false());
            break;
        case OP_CALL: {
            struct assump *a = &v->assumps[v->nassumps];

            a->kind = AS_METHOD;
            a->key = in->a;
            a->val = value_str(funcs[in->a].name);
            v->nassumps++;
            tsp -= in->b;
            emit_ir(v, IR_CALL, in->a, in->b, value_false());
            tstack[tsp] = funcs[in->a].ret_kind;
            tsp++;
            break;
        }
        case OP_PRINT:
            tsp--;
            emit_ir(v, IR_PRINT, 0, 0, value_false());
            break;
        case OP_RETURN:
            tsp--;
            emit_ir(v, IR_RETURN, 0, 0, value_false());
            break;
        case OP_HALT:
            emit_ir(v, IR_HALT, 0, 0, value_false());
            break;
        }
    }

    {
        enum opcode last = (enum opcode)fn->code[blocks[b].end].op;

        if (last != OP_JUMP && last != OP_BRANCH_FALSE && last != OP_RETURN && last != OP_HALT) {
            emit_ir(v, IR_JUMP, block_index[blocks[b].func][blocks[b].end + 1], 0,
                    value_false());
        }
    }

    nvers++;
    if (mode == MODE_DUMP) {
        block_label(b, label, sizeof label);
        fprintf(stderr, "  compile v%d for %s (%s)\n", v->id, label, reason_names[reason]);
        fprintf(stderr, "    guards:");
        for (g = 0; g < v->nguards; g++) {
            fprintf(stderr, " local%d=%s", v->guards[g].local,
                    kind_names[v->guards[g].kind]);
        }
        fprintf(stderr, "\n");
    }
    return nvers - 1;
}

/* The first guard this entry fails, or -1 when every guard holds. */
static int version_mismatch(const struct version *v, const struct value *locals)
{
    int g;

    for (g = 0; g < v->nguards; g++) {
        if (locals[v->guards[g].local].kind != v->guards[g].kind) {
            return g;
        }
    }
    return -1;
}

static int enter_block(int b, const struct value *locals)
{
    int any = -1;
    int matched = -1;
    int i;
    int g;
    char label[16];

    for (i = 0; i < nvers; i++) {
        struct version *v = &versions[i];

        if (!v->alive) {
            continue;
        }
        if (v->block != b) {
            continue;
        }
        if (any < 0) {
            any = i;
        }
        if (version_mismatch(v, locals) < 0) {
            matched = i;
            break;
        }
    }

    block_label(b, label, sizeof label);
    if (matched >= 0) {
        if (mode == MODE_DUMP) {
            fprintf(stderr, "entry %s -> v%d (guards hold)\n", label, versions[matched].id);
        }
        return matched;
    }

    if (any >= 0) {
        struct version *v = &versions[any];

        g = version_mismatch(v, locals);
        v->exit_count[g]++;
        nside_exits++;
        if (mode == MODE_DUMP) {
            fprintf(stderr,
                    "entry %s -> v%d guard %d (local%d is %s, expected %s): side exit %d\n",
                    label, v->id, g + 1, v->guards[g].local,
                    kind_names[locals[v->guards[g].local].kind],
                    kind_names[v->guards[g].kind], v->exit_count[g]);
        }
        return compile_version(b, locals, CREATED_SIDE);
    }

    if (mode == MODE_DUMP) {
        fprintf(stderr, "entry %s -> no version (%s)\n", label,
                lost_versions[b] > 0 ? "the old one was dropped" : "the block was never reached");
    }
    return compile_version(b, locals,
                           lost_versions[b] > 0 ? CREATED_RECOMPILED : CREATED_FIRST);
}

/* ------------------------------------------------------------------------------------------
 * Invalidation: dropping every version that assumed a global's value.
 * ---------------------------------------------------------------------------------------- */

static int assumes_constant(const struct version *v, int global)
{
    int i;

    for (i = 0; i < v->nassumps; i++) {
        if (v->assumps[i].kind != AS_CONST) {
            continue;
        }
        if (v->assumps[i].key != global) {
            continue;
        }
        return i;
    }
    return -1;
}

static void store_global(int global, struct value stored)
{
    int i;

    gvals[global] = stored;
    for (i = 0; i < nvers; i++) {
        struct version *v = &versions[i];
        int a = assumes_constant(v, global);

        if (a < 0) {
            continue;
        }
        if (!v->alive) {
            continue;
        }
        v->alive = 0;
        lost_versions[v->block]++;
        inv_events[ninv].version = v->id;
        inv_events[ninv].global = global;
        inv_events[ninv].assumed = v->assumps[a].val;
        inv_events[ninv].stored = stored;
        ninv++;
    }
}

/* ------------------------------------------------------------------------------------------
 * Running the versions (and the reference interpreter that creates them lazily).
 * ---------------------------------------------------------------------------------------- */

struct frame {
    int func;
    int block;
    int version;
    int ipc;
    int sp;
    struct value locals[MAX_LOCALS];
    struct value stack[STACK_SLOTS];
};

static struct frame frames[MAX_FRAMES];
static int nframes;

static void push_value(struct frame *f, struct value v)
{
    f->stack[f->sp] = v;
    f->sp++;
}

static struct value pop_value(struct frame *f)
{
    f->sp--;
    return f->stack[f->sp];
}

static void print_value(struct value v)
{
    if (v.kind == VAL_STR) {
        printf("%s\n", v.s);
        return;
    }
    printf("%ld\n", v.i);
}

static void reset_runtime(void)
{
    int i;

    nvers = 0;
    ninv = 0;
    nside_exits = 0;
    nframes = 0;
    str_pool_next = 0;
    memset(lost_versions, 0, sizeof lost_versions);
    for (i = 0; i < ngdefs; i++) {
        gvals[i] = gdefs[i].initial;
    }
}

static void run_guest(void)
{
    struct frame *f;

    memset(&frames[0], 0, sizeof frames[0]);
    frames[0].func = 0;
    frames[0].block = 0;
    frames[0].version = -1;
    frames[0].ipc = -1;
    nframes = 1;

    while (nframes > 0) {
        struct version *v;
        struct ir *in;

        f = &frames[nframes - 1];
        if (f->ipc < 0) {
            int vi = enter_block(f->block, f->locals);

            f->version = vi;
            f->ipc = 0;
        }
        v = &versions[f->version];
        in = &v->ir[f->ipc];

        switch ((enum ir_op)in->op) { // GCOVR_EXCL_BR_LINE: every IR op has a case
        case IR_GUARD:
            f->ipc++;
            break;
        case IR_CONST:
            push_value(f, in->val);
            f->ipc++;
            break;
        case IR_LOAD_LOCAL:
            push_value(f, f->locals[in->a]);
            f->ipc++;
            break;
        case IR_STORE_LOCAL:
            f->locals[in->a] = pop_value(f);
            f->ipc++;
            break;
        case IR_STORE_GLOBAL: {
            struct value stored = pop_value(f);

            store_global(in->a, stored);
            f->ipc++;
            break;
        }
        case IR_ADD_INT: {
            struct value right = pop_value(f);
            struct value left = pop_value(f);

            push_value(f, value_int(left.i + right.i));
            f->ipc++;
            break;
        }
        case IR_CONCAT_INT: {
            struct value right = pop_value(f);
            struct value left = pop_value(f);

            push_value(f, value_concat_ints(left.i, right.i));
            f->ipc++;
            break;
        }
        case IR_CONCAT_STR: {
            struct value right = pop_value(f);
            struct value left = pop_value(f);

            push_value(f, value_concat(left, right));
            f->ipc++;
            break;
        }
        case IR_SUB_INT: {
            struct value right = pop_value(f);
            struct value left = pop_value(f);

            push_value(f, value_int(left.i - right.i));
            f->ipc++;
            break;
        }
        case IR_MUL_INT: {
            struct value right = pop_value(f);
            struct value left = pop_value(f);

            push_value(f, value_int(left.i * right.i));
            f->ipc++;
            break;
        }
        case IR_LT_INT: {
            struct value right = pop_value(f);
            struct value left = pop_value(f);

            push_value(f, left.i < right.i ? value_int(1) : value_false());
            f->ipc++;
            break;
        }
        case IR_JUMP:
            f->block = in->a;
            f->ipc = -1;
            break;
        case IR_BRANCH_FALSE: {
            struct value cond = pop_value(f);

            f->block = is_falsey(cond) ? in->a : in->b;
            f->ipc = -1;
            break;
        }
        case IR_CALL: {
            int callee = in->a;
            int argc = in->b;
            int i;
            struct frame *nf;

            f->ipc++;
            memset(&frames[nframes], 0, sizeof frames[nframes]);
            nf = &frames[nframes];
            nf->func = callee;
            nf->block = block_index[callee][0];
            nf->version = -1;
            nf->ipc = -1;
            for (i = 0; i < argc; i++) {
                nf->locals[i] = f->stack[f->sp - argc + i];
            }
            f->sp -= argc;
            nframes++;
            break;
        }
        case IR_PRINT: {
            struct value printed = pop_value(f);

            if (mode == MODE_EXEC) {
                print_value(printed);
            }
            f->ipc++;
            break;
        }
        case IR_RETURN: {
            struct value result = pop_value(f);

            nframes--;
            push_value(&frames[nframes - 1], result);
            break;
        }
        case IR_HALT:
            nframes = 0;
            break;
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * The examples. Each one is the bytecode the YARV compiler would have produced for its
 * program.lua, not a parse of it.
 * ---------------------------------------------------------------------------------------- */

static void build_hello(void)
{
    add_const(value_str("Hello, world!"));
    begin_func("main", 0, VAL_FALSE);
    emit(OP_CONST, 0, 0);
    emit(OP_PRINT, 0, 0);
    emit(OP_HALT, 0, 0);
}

static void build_arithmetic(void)
{
    int c2;
    int c3;
    int c4;
    int c6;

    c2 = add_const(value_int(2));
    c3 = add_const(value_int(3));
    c4 = add_const(value_int(4));
    c6 = add_const(value_int(6));
    begin_func("main", 0, VAL_FALSE);
    emit(OP_CONST, c2, 0);
    emit(OP_CONST, c3, 0);
    emit(OP_ADD, 0, 0);
    emit(OP_CONST, c4, 0);
    emit(OP_MUL, 0, 0);
    emit(OP_CONST, c6, 0);
    emit(OP_SUB, 0, 0);
    emit(OP_PRINT, 0, 0);
    emit(OP_HALT, 0, 0);
}

static void build_branch(void)
{
    int c3;
    int c5;

    c3 = add_const(value_int(3));
    c5 = add_const(value_int(5));
    begin_func("main", 2, VAL_FALSE);
    emit(OP_CONST, c3, 0);
    emit(OP_STORE_LOCAL, 0, 0);
    emit(OP_CONST, c5, 0);
    emit(OP_STORE_LOCAL, 1, 0);
    emit(OP_LOAD_LOCAL, 0, 0);
    emit(OP_LOAD_LOCAL, 1, 0);
    emit(OP_LT, 0, 0);
    emit(OP_BRANCH_FALSE, 11, 0);
    emit(OP_LOAD_LOCAL, 1, 0);
    emit(OP_PRINT, 0, 0);
    emit(OP_JUMP, 13, 0);
    emit(OP_LOAD_LOCAL, 0, 0);
    emit(OP_PRINT, 0, 0);
    emit(OP_HALT, 0, 0);
}

static void build_loop(void)
{
    int c0;
    int c1;
    int c11;

    c0 = add_const(value_int(0));
    c1 = add_const(value_int(1));
    c11 = add_const(value_int(11));
    begin_func("main", 2, VAL_FALSE);
    emit(OP_CONST, c0, 0);
    emit(OP_STORE_LOCAL, 0, 0);
    emit(OP_CONST, c1, 0);
    emit(OP_STORE_LOCAL, 1, 0);
    emit(OP_LOAD_LOCAL, 1, 0);
    emit(OP_CONST, c11, 0);
    emit(OP_LT, 0, 0);
    emit(OP_BRANCH_FALSE, 17, 0);
    emit(OP_LOAD_LOCAL, 0, 0);
    emit(OP_LOAD_LOCAL, 1, 0);
    emit(OP_ADD, 0, 0);
    emit(OP_STORE_LOCAL, 0, 0);
    emit(OP_LOAD_LOCAL, 1, 0);
    emit(OP_CONST, c1, 0);
    emit(OP_ADD, 0, 0);
    emit(OP_STORE_LOCAL, 1, 0);
    emit(OP_JUMP, 4, 0);
    emit(OP_LOAD_LOCAL, 0, 0);
    emit(OP_PRINT, 0, 0);
    emit(OP_HALT, 0, 0);
}

static void build_call(void)
{
    int c5;

    c5 = add_const(value_int(5));
    begin_func("main", 0, VAL_FALSE);
    emit(OP_CONST, c5, 0);
    emit(OP_CALL, 1, 1);
    emit(OP_PRINT, 0, 0);
    emit(OP_HALT, 0, 0);

    begin_func("fact", 1, VAL_INT);
    emit(OP_LOAD_LOCAL, 0, 0);
    emit(OP_CONST, add_const(value_int(2)), 0);
    emit(OP_LT, 0, 0);
    emit(OP_BRANCH_FALSE, 6, 0);
    emit(OP_CONST, add_const(value_int(1)), 0);
    emit(OP_RETURN, 0, 0);
    emit(OP_LOAD_LOCAL, 0, 0);
    emit(OP_LOAD_LOCAL, 0, 0);
    emit(OP_CONST, add_const(value_int(1)), 0);
    emit(OP_SUB, 0, 0);
    emit(OP_CALL, 1, 1);
    emit(OP_MUL, 0, 0);
    emit(OP_RETURN, 0, 0);
}

static void build_versions(void)
{
    int c1;
    int c2;
    int c3;

    begin_func("main", 0, VAL_FALSE);
    emit(OP_CONST, add_const(value_str("ab")), 0);
    emit(OP_CALL, 1, 1);
    emit(OP_PRINT, 0, 0);
    emit(OP_CONST, add_const(value_int(2)), 0);
    emit(OP_CALL, 1, 1);
    emit(OP_PRINT, 0, 0);
    c1 = add_const(value_int(1));
    c2 = add_const(value_int(2));
    emit(OP_CONST, c1, 0);
    emit(OP_CONST, c2, 0);
    emit(OP_CALL, 2, 2);
    c3 = add_const(value_int(3));
    emit(OP_CONST, c3, 0);
    emit(OP_CONST, add_const(value_str("x")), 0);
    emit(OP_CALL, 2, 2);
    emit(OP_CONST, add_const(value_str("y")), 0);
    emit(OP_CONST, add_const(value_str("z")), 0);
    emit(OP_CALL, 2, 2);
    emit(OP_CONST, add_const(value_str("done")), 0);
    emit(OP_PRINT, 0, 0);
    emit(OP_HALT, 0, 0);

    begin_func("twice", 1, VAL_STR);
    emit(OP_LOAD_LOCAL, 0, 0);
    emit(OP_LOAD_LOCAL, 0, 0);
    emit(OP_CONCAT, 0, 0);
    emit(OP_RETURN, 0, 0);

    begin_func("pair", 2, VAL_FALSE);
    emit(OP_LOAD_LOCAL, 0, 0);
    emit(OP_PRINT, 0, 0);
    emit(OP_LOAD_LOCAL, 1, 0);
    emit(OP_PRINT, 0, 0);
    emit(OP_CONST, add_const(value_int(0)), 0);
    emit(OP_RETURN, 0, 0);
}

static void build_invalidate(void)
{
    int factor = add_global("factor", value_false());
    int offset = add_global("offset", value_false());
    int cfive;

    begin_func("main", 0, VAL_FALSE);
    emit(OP_CONST, add_const(value_int(2)), 0);
    emit(OP_STORE_GLOBAL, factor, 0);
    emit(OP_CONST, add_const(value_int(1)), 0);
    emit(OP_STORE_GLOBAL, offset, 0);
    cfive = add_const(value_int(5));
    emit(OP_CONST, cfive, 0);
    emit(OP_CALL, 1, 1);
    emit(OP_PRINT, 0, 0);
    emit(OP_CONST, add_const(value_int(7)), 0);
    emit(OP_CALL, 1, 1);
    emit(OP_PRINT, 0, 0);
    emit(OP_CONST, add_const(value_int(3)), 0);
    emit(OP_STORE_GLOBAL, factor, 0);
    emit(OP_CONST, cfive, 0);
    emit(OP_CALL, 1, 1);
    emit(OP_PRINT, 0, 0);
    emit(OP_CONST, add_const(value_int(4)), 0);
    emit(OP_STORE_GLOBAL, factor, 0);
    emit(OP_CONST, cfive, 0);
    emit(OP_CALL, 1, 1);
    emit(OP_PRINT, 0, 0);
    emit(OP_HALT, 0, 0);

    begin_func("scale", 1, VAL_INT);
    emit(OP_LOAD_LOCAL, 0, 0);
    emit(OP_LOAD_GLOBAL, offset, 0);
    emit(OP_LOAD_GLOBAL, factor, 0);
    emit(OP_MUL, 0, 0);
    emit(OP_ADD, 0, 0);
    emit(OP_RETURN, 0, 0);
}

/* ------------------------------------------------------------------------------------------
 * Stages
 * ---------------------------------------------------------------------------------------- */

static void stage_bytecode(void)
{
    int f;
    int b;

    fprintf(stderr, "== stage_bytecode: the guest stack bytecode and its basic blocks ==\n");
    fprintf(stderr, "constants:\n");
    for (f = 0; f < nconsts; f++) {
        char text[STRING_SIZE];

        format_value(consts[f], text, sizeof text);
        fprintf(stderr, "  c%d = %s\n", f, text);
    }
    fprintf(stderr, "globals:\n");
    for (f = 0; f < ngdefs; f++) {
        fprintf(stderr, "  g%d = %s\n", f, gdefs[f].name);
    }
    fprintf(stderr, "functions:\n");
    for (f = 0; f < nfuncs; f++) {
        struct func *fn = &funcs[f];

        fprintf(stderr, "  f%d %s (locals %d)\n", f, fn->name, fn->nlocals);
        for (b = 0; b < fn->ncode; b++) {
            struct insn *in = &fn->code[b];
            char text[STRING_SIZE];
            char target[16];

            switch ((enum opcode)in->op) {
            case OP_CONST:
                format_value(consts[in->a], text, sizeof text);
                fprintf(stderr, "    %04d  const c%d (%s)\n", b, in->a, text);
                break;
            case OP_LOAD_LOCAL:
                fprintf(stderr, "    %04d  load.local %d\n", b, in->a);
                break;
            case OP_STORE_LOCAL:
                fprintf(stderr, "    %04d  store.local %d\n", b, in->a);
                break;
            case OP_LOAD_GLOBAL:
                fprintf(stderr, "    %04d  load.global g%d (%s)\n", b, in->a,
                        gdefs[in->a].name);
                break;
            case OP_STORE_GLOBAL:
                fprintf(stderr, "    %04d  store.global g%d (%s)\n", b, in->a,
                        gdefs[in->a].name);
                break;
            case OP_JUMP:
                block_label(block_index[f][in->a], target, sizeof target);
                fprintf(stderr, "    %04d  jump %s\n", b, target);
                break;
            case OP_BRANCH_FALSE:
                block_label(block_index[f][in->a], target, sizeof target);
                fprintf(stderr, "    %04d  branch.false %s\n", b, target);
                break;
            case OP_CALL:
                fprintf(stderr, "    %04d  call f%d (%s) argc %d\n", b, in->a,
                        funcs[in->a].name, in->b);
                break;
            default:
                fprintf(stderr, "    %04d  %s\n", b, opcode_names[in->op]);
                break;
            }
        }
    }
    fprintf(stderr, "blocks:\n");
    for (b = 0; b < nblocks; b++) {
        char label[16];
        char first[16];
        char second[16];

        block_label(b, label, sizeof label);
        fprintf(stderr, "  %s insns %d..%d", label, blocks[b].start, blocks[b].end);
        if (blocks[b].nsucc == 0) {
            fprintf(stderr, " succ none\n");
        } else {
            block_label(blocks[b].succ[0], first, sizeof first);
            fprintf(stderr, " succ %s", first);
            if (blocks[b].nsucc == 2) {
                block_label(blocks[b].succ[1], second, sizeof second);
                fprintf(stderr, ", %s", second);
            }
            fprintf(stderr, "\n");
        }
    }
}

static void stage_versions(void)
{
    int b;
    int i;
    int g;

    fprintf(stderr, "== stage_versions: lazily compile a version when a block is first reached ==\n");
    reset_runtime();
    mode = MODE_DUMP;
    run_guest();
    mode = MODE_QUIET;

    fprintf(stderr, "version map:\n");
    for (b = 0; b < nblocks; b++) {
        char label[16];

        block_label(b, label, sizeof label);
        fprintf(stderr, "  %s:", label);
        for (i = 0; i < nvers; i++) {
            if (versions[i].block == b) {
                fprintf(stderr, " v%d(%s)", versions[i].id,
                        versions[i].alive ? "alive" : "dropped");
            }
        }
        fprintf(stderr, "\n");
    }
    fprintf(stderr, "guards and side exits:\n");
    for (i = 0; i < nvers; i++) {
        struct version *v = &versions[i];
        char label[16];

        block_label(v->block, label, sizeof label);
        fprintf(stderr, "  v%d %s guards:", v->id, label);
        if (v->nguards == 0) {
            fprintf(stderr, " none");
        }
        for (g = 0; g < v->nguards; g++) {
            fprintf(stderr, " local%d=%s", v->guards[g].local,
                    kind_names[v->guards[g].kind]);
        }
        fprintf(stderr, "\n");
        for (g = 0; g < v->nguards; g++) {
            if (v->exit_count[g] > 0) {
                fprintf(stderr, "    side exit on guard %d: %d taken\n", g + 1,
                        v->exit_count[g]);
            }
        }
    }
}

static void stage_codegen(void)
{
    int i;
    int j;

    fprintf(stderr, "== stage_codegen: every version lowered to guarded instructions ==\n");
    for (i = 0; i < nvers; i++) {
        struct version *v = &versions[i];
        char label[16];

        block_label(v->block, label, sizeof label);
        fprintf(stderr, "v%d %s %s (%s):\n", v->id, label,
                v->alive ? "alive" : "dropped", reason_names[v->reason]);
        for (j = 0; j < v->nir; j++) {
            struct ir *in = &v->ir[j];
            char text[STRING_SIZE];
            char first[16];
            char second[16];

            switch ((enum ir_op)in->op) {
            case IR_GUARD:
                fprintf(stderr, "  guard local%d %s -> exit %d\n", in->a,
                        kind_names[in->val.kind], in->b);
                break;
            case IR_CONST:
                format_value(in->val, text, sizeof text);
                fprintf(stderr, "  load.const %s\n", text);
                break;
            case IR_LOAD_LOCAL:
                fprintf(stderr, "  load.local %d\n", in->a);
                break;
            case IR_STORE_LOCAL:
                fprintf(stderr, "  store.local %d\n", in->a);
                break;
            case IR_STORE_GLOBAL:
                fprintf(stderr, "  store.global g%d (%s)\n", in->a, gdefs[in->a].name);
                break;
            case IR_JUMP:
                block_label(in->a, first, sizeof first);
                fprintf(stderr, "  jump %s\n", first);
                break;
            case IR_BRANCH_FALSE:
                block_label(in->a, first, sizeof first);
                block_label(in->b, second, sizeof second);
                fprintf(stderr, "  branch.false %s, %s\n", first, second);
                break;
            case IR_CALL:
                fprintf(stderr, "  call f%d (%s) argc %d\n", in->a, funcs[in->a].name,
                        in->b);
                break;
            default:
                fprintf(stderr, "  %s\n", ir_names[in->op]);
                break;
            }
        }
    }
}

static void stage_invariants(void)
{
    int i;
    int j;
    int any;

    fprintf(stderr, "== stage_invariants: assumptions, their invalidation and recompilation ==\n");
    fprintf(stderr, "assumption table:\n");
    for (i = 0; i < nvers; i++) {
        struct version *v = &versions[i];

        for (j = 0; j < v->nassumps; j++) {
            struct assump *a = &v->assumps[j];

            switch (a->kind) { // GCOVR_EXCL_BR_LINE: every assumption kind has a case
            case AS_TYPE:
                fprintf(stderr, "  v%d type local%d %s\n", v->id, a->key,
                        kind_names[a->val.kind]);
                break;
            case AS_CONST: {
                char text[STRING_SIZE];

                format_value(a->val, text, sizeof text);
                fprintf(stderr, "  v%d constant g%d (%s) = %s\n", v->id, a->key,
                        gdefs[a->key].name, text);
                break;
            }
            case AS_METHOD:
                fprintf(stderr, "  v%d method call f%d (%s)\n", v->id, a->key, a->val.s);
                break;
            }
        }
    }
    fprintf(stderr, "invalidation:\n");
    if (ninv == 0) {
        fprintf(stderr, "  none\n");
    }
    for (i = 0; i < ninv; i++) {
        char assumed[STRING_SIZE];
        char stored[STRING_SIZE];

        format_value(inv_events[i].assumed, assumed, sizeof assumed);
        format_value(inv_events[i].stored, stored, sizeof stored);
        fprintf(stderr, "  store to g%d (%s) = %s drops v%d (assumed %s)\n",
                inv_events[i].global, gdefs[inv_events[i].global].name, stored,
                inv_events[i].version, assumed);
    }
    fprintf(stderr, "recompilation:\n");
    any = 0;
    for (i = 0; i < nvers; i++) {
        if (versions[i].reason == CREATED_RECOMPILED) {
            char label[16];

            block_label(versions[i].block, label, sizeof label);
            fprintf(stderr, "  %s -> v%d (new version after the invalidation)\n", label,
                    versions[i].id);
            any = 1;
        }
    }
    if (any == 0) {
        fprintf(stderr, "  none\n");
    }
}

static void stage_run(void)
{
    int i;
    int alive = 0;

    fprintf(stderr, "== stage_run: interpret the versions and follow their side exits ==\n");
    reset_runtime();
    mode = MODE_EXEC;
    run_guest();
    mode = MODE_QUIET;
    for (i = 0; i < nvers; i++) {
        if (versions[i].alive) {
            alive++;
        }
    }
    fprintf(stderr, "compiled versions: %d\n", nvers);
    fprintf(stderr, "alive versions: %d\n", alive);
    fprintf(stderr, "dropped versions: %d\n", nvers - alive);
    fprintf(stderr, "side exits: %d\n", nside_exits);
    fprintf(stderr, "invalidations: %d\n", ninv);
}

/* ------------------------------------------------------------------------------------------
 * Examples and main
 * ---------------------------------------------------------------------------------------- */

struct example {
    const char *name;
    void (*build)(void);
};

static const struct example examples[] = {
    { "hello", build_hello },
    { "arithmetic", build_arithmetic },
    { "branch", build_branch },
    { "loop", build_loop },
    { "call", build_call },
    { "versions", build_versions },
    { "invalidate", build_invalidate }
};

static int find_example(const char *name)
{
    int i;

    for (i = 0; i < (int)(sizeof examples / sizeof examples[0]); i++) {
        if (strcmp(examples[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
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

    nfuncs = 0;
    nconsts = 0;
    ngdefs = 0;
    examples[which].build();
    build_blocks();

    stage_bytecode();
    stage_versions();
    stage_codegen();
    stage_invariants();
    stage_run();
    return 0;
}
