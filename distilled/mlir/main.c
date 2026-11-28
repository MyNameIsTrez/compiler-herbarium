/*
 * mlir: dialect conversion, a cut-down version of MLIR's dialect conversion framework.
 *
 * The module is built in generic operation form: typed SSA values, operations that carry
 * regions, and blocks whose incoming values are block arguments instead of PHI nodes. The
 * target dialect has no tensor, so a tensor.map over tensor<4xi32> has to be rewritten by
 * conversion patterns, with a type converter that turns one tensor into four i32 values.
 * One pattern produces an operation that is still illegal, which makes the whole conversion
 * roll back. The resulting module is then interpreted.
 *
 * Usage: ./a.out <example> [code.bin]
 *   Prints the program's output on stdout and the intermediate form after each stage on
 *   stderr. No machine code is produced, so the code.bin argument is accepted and ignored.
 *
 * Stages, in the order of the real pipeline:
 *   stage_ir       build the module and print it in generic operation form
 *   stage_target   the conversion target, the legality of every op, the type converter
 *   stage_convert  apply the conversion patterns, or roll everything back
 *   stage_run      interpret the converted (or rolled back) module
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define P(...) fprintf(stderr, __VA_ARGS__)

#define MAX_VALUES 512
#define MAX_OPS 512
#define MAX_BLOCKS 128
#define MAX_REGIONS 64
#define MAX_ARGS 8
#define MAX_BLOCK_OPS 32
#define MAX_OPERANDS 4
#define MAX_RESULTS 4

/* ------------------------------------------------------------------------------------------
 * The IR: values, operations, blocks and regions.
 *
 * An operation has a name, operands, results, attributes and up to two regions. A region
 * holds blocks and a block holds operations, so the IR is a tree. Blocks carry their
 * incoming values as arguments, as MLIR does instead of PHI nodes.
 * ---------------------------------------------------------------------------------------- */

enum { TY_NONE, TY_I32, TY_I1, TY_TENSOR4 };

static const char *const type_names[] = {"none", "i32", "i1", "tensor<4xi32>"};

struct value {
    int type;
    int def; /* the op that defines the value, or -1 for a block argument */
};

static struct value values[MAX_VALUES];
static int nvalues;

struct op {
    char name[24];
    const char *sym;  /* the symbol of func.func, or the callee of func.call */
    const char *text; /* the string literal passed to the runtime */
    const char *pred; /* the predicate of arith.cmpi */
    int imm;          /* the integer attribute of a constant or an extract */
    int operands[MAX_OPERANDS];
    int noperands;
    int results[MAX_RESULTS];
    int nresults;
    int regions[2];
    int nregions;
    int block; /* the block that holds the op */
    int gone;  /* erased by a conversion pattern */
};

static struct op ops[MAX_OPS];
static int nops;

struct block {
    int args[MAX_ARGS];
    int nargs;
    int ops[MAX_BLOCK_OPS];
    int nops;
};

static struct block blocks[MAX_BLOCKS];
static int nblocks;

struct region {
    int blocks[4];
    int nblocks;
};

static struct region regions[MAX_REGIONS];
static int nregions;

static int cur_block;
static int module;

static int new_value(int ty)
{
    values[nvalues].type = ty;
    values[nvalues].def = -1;
    return nvalues++;
}

static int new_block(void)
{
    blocks[nblocks].nargs = 0;
    blocks[nblocks].nops = 0;
    return nblocks++;
}

static int new_region(void)
{
    const int b = new_block();
    regions[nregions].nblocks = 1;
    regions[nregions].blocks[0] = b;
    return nregions++;
}

static int new_op(const char *name)
{
    struct op *o = &ops[nops];
    memset(o, 0, sizeof *o);
    snprintf(o->name, sizeof o->name, "%s", name);
    return nops++;
}

static int emit(const char *name)
{
    const int id = new_op(name);
    blocks[cur_block].ops[blocks[cur_block].nops++] = id;
    ops[id].block = cur_block;
    return id;
}

static void add_operand(int opid, int v)
{
    struct op *o = &ops[opid];
    o->operands[o->noperands++] = v;
}

static void add_result(int opid, int ty)
{
    struct op *o = &ops[opid];
    const int v = new_value(ty);
    values[v].def = opid;
    o->results[o->nresults] = v;
    o->nresults++;
}

static void add_region(int opid, int r)
{
    struct op *o = &ops[opid];
    o->regions[o->nregions++] = r;
}

static void add_arg(int blk, int ty)
{
    struct block *b = &blocks[blk];
    b->args[b->nargs++] = new_value(ty);
}

static int value_of_result(int opid)
{
    return ops[opid].results[0];
}

/* ------------------------------------------------------------------------------------------
 * Printing, in generic operation form.
 * ---------------------------------------------------------------------------------------- */

static int printed_name[MAX_VALUES];
static int printed_next;

static void assign_names(int opid);

static void assign_block_names(int blkid)
{
    const struct block *b = &blocks[blkid];
    for (int i = 0; i < b->nargs; i++) {
        printed_name[b->args[i]] = printed_next++;
    }
    for (int i = 0; i < b->nops; i++) {
        assign_names(b->ops[i]);
    }
}

static void assign_names(int opid)
{
    const struct op *o = &ops[opid];
    for (int i = 0; i < o->nresults; i++) {
        printed_name[o->results[i]] = printed_next++;
    }
    for (int r = 0; r < o->nregions; r++) {
        const struct region *rg = &regions[o->regions[r]];
        for (int b = 0; b < rg->nblocks; b++) {
            assign_block_names(rg->blocks[b]);
        }
    }
}

static void assign_all_names(void)
{
    printed_next = 0;
    for (int i = 0; i < nvalues; i++) {
        printed_name[i] = -1;
    }
    assign_names(module);
}

static void pval(int v)
{
    P("%%%d", printed_name[v]);
}

static void pindent(int n)
{
    for (int i = 0; i < n; i++) {
        P("  ");
    }
}

static void print_op(int opid, int ind);

static void print_block(int blkid, int ind)
{
    const struct block *b = &blocks[blkid];
    pindent(ind);
    P("^bb%d", blkid);
    if (b->nargs > 0) {
        P("(");
        for (int i = 0; i < b->nargs; i++) {
            P("%s", i ? ", " : "");
            pval(b->args[i]);
            P(": %s", type_names[values[b->args[i]].type]);
        }
        P(")");
    }
    P(":\n");
    for (int i = 0; i < b->nops; i++) {
        print_op(b->ops[i], ind + 1);
    }
}

static void print_attrs(const struct op *o)
{
    const int is_func = strcmp(o->name, "func.func") == 0;
    const int is_call = strcmp(o->name, "func.call") == 0;
    const int is_const = strcmp(o->name, "arith.constant") == 0;
    const int is_cmp = strcmp(o->name, "arith.cmpi") == 0;
    const int is_extract = strcmp(o->name, "tensor.extract") == 0;
    int any = is_func || is_call || is_const || is_cmp || is_extract;
    if (o->text != NULL) {
        any = 1;
    }
    if (!any) {
        return;
    }
    P("{");
    const char *sep = "";
    if (is_func) {
        P("sym_name = \"%s\"", o->sym);
        sep = ", ";
    } else if (is_call) {
        P("callee = \"%s\"", o->sym);
        sep = ", ";
    }
    if (is_const) {
        P("%svalue = %d : i32", sep, o->imm);
        sep = ", ";
    }
    if (is_cmp) {
        P("%spredicate = \"%s\"", sep, o->pred);
        sep = ", ";
    }
    if (is_extract) {
        P("%sindex = %d : i32", sep, o->imm);
        sep = ", ";
    }
    if (o->text != NULL) {
        P("%stext = \"%s\"", sep, o->text);
    }
    P("} ");
}

static void print_op(int opid, int ind)
{
    const struct op *o = &ops[opid];
    pindent(ind);
    if (o->nresults == 1) {
        pval(o->results[0]);
        P(" = ");
    }
    P("\"%s\"(", o->name);
    for (int i = 0; i < o->noperands; i++) {
        pval(o->operands[i]);
        if (i + 1 < o->noperands) {
            P(", ");
        }
    }
    P(") ");
    for (int r = 0; r < o->nregions; r++) {
        const struct region *rg = &regions[o->regions[r]];
        P("({\n");
        for (int b = 0; b < rg->nblocks; b++) {
            print_block(rg->blocks[b], ind + 1);
        }
        pindent(ind);
        P("}) ");
    }
    print_attrs(o);
    P(": (");
    for (int i = 0; i < o->noperands; i++) {
        P("%s%s", i ? ", " : "", type_names[values[o->operands[i]].type]);
    }
    P(") -> (");
    for (int i = 0; i < o->nresults; i++) {
        P("%s%s", i ? ", " : "", type_names[values[o->results[i]].type]);
    }
    P(")\n");
}

static void print_module(const char *title)
{
    P("== %s ==\n", title);
    assign_all_names();
    P("\"builtin.module\"() ({\n");
    const struct region *rg = &regions[ops[module].regions[0]];
    for (int b = 0; b < rg->nblocks; b++) {
        print_block(rg->blocks[b], 1);
    }
    P("}) : () -> ()\n");
}

/* ------------------------------------------------------------------------------------------
 * Building the modules. One builder per example, the way a front end would call the builders
 * of each dialect.
 * ---------------------------------------------------------------------------------------- */

static int module_block;

static int begin_module(void)
{
    memset(ops, 0, sizeof ops);
    memset(blocks, 0, sizeof blocks);
    memset(regions, 0, sizeof regions);
    nvalues = 0;
    nops = 0;
    nblocks = 0;
    nregions = 0;
    printed_next = 0;
    const int m = new_op("builtin.module");
    const int r = new_region();
    add_region(m, r);
    module_block = regions[r].blocks[0];
    cur_block = module_block;
    return m;
}

static void begin_region_of(int opid, int *saved)
{
    const int r = new_region();
    add_region(opid, r);
    *saved = cur_block;
    cur_block = regions[r].blocks[0];
}

static void end_region(int saved)
{
    cur_block = saved;
}

static int begin_func(const char *name, int nargs, const int *argtypes)
{
    const int f = emit("func.func");
    ops[f].sym = name;
    int saved;
    begin_region_of(f, &saved);
    for (int i = 0; i < nargs; i++) {
        add_arg(cur_block, argtypes[i]);
    }
    return f;
}

static int const_int(int v)
{
    const int o = emit("arith.constant");
    ops[o].imm = v;
    add_result(o, TY_I32);
    return value_of_result(o);
}

static int binop(const char *name, int a, int b, int ty)
{
    const int o = emit(name);
    add_operand(o, a);
    add_operand(o, b);
    add_result(o, ty);
    return value_of_result(o);
}

static int cmpi(int a, int b)
{
    const int o = emit("arith.cmpi");
    ops[o].pred = "slt";
    add_operand(o, a);
    add_operand(o, b);
    add_result(o, TY_I1);
    return value_of_result(o);
}

static void call_native(const char *callee, int arg, int has_arg, const char *text)
{
    const int o = emit("func.call");
    ops[o].sym = callee;
    ops[o].text = text;
    if (has_arg) {
        add_operand(o, arg);
        add_result(o, TY_I32);
    }
}

static void emit_return(int v, int has_value)
{
    const int o = emit("func.return");
    if (has_value) {
        add_operand(o, v);
    }
}

static void emit_yield(int v)
{
    const int o = emit("scf.yield");
    add_operand(o, v);
}

/* scf.if with two single-block regions and one value result. */
static int begin_if(int cond)
{
    const int o = emit("scf.if");
    add_operand(o, cond);
    add_result(o, TY_I32);
    return o;
}

/* tensor.map over tensor<4xi32>: one region, one i32 block argument, one yielded i32. */
static int begin_map(int tensor)
{
    const int o = emit("tensor.map");
    add_operand(o, tensor);
    add_result(o, TY_TENSOR4);
    return o;
}

/* The per-element body of tensor.map, cloned once per element by the conversion. */
static int begin_map_body(int mapop, int *saved)
{
    begin_region_of(mapop, saved);
    add_arg(cur_block, TY_I32);
    return blocks[cur_block].args[0];
}

static void build_hello(void)
{
    begin_func("main", 0, NULL);
    call_native("print_str", 0, 0, "Hello, world!");
    emit_return(0, 0);
    cur_block = module_block;
}

static void build_arithmetic(void)
{
    begin_func("main", 0, NULL);
    const int c2 = const_int(2);
    const int c3 = const_int(3);
    const int sum = binop("arith.addi", c2, c3, TY_I32);
    const int c4 = const_int(4);
    const int product = binop("arith.muli", c4, sum, TY_I32);
    const int c6 = const_int(6);
    const int result = binop("arith.subi", product, c6, TY_I32);
    call_native("print_int", result, 1, NULL);
    emit_return(0, 0);
    cur_block = module_block;
}

static void build_branch(void)
{
    begin_func("main", 0, NULL);
    const int a = const_int(3);
    const int b = const_int(5);
    const int cond = cmpi(a, b);
    const int ifop = begin_if(cond);
    int saved;
    begin_region_of(ifop, &saved);
    emit_yield(b);
    end_region(saved);
    begin_region_of(ifop, &saved);
    emit_yield(a);
    end_region(saved);
    call_native("print_int", value_of_result(ifop), 1, NULL);
    emit_return(0, 0);
    cur_block = module_block;
}

static void build_call(void)
{
    const int argtypes[1] = {TY_I32};
    const int fact = begin_func("fact", 1, argtypes);
    const int n = blocks[regions[ops[fact].regions[0]].blocks[0]].args[0];
    const int c2 = const_int(2);
    const int cond = cmpi(n, c2);
    const int ifop = begin_if(cond);
    int saved;
    begin_region_of(ifop, &saved);
    emit_yield(const_int(1));
    end_region(saved);
    begin_region_of(ifop, &saved);
    const int c1 = const_int(1);
    const int sub = binop("arith.subi", n, c1, TY_I32);
    const int call = emit("func.call");
    ops[call].sym = "fact";
    add_operand(call, sub);
    add_result(call, TY_I32);
    const int product = binop("arith.muli", n, value_of_result(call), TY_I32);
    emit_yield(product);
    end_region(saved);
    emit_return(value_of_result(ifop), 1);
    cur_block = module_block;

    begin_func("main", 0, NULL);
    const int five = const_int(5);
    const int topcall = emit("func.call");
    ops[topcall].sym = "fact";
    add_operand(topcall, five);
    add_result(topcall, TY_I32);
    call_native("print_int", value_of_result(topcall), 1, NULL);
    emit_return(0, 0);
    cur_block = module_block;
}

static void build_loop(void)
{
    begin_func("main", 0, NULL);
    const int c0 = const_int(0);
    const int c1 = const_int(1);
    const int c11 = const_int(11);
    const int w = emit("scf.while");
    add_operand(w, c0);
    add_operand(w, c1);
    add_result(w, TY_I32);
    add_result(w, TY_I32);
    int saved;
    begin_region_of(w, &saved);
    add_arg(cur_block, TY_I32);
    add_arg(cur_block, TY_I32);
    const int cond = cmpi(blocks[cur_block].args[1], c11);
    const int cnd = emit("scf.condition");
    add_operand(cnd, cond);
    add_operand(cnd, blocks[cur_block].args[0]);
    add_operand(cnd, blocks[cur_block].args[1]);
    end_region(saved);
    begin_region_of(w, &saved);
    add_arg(cur_block, TY_I32);
    add_arg(cur_block, TY_I32);
    const int sum = binop("arith.addi", blocks[cur_block].args[0], blocks[cur_block].args[1], TY_I32);
    const int next = binop("arith.addi", blocks[cur_block].args[1], c1, TY_I32);
    const int y = emit("scf.yield");
    add_operand(y, sum);
    add_operand(y, next);
    end_region(saved);
    call_native("print_int", ops[w].results[0], 1, NULL);
    emit_return(0, 0);
    cur_block = module_block;
}

/* The per-element step of the unroll example: x + 6, where 6 is written as 2 * 3. */
static void build_unroll(void)
{
    const int argtypes[1] = {TY_TENSOR4};
    const int f = begin_func("main", 1, argtypes);
    const int tensor = blocks[regions[ops[f].regions[0]].blocks[0]].args[0];
    const int c2 = const_int(2);
    const int c3 = const_int(3);
    const int six = binop("arith.muli", c2, c3, TY_I32);
    const int map = begin_map(tensor);
    int saved;
    const int x = begin_map_body(map, &saved);
    const int y = binop("arith.addi", x, six, TY_I32);
    emit_yield(y);
    end_region(saved);
    for (int i = 0; i < 4; i++) {
        const int ex = emit("tensor.extract");
        add_operand(ex, value_of_result(map));
        ops[ex].imm = i;
        add_result(ex, TY_I32);
        call_native("print_int", value_of_result(ex), 1, NULL);
    }
    emit_return(0, 0);
    cur_block = module_block;
}

/* The rollback example: the map body itself contains tensor code, which no pattern covers. */
static void build_rollback(void)
{
    const int argtypes[1] = {TY_TENSOR4};
    const int f = begin_func("main", 1, argtypes);
    const int tensor = blocks[regions[ops[f].regions[0]].blocks[0]].args[0];
    const int map = begin_map(tensor);
    int saved;
    const int x = begin_map_body(map, &saved);
    const int splat = emit("tensor.splat");
    add_operand(splat, x);
    add_result(splat, TY_TENSOR4);
    const int ex = emit("tensor.extract");
    add_operand(ex, value_of_result(splat));
    ops[ex].imm = 0;
    add_result(ex, TY_I32);
    const int c10 = const_int(10);
    const int y = binop("arith.addi", value_of_result(ex), c10, TY_I32);
    emit_yield(y);
    end_region(saved);
    for (int i = 0; i < 4; i++) {
        const int out = emit("tensor.extract");
        add_operand(out, value_of_result(map));
        ops[out].imm = i;
        add_result(out, TY_I32);
        call_native("print_int", value_of_result(out), 1, NULL);
    }
    emit_return(0, 0);
    cur_block = module_block;
}

struct program {
    const char *name;
    void (*build)(void);
};

static const struct program programs[] = {
    {"hello", build_hello},       {"arithmetic", build_arithmetic},
    {"branch", build_branch},     {"call", build_call},
    {"loop", build_loop},         {"unroll", build_unroll},
    {"rollback", build_rollback},
};

static const struct program *find_program(const char *name)
{
    for (int i = 0; i < (int)(sizeof programs / sizeof programs[0]); i++) {
        if (strcmp(programs[i].name, name) == 0) {
            return &programs[i];
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------------------------------
 * stage_ir
 * ---------------------------------------------------------------------------------------- */

static void stage_ir(void)
{
    print_module("stage_ir: the module in generic operation form");
}

/* ------------------------------------------------------------------------------------------
 * stage_target
 *
 * The conversion target says which operations are legal. The dialect that owns the tensor
 * type is not allowed on the target, so its operations are illegal, and an operation of an
 * allowed dialect is only dynamically legal when a type or a constant-fold keeps it from
 * being legal. The type converter maps tensor<4xi32> to four i32 values.
 * ---------------------------------------------------------------------------------------- */

enum { ST_LEGAL, ST_DYNAMIC, ST_ILLEGAL };
static const char *const st_names[] = {"legal", "dynamic", "illegal"};

static int name_is_legal(const char *name)
{
    return strncmp(name, "func.", 5) == 0 || strncmp(name, "arith.", 6) == 0 ||
           strncmp(name, "scf.", 4) == 0 || strcmp(name, "builtin.module") == 0;
}

static int type_needs_conversion(int ty)
{
    return ty == TY_TENSOR4;
}

static int is_constant_value(int v)
{
    const int d = values[v].def;
    return d >= 0 && strcmp(ops[d].name, "arith.constant") == 0;
}

static int op_status(int opid, const char **reason)
{
    const struct op *o = &ops[opid];
    *reason = NULL;
    if (!name_is_legal(o->name)) {
        return ST_ILLEGAL;
    }
    if (strcmp(o->name, "arith.muli") == 0) {
        if (is_constant_value(o->operands[0]) && is_constant_value(o->operands[1])) {
            *reason = "both operands are constants, so it has to be folded";
            return ST_DYNAMIC;
        }
    }
    for (int r = 0; r < o->nregions; r++) {
        const struct region *rg = &regions[o->regions[r]];
        for (int b = 0; b < rg->nblocks; b++) {
            const struct block *blk = &blocks[rg->blocks[b]];
            for (int a = 0; a < blk->nargs; a++) {
                if (type_needs_conversion(values[blk->args[a]].type)) {
                    *reason = "a block argument has an illegal type";
                    return ST_DYNAMIC;
                }
            }
        }
    }
    return ST_LEGAL;
}

static int op_list[MAX_OPS];
static int nop_list;

static void collect(int opid)
{
    op_list[nop_list++] = opid;
    for (int r = 0; r < ops[opid].nregions; r++) {
        const struct region *rg = &regions[ops[opid].regions[r]];
        for (int b = 0; b < rg->nblocks; b++) {
            const struct block *blk = &blocks[rg->blocks[b]];
            for (int i = 0; i < blk->nops; i++) {
                collect(blk->ops[i]);
            }
        }
    }
}

static int collect_module(void)
{
    nop_list = 0;
    collect(module);
    return nop_list;
}

static void stage_target(void)
{
    P("== stage_target: the conversion target ==\n");
    P("legal dialects:    func, arith, scf\n");
    P("illegal operation: tensor.map, tensor.extract, tensor.splat, and every other tensor op\n");
    P("dynamic legality:  a func.func whose region has an illegal block argument,\n");
    P("                   an arith.muli whose two operands are constants\n");
    P("type converter:    i32 -> i32\n");
    P("                   i1  -> i1\n");
    P("                   tensor<4xi32> -> i32, i32, i32, i32 (1:N)\n");
    assign_all_names();
    P("legality of every operation, in preorder:\n");
    const int n = collect_module();
    for (int i = 0; i < n; i++) {
        const int id = op_list[i];
        const char *reason = NULL;
        const int st = op_status(id, &reason);
        P("  %-8s \"%s\"", st_names[st], ops[id].name);
        if (ops[id].sym != NULL) {
            P(" @%s", ops[id].sym);
        }
        if (reason != NULL) {
            P(": %s", reason);
        }
        P("\n");
    }
    P("values the type converter changes:\n");
    int any = 0;
    for (int v = 0; v < nvalues; v++) {
        if (type_needs_conversion(values[v].type)) {
            P("  ");
            pval(v);
            P(": %s -> i32, i32, i32, i32\n", type_names[values[v].type]);
            any = 1;
        }
    }
    if (!any) {
        P("  none\n");
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_convert
 *
 * A conversion pattern is applied to an operation the target does not accept. The rewriter
 * records the replacement values of every value it replaces, so an operand that a later
 * pattern reads is the already converted form. This entry has four patterns: a 1:N signature
 * conversion on func.func, a 1:N map-to-scalars on tensor.map, a 1:N -> 1 element pick on
 * tensor.extract, and an N:1 constant fold on arith.muli. Every rewrite is recorded so that a
 * failure anywhere can undo the whole conversion.
 * ---------------------------------------------------------------------------------------- */

static int vmap[MAX_VALUES][MAX_RESULTS]; /* the values a value was replaced with */
static int vmap_n[MAX_VALUES];
static int rewrites;
static int converted;

struct ir_state {
    struct value values[MAX_VALUES];
    int nvalues;
    struct op ops[MAX_OPS];
    int nops;
    struct block blocks[MAX_BLOCKS];
    int nblocks;
    struct region regions[MAX_REGIONS];
    int nregions;
    int vmap[MAX_VALUES][MAX_RESULTS];
    int vmap_n[MAX_VALUES];
    int rewrites;
};

static struct ir_state saved_state;

static void save_state(void)
{
    memcpy(saved_state.values, values, sizeof values);
    saved_state.nvalues = nvalues;
    memcpy(saved_state.ops, ops, sizeof ops);
    saved_state.nops = nops;
    memcpy(saved_state.blocks, blocks, sizeof blocks);
    saved_state.nblocks = nblocks;
    memcpy(saved_state.regions, regions, sizeof regions);
    saved_state.nregions = nregions;
    memcpy(saved_state.vmap, vmap, sizeof vmap);
    memcpy(saved_state.vmap_n, vmap_n, sizeof vmap_n);
    saved_state.rewrites = rewrites;
}

static void restore_state(void)
{
    memcpy(values, saved_state.values, sizeof values);
    nvalues = saved_state.nvalues;
    memcpy(ops, saved_state.ops, sizeof ops);
    nops = saved_state.nops;
    memcpy(blocks, saved_state.blocks, sizeof blocks);
    nblocks = saved_state.nblocks;
    memcpy(regions, saved_state.regions, sizeof regions);
    nregions = saved_state.nregions;
    memcpy(vmap, saved_state.vmap, sizeof vmap);
    memcpy(vmap_n, saved_state.vmap_n, sizeof vmap_n);
    rewrites = saved_state.rewrites;
}

static void praw(int v)
{
    P("v%d", v);
}

static int index_of(int blkid, int opid)
{
    int i = 0;
    while (blocks[blkid].ops[i] != opid) {
        i++;
    }
    return i;
}

static void insert_op_at(int blkid, int pos, int opid)
{
    struct block *b = &blocks[blkid];
    for (int i = b->nops; i > pos; i--) {
        b->ops[i] = b->ops[i - 1];
    }
    b->ops[pos] = opid;
    b->nops++;
    ops[opid].block = blkid;
}

static void erase_op(int opid)
{
    const int b = ops[opid].block;
    const int pos = index_of(b, opid);
    struct block *blk = &blocks[b];
    for (int i = pos; i + 1 < blk->nops; i++) {
        blk->ops[i] = blk->ops[i + 1];
    }
    blk->nops--;
    ops[opid].gone = 1;
}

/* Every tensor value in this entry is mapped to exactly four i32 values. */
static void lookup4(int v, int out[4])
{
    for (int k = 0; k < 4; k++) {
        out[k] = vmap[v][k];
    }
}

static void report_uses(int v)
{
    for (int i = 0; i < nops; i++) {
        for (int k = 0; k < ops[i].noperands; k++) {
            if (ops[i].operands[k] == v) {
                P("      remap use in \"%s\" operand #%d\n", ops[i].name, k);
            }
        }
    }
}

/* 1:N. The entry block of a func.func that takes a tensor gets four i32 arguments. */
static void pat_signature(int opid)
{
    const int r = ops[opid].regions[0];
    const int oldb = regions[r].blocks[0];
    const int oldarg = blocks[oldb].args[0];
    rewrites++;
    P("  * pattern func-signature-conversion on \"func.func\" @%s\n", ops[opid].sym);
    const int nb = new_block();
    for (int k = 0; k < 4; k++) {
        add_arg(nb, TY_I32);
    }
    blocks[nb].nops = blocks[oldb].nops;
    for (int i = 0; i < blocks[oldb].nops; i++) {
        blocks[nb].ops[i] = blocks[oldb].ops[i];
        ops[blocks[oldb].ops[i]].block = nb;
    }
    regions[r].blocks[0] = nb;
    for (int k = 0; k < 4; k++) {
        vmap[oldarg][k] = blocks[nb].args[k];
    }
    vmap_n[oldarg] = 4;
    P("      signature ^bb%d(", oldb);
    praw(oldarg);
    P(": tensor<4xi32>) -> ^bb%d(", nb);
    for (int k = 0; k < 4; k++) {
        P("%s", k ? ", " : "");
        praw(blocks[nb].args[k]);
    }
    P(": i32)\n");
    P("      remap ");
    praw(oldarg);
    P(" -> ");
    for (int k = 0; k < 4; k++) {
        P("%s", k ? ", " : "");
        praw(blocks[nb].args[k]);
    }
    P("\n");
    report_uses(oldarg);
}

/* N:1. arith.muli of two constants becomes one arith.constant. */
static void pat_fold_mul(int opid)
{
    const int a = ops[opid].operands[0];
    const int b = ops[opid].operands[1];
    const int va = ops[values[a].def].imm;
    const int vb = ops[values[b].def].imm;
    const int product = va * vb;
    rewrites++;
    P("  * pattern mul-of-constants on \"arith.muli\": two operands, one result\n");
    P("      fold %d * %d = %d\n", va, vb, product);
    const int blk = ops[opid].block;
    const int pos = index_of(blk, opid);
    const int c = new_op("arith.constant");
    ops[c].imm = product;
    add_result(c, TY_I32);
    insert_op_at(blk, pos, c);
    vmap[value_of_result(opid)][0] = value_of_result(c);
    vmap_n[value_of_result(opid)] = 1;
    P("      replace ");
    praw(value_of_result(opid));
    P(" with ");
    praw(value_of_result(c));
    P("\n");
    erase_op(opid);
}

static void clone_op_into(int old, int destblk, int pos, int local[MAX_VALUES])
{
    char name[24];
    memcpy(name, ops[old].name, sizeof name);
    const int nid = new_op(name);
    struct op *n = &ops[nid];
    n->sym = ops[old].sym;
    n->text = ops[old].text;
    n->pred = ops[old].pred;
    n->imm = ops[old].imm;
    for (int i = 0; i < ops[old].noperands; i++) {
        const int v = ops[old].operands[i];
        add_operand(nid, local[v] >= 0 ? local[v] : v);
    }
    for (int r = 0; r < ops[old].nresults; r++) {
        add_result(nid, values[ops[old].results[r]].type);
        local[ops[old].results[r]] = value_of_result(nid);
    }
    insert_op_at(destblk, pos, nid);
}

/* 1:N. tensor.map is replaced by four scalar clones of its body, one per element. */
static void pat_map_to_scalars(int opid)
{
    int src[4];
    lookup4(ops[opid].operands[0], src);
    rewrites++;
    P("  * pattern map-to-scalars on \"tensor.map\": one op and one value become four\n");
    const int blk = ops[opid].block;
    int pos = index_of(blk, opid);
    const int body = regions[ops[opid].regions[0]].blocks[0];
    const int arg = blocks[body].args[0];
    const int yielder = blocks[body].ops[blocks[body].nops - 1];
    const int root = ops[yielder].operands[0];
    int result[4];
    for (int k = 0; k < 4; k++) {
        int local[MAX_VALUES];
        for (int i = 0; i < MAX_VALUES; i++) {
            local[i] = -1;
        }
        local[arg] = src[k];
        for (int i = 0; i + 1 < blocks[body].nops; i++) {
            clone_op_into(blocks[body].ops[i], blk, pos, local);
            pos++;
        }
        result[k] = local[root];
        P("      element %d: body arg ", k);
        praw(arg);
        P(" -> ");
        praw(src[k]);
        P(", yields ");
        praw(result[k]);
        P("\n");
    }
    for (int k = 0; k < 4; k++) {
        vmap[value_of_result(opid)][k] = result[k];
    }
    vmap_n[value_of_result(opid)] = 4;
    P("      replace ");
    praw(value_of_result(opid));
    P(" with ");
    for (int k = 0; k < 4; k++) {
        P("%s", k ? ", " : "");
        praw(result[k]);
    }
    P("\n");
    for (int i = 0; i < blocks[body].nops; i++) {
        ops[blocks[body].ops[i]].gone = 1;
    }
    erase_op(opid);
}

/* 1:N -> 1. tensor.extract picks one of the four values of the tensor's mapping. */
static void pat_extract(int opid)
{
    int src[4];
    lookup4(ops[opid].operands[0], src);
    const int index = ops[opid].imm;
    rewrites++;
    P("  * pattern extract-element on \"tensor.extract\": picks value %d of the 1:N mapping\n",
      index);
    P("      replace ");
    praw(value_of_result(opid));
    P(" with ");
    praw(src[index]);
    P("\n");
    vmap[value_of_result(opid)][0] = src[index];
    vmap_n[value_of_result(opid)] = 1;
    erase_op(opid);
}

static int apply_pattern(int opid)
{
    const char *name = ops[opid].name;
    if (strcmp(name, "func.func") == 0) {
        pat_signature(opid);
        return 1;
    }
    if (strcmp(name, "arith.muli") == 0) {
        pat_fold_mul(opid);
        return 1;
    }
    if (strcmp(name, "tensor.map") == 0) {
        pat_map_to_scalars(opid);
        return 1;
    }
    if (strcmp(name, "tensor.extract") == 0) {
        pat_extract(opid);
        return 1;
    }
    P("error: failed to legalize operation '%s' that was explicitly marked illegal\n", name);
    return 0;
}

static int legalize_all(void)
{
    for (;;) {
        const int n = collect_module();
        int changed = 0;
        for (int i = 0; i < n; i++) {
            const int id = op_list[i];
            if (ops[id].gone) {
                continue;
            }
            const char *reason = NULL;
            if (op_status(id, &reason) == ST_LEGAL) {
                continue;
            }
            if (!apply_pattern(id)) {
                return 0;
            }
            changed = 1;
        }
        if (!changed) {
            return 1;
        }
    }
}

static void commit_value_map(void)
{
    for (int i = 0; i < nops; i++) {
        if (ops[i].gone) {
            continue;
        }
        for (int k = 0; k < ops[i].noperands; k++) {
            const int v = ops[i].operands[k];
            if (vmap_n[v] == 1) {
                ops[i].operands[k] = vmap[v][0];
            }
        }
    }
}

static void stage_convert(void)
{
    P("== stage_convert: applying the conversion patterns ==\n");
    save_state();
    rewrites = 0;
    if (legalize_all()) {
        commit_value_map();
        P("conversion succeeded, %d pattern applications\n", rewrites);
        print_module("stage_convert: every operation is legal on the target");
        converted = 1;
    } else {
        const int undone = rewrites;
        restore_state();
        P("rollback: %d pattern applications were undone, the module is unchanged\n",
          undone);
        print_module("stage_convert: the module was rolled back");
        converted = 0;
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_run
 *
 * The module is executed directly: no machine code is generated. A scalar is a long, and the
 * four i32 values that a tensor<4xi32> became are four longs that keep their element order.
 * ---------------------------------------------------------------------------------------- */

static long scalar[MAX_VALUES];
static long tensor_val[MAX_VALUES][4];
static long yielded[2];
static int cond_flag;
static int ret_value;
static int has_ret;

static void exec_block(int blkid);
static long call_user(const char *name, long arg);

static int find_func(const char *name)
{
    int i = 0;
    while (strcmp(ops[i].name, "func.func") != 0 || strcmp(ops[i].sym, name) != 0) {
        i++;
    }
    return i;
}

static void exec_block_args(int blk, const long *args, int nargs)
{
    for (int i = 0; i < nargs; i++) {
        scalar[blocks[blk].args[i]] = args[i];
    }
    exec_block(blk);
}

static void get_tensor(int v, long out[4])
{
    for (int k = 0; k < 4; k++) {
        out[k] = tensor_val[v][k];
    }
}

static void set_tensor_result(int v, const long in[4])
{
    for (int k = 0; k < 4; k++) {
        tensor_val[v][k] = in[k];
    }
}

static void exec_op(int opid)
{
    const struct op *o = &ops[opid];
    const char *n = o->name;
    if (strcmp(n, "arith.constant") == 0) {
        scalar[o->results[0]] = o->imm;
    } else if (strcmp(n, "arith.addi") == 0) {
        scalar[o->results[0]] = scalar[o->operands[0]] + scalar[o->operands[1]];
    } else if (strcmp(n, "arith.subi") == 0) {
        scalar[o->results[0]] = scalar[o->operands[0]] - scalar[o->operands[1]];
    } else if (strcmp(n, "arith.muli") == 0) {
        scalar[o->results[0]] = scalar[o->operands[0]] * scalar[o->operands[1]];
    } else if (strcmp(n, "arith.cmpi") == 0) {
        scalar[o->results[0]] = scalar[o->operands[0]] < scalar[o->operands[1]];
    } else if (strcmp(n, "scf.if") == 0) {
        const int chosen = scalar[o->operands[0]] != 0 ? 0 : 1;
        exec_block(regions[o->regions[chosen]].blocks[0]);
        scalar[o->results[0]] = yielded[0];
    } else if (strcmp(n, "scf.yield") == 0) {
        for (int i = 0; i < o->noperands; i++) {
            yielded[i] = scalar[o->operands[i]];
        }
    } else if (strcmp(n, "scf.condition") == 0) {
        cond_flag = scalar[o->operands[0]] != 0;
        for (int i = 0; i < o->noperands - 1; i++) {
            yielded[i] = scalar[o->operands[i + 1]];
        }
    } else if (strcmp(n, "scf.while") == 0) {
        long state[2];
        for (int i = 0; i < o->noperands; i++) {
            state[i] = scalar[o->operands[i]];
        }
        for (;;) {
            exec_block_args(regions[o->regions[0]].blocks[0], state, o->noperands);
            if (!cond_flag) {
                break;
            }
            for (int i = 0; i < o->noperands; i++) {
                state[i] = yielded[i];
            }
            exec_block_args(regions[o->regions[1]].blocks[0], state, o->noperands);
            for (int i = 0; i < o->noperands; i++) {
                state[i] = yielded[i];
            }
        }
        for (int i = 0; i < o->nresults; i++) {
            scalar[o->results[i]] = state[i];
        }
    } else if (strcmp(n, "tensor.splat") == 0) {
        for (int k = 0; k < 4; k++) {
            tensor_val[o->results[0]][k] = scalar[o->operands[0]];
        }
    } else if (strcmp(n, "tensor.extract") == 0) {
        long t[4];
        get_tensor(o->operands[0], t);
        scalar[o->results[0]] = t[o->imm];
    } else if (strcmp(n, "tensor.map") == 0) {
        long in[4];
        long out[4];
        get_tensor(o->operands[0], in);
        for (int k = 0; k < 4; k++) {
            exec_block_args(regions[o->regions[0]].blocks[0], &in[k], 1);
            out[k] = yielded[0];
        }
        set_tensor_result(o->results[0], out);
        P("  \"tensor.map\" applied to 4 elements\n");
    } else if (strcmp(n, "func.return") == 0) {
        ret_value = o->noperands == 1 ? (int)scalar[o->operands[0]] : 0;
        has_ret = 1;
    } else {
        /* func.call */
        if (strcmp(o->sym, "print_str") == 0) {
            P("  \"func.call\" @print_str(\"%s\")\n", o->text);
            printf("%s\n", o->text);
        } else if (strcmp(o->sym, "print_int") == 0) {
            const long x = scalar[o->operands[0]];
            P("  \"func.call\" @print_int(%ld)\n", x);
            printf("%ld\n", x);
        } else {
            const long arg = scalar[o->operands[0]];
            const long r = call_user(o->sym, arg);
            scalar[o->results[0]] = r;
            P("  \"func.call\" @%s -> %ld\n", o->sym, r);
        }
    }
}

static void exec_block(int blkid)
{
    const struct block *b = &blocks[blkid];
    for (int i = 0; i < b->nops; i++) {
        exec_op(b->ops[i]);
        if (has_ret) {
            break;
        }
    }
}

static long call_user(const char *name, long arg)
{
    const int f = find_func(name);
    const int blk = regions[ops[f].regions[0]].blocks[0];
    const int av = blocks[blk].args[0];
    const long saved_arg = scalar[av];
    const int saved_has = has_ret;
    const int saved_ret = ret_value;
    scalar[av] = arg;
    has_ret = 0;
    exec_block(blk);
    const long r = ret_value;
    scalar[av] = saved_arg;
    has_ret = saved_has;
    ret_value = saved_ret;
    return r;
}

static void run_func(const char *name)
{
    const int f = find_func(name);
    const int blk = regions[ops[f].regions[0]].blocks[0];
    const int nargs = blocks[blk].nargs;
    if (nargs == 1) {
        /* the tensor<4xi32> argument before the signature conversion */
        const int av = blocks[blk].args[0];
        for (int k = 0; k < 4; k++) {
            tensor_val[av][k] = k + 1;
        }
    } else if (nargs > 1) {
        /* the four i32 arguments the signature conversion produced */
        for (int i = 0; i < nargs; i++) {
            scalar[blocks[blk].args[i]] = i + 1;
        }
    }
    exec_block(blk);
}

static void stage_run(void)
{
    P("== stage_run: interpreting the %s module, no machine code ==\n",
      converted ? "converted" : "rolled back");
    has_ret = 0;
    run_func("main");
}

int main(int argc, char **argv)
{
    const struct program *program = NULL;
    if (argc < 2 || (program = find_program(argv[1])) == NULL) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }
    module = begin_module();
    program->build();
    stage_ir();
    stage_target();
    stage_convert();
    stage_run();
    return 0;
}
