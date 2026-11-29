/*
 * cranelift: a cut-down version of the acyclic e-graph (aegraph) middle end of Cranelift.
 *
 * The pass starts from a CFG of CLIF blocks. It removes every pure instruction from the
 * layout, so only the side-effecting skeleton (branches, loads, stores, calls and returns)
 * remains. The pure values become an e-graph: a pure enode is deduplicated by a scoped GVN
 * map that follows the dominator tree, and a table of directional rewrite rules adds other
 * representations of the same value as union nodes. Extraction then picks the cheapest
 * representation of each e-class by a cost, and elaboration places those nodes back into the
 * layout, in the latest block where all of their arguments are available. A tree-walking
 * interpreter runs the result, because emitting x86-64 would repeat distilled/clang and
 * distilled/sea-of-nodes and the aegraph is the point of this entry.
 *
 * Usage: ./a.out <example>
 *   Prints the program's output on stdout and the intermediate form after each stage on
 *   stderr. No machine code is produced, so there is no code.bin.
 *
 * Stages, in the order of the real pipeline (EgraphPass::run):
 *   stage_clif        the hand-written typed function, blocks with parameters, pure and
 *                     effectful instructions
 *   stage_egraph      pure nodes leave the layout and enter the e-graph: scoped GVN over the
 *                     dominator tree, directional rules and union nodes
 *   stage_extract     cost-based extraction: one representative per e-class
 *   stage_elaborate   chosen pure nodes are placed back under their dominators, unused ones
 *                     are dropped
 *   stage_run         the elaborated function is interpreted
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define P(...) fprintf(stderr, __VA_ARGS__)

#define MAX_FUNS 4
#define MAX_BLOCKS 16
#define MAX_BSTMT 128
#define MAX_INSTS 512
#define MAX_VALS 1024
#define MAX_PARAMS 4
#define MAX_BARGS 4
#define MAX_DEPTH 64
#define MAX_RULES 12
#define MAX_GVN_LEVELS 32
#define NATIVE_PRINT_INT (-1)
#define NATIVE_PRINT_STR (-2)

/* ------------------------------------------------------------------------------------------
 * The IR: a small typed CLIF with one result per instruction.
 *
 * A value is a block parameter, the result of an instruction, or a union node. Union nodes
 * exist only while the e-graph does; stage_elaborate leaves none behind.
 * ---------------------------------------------------------------------------------------- */

enum { TY_I64, TY_I8 };

enum {
    OP_ICONST,
    OP_IADD,
    OP_ISUB,
    OP_IMUL,
    OP_ISHL,
    OP_ICMP,
    OP_STACK_ADDR,
    OP_LOAD,
    OP_STORE,
    OP_CALL,
    OP_JUMP,
    OP_BRIF,
    OP_RET
};

enum { CC_EQ, CC_SLT, CC_LT, CC_LE };

enum { V_PARAM, V_RESULT, V_UNION };

struct inst {
    int op;
    int ty;
    int a;
    int b;
    int res; /* value defined by this instruction, or -1 */
    long long imm;
    int callee;
    int safe_load; /* a load with readonly, notrap and can_move memflags: pure for the e-graph */
    int target;
    int target2;
    int bargs[MAX_BARGS];
    int nbargs;
    int bargs2[MAX_BARGS];
    int nbargs2;
};

struct block {
    int params[MAX_PARAMS];
    int nparams;
    int stmts[MAX_BSTMT]; /* layout: instructions and the terminator, in order */
    int nstmts;
};

struct val {
    int kind;
    int ty;
    int blk;
    int idx;
    int a;
    int b;
};

#define MAX_ITEM (MAX_BSTMT + MAX_VALS)

struct func {
    const char *name;
    int entry;
    int nblocks;
    struct block blocks[MAX_BLOCKS];
    int ninsts;
    struct inst insts[MAX_INSTS];
    int nvals;
    struct val vals[MAX_VALS];
    /* Elaborated layout: pure value v is encoded as v + 1, a skeleton instruction as
     * -(id + 1), so one array holds the interleaved order of a block. */
    int eitem[MAX_BLOCKS][MAX_ITEM];
    int neitem[MAX_BLOCKS];
};

static struct func funcs[MAX_FUNS];
static int nfuncs;
static struct func *cf;
static int cblk;

/* ------------------------------------------------------------------------------------------
 * The builder. Each example is hardcoded as the sequence of builder calls that a front end
 * would make, which stands in for the lexer and the parser.
 * ---------------------------------------------------------------------------------------- */

static const char *const ty_names[] = {"i64", "i8"};
static const char *const cc_names[] = {"eq", "slt", "lt", "le"};

static int entry_func;

static int fn_begin(const char *name)
{
    const int index = nfuncs++;
    cf = &funcs[index];
    memset(cf, 0, sizeof *cf);
    cf->name = name;
    cf->nblocks = 1;
    cblk = 0;
    if (strcmp(name, "main") == 0) {
        entry_func = index;
    }
    return index;
}

static void blk_begin(void)
{
    cblk = cf->nblocks++;
    cf->blocks[cblk].nparams = 0;
    cf->blocks[cblk].nstmts = 0;
}

static int blk_param(int ty)
{
    struct block *b = &cf->blocks[cblk];
    struct val *v = &cf->vals[cf->nvals];
    v->kind = V_PARAM;
    v->ty = ty;
    v->blk = cblk;
    v->idx = b->nparams;
    b->params[b->nparams++] = cf->nvals;
    return cf->nvals++;
}

static int new_val(int kind, int ty, int blk, int idx)
{
    struct val *v = &cf->vals[cf->nvals];
    v->kind = kind;
    v->ty = ty;
    v->blk = blk;
    v->idx = idx;
    v->a = -1;
    v->b = -1;
    return cf->nvals++;
}

/* Build one instruction. A pure instruction defines a value; a skeleton instruction does
 * not, except for a call, whose result is an i64. */
static int mk(int op, int ty, int a, int b)
{
    struct inst *in = &cf->insts[cf->ninsts];
    memset(in, 0, sizeof *in);
    in->op = op;
    in->ty = ty;
    in->a = a;
    in->b = b;
    in->callee = 0;
    in->imm = 0;
    in->safe_load = 0;
    in->target = -1;
    in->target2 = -1;
    in->nbargs = 0;
    in->nbargs2 = 0;
    return cf->ninsts++;
}

/* Record an instruction in the current block's layout, with its result value if any. */
static int emit(int inst, int has_result)
{
    struct block *b = &cf->blocks[cblk];
    b->stmts[b->nstmts++] = inst;
    if (!has_result) {
        cf->insts[inst].res = -1;
        return -1;
    }
    cf->insts[inst].res = new_val(V_RESULT, cf->insts[inst].ty, cblk, inst);
    return cf->insts[inst].res;
}

static int iconst(long long value)
{
    const int inst = mk(OP_ICONST, TY_I64, -1, -1);
    cf->insts[inst].imm = value;
    return emit(inst, 1);
}

static int binop(int op, int a, int b)
{
    return emit(mk(op, TY_I64, a, b), 1);
}

static int icmp(int cc, int a, int b)
{
    const int inst = mk(OP_ICMP, TY_I8, a, b);
    cf->insts[inst].imm = cc;
    return emit(inst, 1);
}

static int stack_addr(void)
{
    return emit(mk(OP_STACK_ADDR, TY_I64, -1, -1), 1);
}

static void store(int addr, int value)
{
    emit(mk(OP_STORE, TY_I64, addr, value), 0);
}

static int load(int addr, int safe)
{
    const int inst = mk(OP_LOAD, TY_I64, addr, -1);
    cf->insts[inst].safe_load = safe;
    return emit(inst, 1);
}

static int call_fn(int callee, int a)
{
    const int inst = mk(OP_CALL, TY_I64, a, -1);
    cf->insts[inst].callee = callee;
    return emit(inst, 1);
}

static void print_int(int v)
{
    const int inst = mk(OP_CALL, TY_I64, v, -1);
    cf->insts[inst].callee = NATIVE_PRINT_INT;
    emit(inst, 0);
}

static void print_str(int str)
{
    const int inst = mk(OP_CALL, TY_I64, -1, -1);
    cf->insts[inst].callee = NATIVE_PRINT_STR;
    cf->insts[inst].imm = str;
    emit(inst, 0);
}

static void jump(int target, int arg)
{
    struct inst *in = &cf->insts[mk(OP_JUMP, TY_I64, -1, -1)];
    in->target = target;
    in->bargs[in->nbargs++] = arg;
    emit(cf->ninsts - 1, 0);
}

static void brif(int cond, int then_blk, int else_blk)
{
    struct inst *in = &cf->insts[mk(OP_BRIF, TY_I64, cond, -1)];
    in->target = then_blk;
    in->target2 = else_blk;
    emit(cf->ninsts - 1, 0);
}

/* Add another argument to the terminator that was emitted last, for blocks with several
 * parameters. */
static void term_arg(int v)
{
    const struct block *b = &cf->blocks[cblk];
    struct inst *in = &cf->insts[b->stmts[b->nstmts - 1]];
    in->bargs[in->nbargs++] = v;
}

static void term_arg2(int v)
{
    const struct block *b = &cf->blocks[cblk];
    struct inst *in = &cf->insts[b->stmts[b->nstmts - 1]];
    in->bargs2[in->nbargs2++] = v;
}

static void ret(int v)
{
    const int inst = mk(OP_RET, TY_I64, v, -1);
    emit(inst, 0);
}

/* ------------------------------------------------------------------------------------------
 * Printing the IR.
 * ---------------------------------------------------------------------------------------- */

static void print_val(int v)
{
    P("v%d", v);
}

static void print_args(const int *args, int n)
{
    P("(");
    for (int i = 0; i < n; i++) {
        if (i > 0) {
            P(", ");
        }
        print_val(args[i]);
    }
    P(")");
}

static void print_inst(const struct func *f, int id)
{
    const struct inst *in = &f->insts[id];
    switch (in->op) {
    case OP_ICONST:
        P("iconst.i64 %lld\n", in->imm);
        break;
    case OP_IADD:
    case OP_ISUB:
    case OP_IMUL:
    case OP_ISHL: {
        static const char *const names[] = {"iadd", "isub", "imul", "ishl"};
        P("%s.i64 ", names[in->op - OP_IADD]);
        print_val(in->a);
        P(", ");
        print_val(in->b);
        P("\n");
        break;
    }
    case OP_ICMP:
        P("icmp.%s ", cc_names[in->imm]);
        print_val(in->a);
        P(", ");
        print_val(in->b);
        P("\n");
        break;
    case OP_STACK_ADDR:
        P("stack_addr.i64 ss0\n");
        break;
    case OP_LOAD:
        P("load.%s", ty_names[in->ty]);
        P(" ");
        print_val(in->a);
        P("%s", in->safe_load ? "   ; readonly, notrap, can_move\n" : "\n");
        break;
    case OP_STORE:
        P("store ");
        print_val(in->b);
        P(", ");
        print_val(in->a);
        P("\n");
        break;
    case OP_CALL:
        if (in->callee == NATIVE_PRINT_INT) {
            P("call @print_int(");
            print_val(in->a);
            P(")\n");
        } else if (in->callee == NATIVE_PRINT_STR) {
            P("call @print_str(str%d)\n", (int)in->imm);
        } else {
            P("call @%s(", funcs[in->callee].name);
            print_val(in->a);
            P(")\n");
        }
        break;
    case OP_JUMP:
        P("jump block%d", in->target);
        print_args(in->bargs, in->nbargs);
        P("\n");
        break;
    case OP_BRIF:
        P("brif ");
        print_val(in->a);
        P(", block%d", in->target);
        print_args(in->bargs, in->nbargs);
        P(", block%d", in->target2);
        print_args(in->bargs2, in->nbargs2);
        P("\n");
        break;
    default:
        P("return ");
        print_val(in->a);
        P("\n");
        break;
    }
}

/* Print the layout of a function: the block parameters, then the instructions of each block
 * in order. */
static void print_function(const struct func *f)
{
    P("function %%%s() -> i64 {\n", f->name);
    for (int bi = 0; bi < f->nblocks; bi++) {
        const struct block *b = &f->blocks[bi];
        P("block%d", bi);
        for (int i = 0; i < b->nparams; i++) {
            P("%s", i == 0 ? "(" : ", ");
            print_val(b->params[i]);
            P(": %s", ty_names[f->vals[b->params[i]].ty]);
        }
        P("%s:\n", b->nparams > 0 ? ")" : "");
        for (int i = 0; i < b->nstmts; i++) {
            const int id = b->stmts[i];
            P("  ");
            if (f->insts[id].res >= 0) {
                print_val(f->insts[id].res);
                P(" = ");
            }
            print_inst(f, id);
        }
    }
    P("}\n");
}

/* ------------------------------------------------------------------------------------------
 * stage_clif
 * ---------------------------------------------------------------------------------------- */

static void stage_clif(void)
{
    P("== stage_clif: hand-written typed CLIF, before any pass ==\n");
    for (int fi = 0; fi < nfuncs; fi++) {
        print_function(&funcs[fi]);
    }
}

/* ------------------------------------------------------------------------------------------
 * The examples, hardcoded in the form a CLIF front end would produce.
 * ---------------------------------------------------------------------------------------- */

static void build_hello(void)
{
    fn_begin("main");
    print_str(0);
    ret(iconst(0));
}

static void build_arithmetic(void)
{
    fn_begin("main");
    const int v2 = iconst(2);
    const int v3 = iconst(3);
    const int sum = binop(OP_IADD, v2, v3);
    const int v4 = iconst(4);
    const int prod = binop(OP_IMUL, sum, v4);
    const int v6 = iconst(6);
    const int diff = binop(OP_ISUB, prod, v6);
    print_int(diff);
    ret(iconst(0));
}

static void build_branch(void)
{
    fn_begin("main");
    const int a = iconst(3);
    const int b = iconst(5);
    const int cond = icmp(CC_SLT, a, b);
    brif(cond, 1, 2);
    term_arg(b);
    term_arg2(a);
    blk_begin();
    const int then_b = blk_param(TY_I64);
    print_int(then_b);
    ret(iconst(0));
    blk_begin();
    const int else_a = blk_param(TY_I64);
    print_int(else_a);
    ret(iconst(0));
}

static void build_loop(void)
{
    fn_begin("main");
    const int zero = iconst(0);
    const int one = iconst(1);
    const int eleven = iconst(11);
    const int slot = stack_addr();
    store(slot, zero);
    jump(1, one);
    blk_begin();
    const int i = blk_param(TY_I64);
    const int cond = icmp(CC_LT, i, eleven);
    brif(cond, 2, 3);
    term_arg(i);
    term_arg2(i);
    blk_begin();
    const int body_i = blk_param(TY_I64);
    const int s = load(slot, 0);
    const int next_s = binop(OP_IADD, s, body_i);
    store(slot, next_s);
    const int step = binop(OP_IADD, body_i, iconst(1));
    jump(1, step);
    blk_begin();
    const int exit_i = blk_param(TY_I64);
    const int total = load(slot, 0);
    print_int(total);
    ret(exit_i);
}

static void build_call(void)
{
    const int fact = fn_begin("fact");
    const int n = blk_param(TY_I64);
    const int one = iconst(1);
    const int two = iconst(2);
    const int cond = icmp(CC_LT, n, two);
    brif(cond, 1, 2);
    blk_begin();
    ret(one);
    blk_begin();
    const int n_minus_1 = binop(OP_ISUB, n, iconst(1));
    const int sub = call_fn(fact, n_minus_1);
    const int prod = binop(OP_IMUL, n, sub);
    ret(prod);

    fn_begin("main");
    const int five = iconst(5);
    const int f = call_fn(fact, five);
    print_int(f);
    ret(iconst(0));
}

/* The same expression, n * 3 + 1 + k, is computed in both arms of the if and again in the
 * loop body. The slot holding k is read through a load whose memflags promise that it is
 * readonly, notrapping and safe to move, so the load, like the arithmetic, is pure and the
 * whole expression collapses to one e-class available at the entry block. */
static int gvn_expr(int n, int k)
{
    const int three = iconst(3);
    const int mul = binop(OP_IMUL, n, three);
    const int one = iconst(1);
    const int add = binop(OP_IADD, mul, one);
    return binop(OP_IADD, add, k);
}

static void build_gvn(void)
{
    fn_begin("main");
    const int four = iconst(4);
    const int slot = stack_addr();
    store(slot, four);
    const int six = iconst(6);
    const int ten = iconst(10);
    const int two = iconst(2);
    const int cond = icmp(CC_EQ, six, ten);
    brif(cond, 1, 2);

    blk_begin();
    const int k1 = load(slot, 1);
    const int e1 = gvn_expr(six, k1);
    jump(3, e1);

    blk_begin();
    const int k2 = load(slot, 1);
    const int e2 = gvn_expr(six, k2);
    jump(3, e2);

    blk_begin();
    const int total = blk_param(TY_I64);
    const int one = iconst(1);
    const int four_loop = iconst(4);
    jump(4, one);
    term_arg(total);

    blk_begin();
    const int i = blk_param(TY_I64);
    const int t = blk_param(TY_I64);
    const int loop_cond = icmp(CC_LE, i, four_loop);
    brif(loop_cond, 5, 6);
    term_arg(i);
    term_arg(t);
    term_arg2(t);

    blk_begin();
    const int body_i = blk_param(TY_I64);
    const int body_t = blk_param(TY_I64);
    const int k3 = load(slot, 1);
    const int e3 = gvn_expr(six, k3);
    const int sum = binop(OP_IADD, body_t, e3);
    const int twice = binop(OP_IMUL, body_i, two);
    const int next_total = binop(OP_IADD, sum, twice);
    const int step = binop(OP_IADD, body_i, one);
    jump(4, step);
    term_arg(next_total);

    blk_begin();
    const int result = blk_param(TY_I64);
    print_int(result);
    ret(iconst(0));
}

/* Rules fire on every expression here: reassociation of nested adds, constant propagation,
 * strength reduction of a multiply, and the identities x*1, x+0 and x-x. */
static void build_rewrite(void)
{
    /* An identity function keeps x opaque to the rules, so they fire on a real value
     * instead of on a constant that propagation would fold first. */
    const int id = fn_begin("id");
    ret(blk_param(TY_I64));

    fn_begin("main");
    const int seven = iconst(7);
    const int x = call_fn(id, seven);

    /* Build x + 5 first, so the reassociation below finds its right-hand side in the GVN
     * map and gets a hit instead of a fresh node. */
    const int v5 = iconst(5);
    const int plus5 = binop(OP_IADD, x, v5);
    print_int(plus5);

    /* A constant on the left, so the constant-propagation test sees both operands. */
    const int one_left = iconst(1);
    const int const_left = binop(OP_IADD, one_left, x);
    print_int(const_left);

    const int v2 = iconst(2);
    const int a = binop(OP_IADD, x, v2);
    const int v3 = iconst(3);
    const int nested = binop(OP_IADD, a, v3);
    print_int(nested);

    /* x << 3 first, so the strength reduction of x * 8 finds the shift already present. */
    const int v3b = iconst(3);
    const int shifted = binop(OP_ISHL, x, v3b);
    print_int(shifted);

    const int v8 = iconst(8);
    const int prod = binop(OP_IMUL, x, v8);
    print_int(prod);

    const int k2 = iconst(2);
    const int k3 = iconst(3);
    const int folded = binop(OP_IADD, k2, k3);
    const int v4 = iconst(4);
    const int times = binop(OP_IMUL, folded, v4);
    print_int(times);

    const int one = iconst(1);
    const int by_one = binop(OP_IMUL, x, one);
    print_int(by_one);

    const int zero = iconst(0);
    const int plus_zero = binop(OP_IADD, x, zero);
    print_int(plus_zero);

    const int self = binop(OP_ISUB, x, x);
    print_int(self);

    /* x * 2 gets two representations, x + x and x << 1, and the two rules fire in turn. */
    const int two = iconst(2);
    const int by_two = binop(OP_IMUL, x, two);
    print_int(by_two);

    /* A constant that is not a power of two: the shift rule does not apply. */
    const int three = iconst(3);
    const int by_three = binop(OP_IMUL, x, three);
    print_int(by_three);

    const int minus_zero = binop(OP_ISUB, x, zero);
    print_int(minus_zero);

    /* Subtraction of two constants folds, and the other spellings give the reassociation
     * test a non-add and a non-constant right operand to reject. */
    const int five = iconst(5);
    const int two_b = iconst(2);
    const int const_sub = binop(OP_ISUB, five, two_b);
    print_int(const_sub);

    const int three_b = iconst(3);
    const int times_three = binop(OP_IMUL, x, three_b);
    const int mul_then_add = binop(OP_IADD, times_three, v5);
    print_int(mul_then_add);

    const int self_add = binop(OP_IADD, x, x);
    const int self_add_plus = binop(OP_IADD, self_add, v5);
    print_int(self_add_plus);

    /* An add whose right operand is not a constant, used as the left operand of another add
     * that has one. */
    const int mul_for_add = binop(OP_IMUL, x, two);
    const int nonconst_left = binop(OP_IADD, x, mul_for_add);
    const int nonconst_plus = binop(OP_IADD, nonconst_left, v5);
    print_int(nonconst_plus);

    /* A subtraction with a constant on the left, and a multiply by zero. */
    const int const_left_sub = binop(OP_ISUB, five, x);
    print_int(const_left_sub);
    const int zero_mul = binop(OP_IMUL, x, zero);
    print_int(zero_mul);

    /* Seven nested increments, so the reassociation rule has a chain to walk. */
    int chain = x;
    for (int i = 0; i < 7; i++) {
        chain = binop(OP_IADD, chain, one);
    }
    print_int(chain);

    ret(iconst(0));
}

/* The same value is written in many spellings, so the rules fire on e-classes that another spelling
 * already owns: the identity rules subsume back into x's class, congruence turns the enodes built
 * on the merged operands into GVN hits, reassociation folds the constants it creates, and the
 * twelve doublings at the end each union three representations of a class whose operand is the
 * union root that the previous doubling produced. */
static void build_saturate(void)
{
    /* An identity function keeps x opaque, as in rewrite. */
    const int id = fn_begin("id");
    ret(blk_param(TY_I64));

    fn_begin("main");
    const int seven = iconst(7);
    const int x = call_fn(id, seven);

    /* Three identity rules, each subsuming its enode back into x. */
    const int zero = iconst(0);
    const int one = iconst(1);
    const int a = binop(OP_IADD, x, zero);
    const int b = binop(OP_IMUL, x, one);
    const int c = binop(OP_ISUB, x, zero);
    print_int(a);
    print_int(b);
    print_int(c);

    /* The shift is written first, so the strength reduction of x * 8 finds it. The three multiply
     * enodes below then have operands that have merged into x, so they are hits on that class. */
    const int three = iconst(3);
    const int shift3 = binop(OP_ISHL, x, three);
    print_int(shift3);
    const int eight = iconst(8);
    const int m8 = binop(OP_IMUL, x, eight);
    print_int(m8);
    print_int(binop(OP_IMUL, a, eight));
    print_int(binop(OP_IMUL, b, eight));
    print_int(binop(OP_IMUL, c, eight));

    /* The same rules subsume a class whose root is already a union. */
    print_int(binop(OP_IMUL, m8, one));
    print_int(binop(OP_IADD, m8, zero));
    print_int(binop(OP_ISUB, m8, m8));

    /* x - x in two spellings, and a subsume feeding the next rule. */
    const int d = binop(OP_ISUB, x, x);
    print_int(d);
    print_int(binop(OP_ISUB, a, c));
    print_int(binop(OP_ISUB, x, d));
    print_int(binop(OP_IADD, x, d));

    /* Constant propagation on add, sub and mul. The 5 the first fold produces is the same value as
     * the later iconst 5, so that iconst is a GVN hit at the root scope. */
    const int two = iconst(2);
    print_int(binop(OP_IADD, two, three));
    const int nine = iconst(9);
    const int four = iconst(4);
    print_int(binop(OP_ISUB, nine, four));
    print_int(binop(OP_IMUL, two, three));
    const int five = iconst(5);
    print_int(five);

    /* Reassociation, with p shared by two of the chains. The flat form a rule builds can itself be
     * a GVN hit, since its constant inner add folds first. */
    const int p = binop(OP_IADD, x, two);
    print_int(binop(OP_IADD, p, three));
    print_int(binop(OP_IADD, p, nine));
    const int r = binop(OP_IADD, x, four);
    print_int(binop(OP_IADD, r, five));

    /* x * 2 gets three representations, because x << 1 and x + x were written just above and the
     * two rule results are hits on them. */
    const int shift1 = binop(OP_ISHL, x, one);
    print_int(shift1);
    const int self = binop(OP_IADD, x, x);
    print_int(self);
    const int by_two = binop(OP_IMUL, x, two);
    print_int(by_two);
    print_int(binop(OP_IMUL, x, two));
    print_int(binop(OP_IMUL, by_two, four));
    const int sixteen = iconst(16);
    print_int(binop(OP_IMUL, x, sixteen));
    const int six = iconst(6);
    const int by_six = binop(OP_IMUL, x, six);
    print_int(by_six);
    print_int(binop(OP_IMUL, by_six, two));
    const int diff = binop(OP_ISUB, two, one);
    print_int(binop(OP_IMUL, x, diff));

    /* Twelve doublings. Each multiply is by a constant 2, so both the doubled and the shifted form
     * fire, and the operand is the union root the previous iteration produced. */
    int acc = x;
    for (int i = 0; i < 12; i++) {
        acc = binop(OP_IMUL, acc, two);
        acc = binop(OP_IADD, acc, one);
        print_int(acc);
    }

    ret(iconst(0));
}

static const char *const example_names[] = {"hello",  "arithmetic", "branch",
                                            "loop",   "call",       "gvn",
                                            "rewrite", "saturate"};

static void build_example(int which)
{
    nfuncs = 0;
    switch (which) {
    case 0:
        build_hello();
        break;
    case 1:
        build_arithmetic();
        break;
    case 2:
        build_branch();
        break;
    case 3:
        build_loop();
        break;
    case 4:
        build_call();
        break;
    case 5:
        build_gvn();
        break;
    case 6:
        build_rewrite();
        break;
    default:
        build_saturate();
        break;
    }
}

static int find_example(const char *name)
{
    for (int i = 0; i < (int)(sizeof example_names / sizeof example_names[0]); i++) {
        if (strcmp(example_names[i], name) == 0) {
            return i;
        }
    }
    return -1;
}

/* ------------------------------------------------------------------------------------------
 * CFG analysis: reverse postorder, the dominator tree (Cooper, Harvey and Kennedy) and the
 * loop depth, which weights the cost of a value.
 * ---------------------------------------------------------------------------------------- */

static int nblocks_g;
static int preds[MAX_BLOCKS][MAX_BLOCKS];
static int npreds[MAX_BLOCKS];
static int succs[MAX_BLOCKS][2];
static int nsuccs[MAX_BLOCKS];
static int rpo[MAX_BLOCKS];
static int nrpo;
static int rpo_pos[MAX_BLOCKS];
static int idom[MAX_BLOCKS];
static int dom_depth[MAX_BLOCKS];
static int dom_order[MAX_BLOCKS];
static int ndom_order;
static int loop_depth[MAX_BLOCKS];
static int weight[MAX_BLOCKS];

static int is_pure_inst(const struct inst *in)
{
    switch (in->op) {
    case OP_ICONST:
    case OP_IADD:
    case OP_ISUB:
    case OP_IMUL:
    case OP_ISHL:
    case OP_ICMP:
    case OP_STACK_ADDR:
        return 1;
    case OP_LOAD:
        return in->safe_load;
    default:
        return 0;
    }
}

static void cfg_build(struct func *f)
{
    nblocks_g = f->nblocks;
    for (int b = 0; b < nblocks_g; b++) {
        npreds[b] = 0;
        nsuccs[b] = 0;
        loop_depth[b] = 0;
    }
    for (int b = 0; b < nblocks_g; b++) {
        const struct block *blk = &f->blocks[b];
        const struct inst *term = &f->insts[blk->stmts[blk->nstmts - 1]];
        if (term->op == OP_JUMP) {
            succs[b][nsuccs[b]++] = term->target;
        } else if (term->op == OP_BRIF) {
            succs[b][nsuccs[b]++] = term->target;
            succs[b][nsuccs[b]++] = term->target2;
        }
        for (int i = 0; i < nsuccs[b]; i++) {
            const int s = succs[b][i];
            preds[s][npreds[s]++] = b;
        }
    }
}

static int dfs_seen[MAX_BLOCKS];
static int postorder[MAX_BLOCKS];
static int npostorder;

static void dfs_post(int b)
{
    dfs_seen[b] = 1;
    for (int i = 0; i < nsuccs[b]; i++) {
        if (!dfs_seen[succs[b][i]]) {
            dfs_post(succs[b][i]);
        }
    }
    postorder[npostorder++] = b;
}

static int rpo_intersect(int a, int b)
{
    while (a != b) {
        while (rpo_pos[a] > rpo_pos[b]) {
            a = idom[a];
        }
        while (rpo_pos[b] > rpo_pos[a]) {
            b = idom[b];
        }
    }
    return a;
}

static int dominates(int a, int b)
{
    while (b != a && b != idom[b]) {
        b = idom[b];
    }
    return b == a;
}

static int child_lists[MAX_BLOCKS][MAX_BLOCKS];
static int nchild[MAX_BLOCKS];

/* Pre-order over the dominator tree. The children were appended while walking the blocks in
 * reverse postorder, so a forward walk visits them in order of decreasing postorder number,
 * the order the real EgraphBlockIter uses. */
static void dom_order_push(int b)
{
    dom_order[ndom_order++] = b;
    for (int i = 0; i < nchild[b]; i++) {
        dom_order_push(child_lists[b][i]);
    }
}

static void cfg_analyze(struct func *f)
{
    cfg_build(f);
    for (int b = 0; b < MAX_BLOCKS; b++) {
        dfs_seen[b] = 0;
        nchild[b] = 0;
    }
    npostorder = 0;
    dfs_post(f->entry);
    nrpo = npostorder;
    for (int i = 0; i < nrpo; i++) {
        rpo[i] = postorder[nrpo - 1 - i];
        rpo_pos[rpo[i]] = i;
    }

    idom[f->entry] = f->entry;
    for (int i = 1; i < nrpo; i++) {
        idom[rpo[i]] = -1;
    }
    int changed = 1;
    while (changed) {
        changed = 0;
        for (int i = 1; i < nrpo; i++) {
            const int b = rpo[i];
            int new_idom = -1;
            for (int p = 0; p < npreds[b]; p++) {
                const int pred = preds[b][p];
                if (idom[pred] < 0) {
                    continue;
                }
                new_idom = new_idom < 0 ? pred : rpo_intersect(pred, new_idom);
            }
            if (idom[b] != new_idom) {
                idom[b] = new_idom;
                changed = 1;
            }
        }
    }
    dom_depth[f->entry] = 0;
    for (int i = 1; i < nrpo; i++) {
        const int b = rpo[i];
        dom_depth[b] = dom_depth[idom[b]] + 1;
        child_lists[idom[b]][nchild[idom[b]]++] = b;
    }
    ndom_order = 0;
    dom_order_push(f->entry);

    /* A back edge is an edge whose head dominates its tail, so its head is a loop header.
     * The depth of a block is the number of loop headers that dominate it. This is coarser
     * than a natural-loop computation, which also excludes blocks that enter the loop without
     * going through the header, but every block inside the loops of these examples has the
     * header as a dominator. */
    int is_head[MAX_BLOCKS];
    for (int b = 0; b < nblocks_g; b++) {
        is_head[b] = 0;
    }
    for (int b = 0; b < nblocks_g; b++) {
        for (int i = 0; i < nsuccs[b]; i++) {
            const int head = succs[b][i];
            if (dominates(head, b)) {
                is_head[head] = 1;
            }
        }
    }
    for (int b = 0; b < nblocks_g; b++) {
        loop_depth[b] = 0;
        for (int h = 0; h < nblocks_g; h++) {
            if (is_head[h] && dominates(h, b)) {
                loop_depth[b]++;
            }
        }
    }
    for (int b = 0; b < nblocks_g; b++) {
        int w = 1;
        for (int d = 0; d < loop_depth[b]; d++) {
            w *= 1024;
        }
        weight[b] = w;
    }
}

static void print_cfg(void)
{
    P("blocks in dominator order, with their immediate dominator:");
    for (int i = 0; i < ndom_order; i++) {
        const int b = dom_order[i];
        P(" block%d", b);
        if (b != idom[b]) {
            P("<-block%d", idom[b]);
        }
    }
    P("\nloop depths:");
    for (int b = 0; b < nblocks_g; b++) {
        P(" block%d=%d", b, loop_depth[b]);
    }
    P("\n");
}

/* ------------------------------------------------------------------------------------------
 * stage_egraph: the scoped GVN map, the rule table and the union nodes.
 * ---------------------------------------------------------------------------------------- */

#define MAX_GVN_ENTRIES 2048

/* A key with no padding, so memcmp compares the five fields exactly. */
struct gvn_key {
    int ty;
    int op;
    int a;
    int b;
    long long imm;
};
_Static_assert(sizeof(struct gvn_key) == 24, "gvn_key must not have padding");

struct gvn_entry {
    struct gvn_key key;
    int value;
    int level;
};

static struct gvn_entry gvn_entries[MAX_GVN_ENTRIES];
static int gvn_n;
static int gvn_blocks[MAX_GVN_LEVELS];
static int gvn_depth;

static int vroot[MAX_VALS];
static int avail[MAX_VALS];
static int cur_block;
static int rule_matches;
static int union_count;

static int root_of(int v)
{
    int r = v;
    while (vroot[r] != r) {
        r = vroot[r];
    }
    while (v != r) {
        const int next = vroot[v];
        vroot[v] = r;
        v = next;
    }
    return r;
}

static void gvn_reset(void)
{
    gvn_n = 0;
    gvn_depth = 0;
}

/* Entries of the scope being left are dropped, and the survivors are compacted. */
static void gvn_trim(int keep_depth)
{
    int n = 0;
    for (int i = 0; i < gvn_n; i++) {
        if (gvn_entries[i].level < keep_depth) {
            gvn_entries[n++] = gvn_entries[i];
        }
    }
    gvn_n = n;
}

static int gvn_lookup(int ty, int op, int a, int b, long long imm)
{
    struct gvn_key k;
    k.ty = ty;
    k.op = op;
    k.a = a;
    k.b = b;
    k.imm = imm;
    for (int i = gvn_n - 1; i >= 0; i--) {
        if (memcmp(&gvn_entries[i].key, &k, sizeof k) == 0) {
            return i;
        }
    }
    return -1;
}

static int gvn_insert(int ty, int op, int a, int b, long long imm, int value, int level)
{
    const int i = gvn_n++;
    gvn_entries[i].key.ty = ty;
    gvn_entries[i].key.op = op;
    gvn_entries[i].key.a = a;
    gvn_entries[i].key.b = b;
    gvn_entries[i].key.imm = imm;
    gvn_entries[i].value = value;
    gvn_entries[i].level = level;
    return i;
}

/* The available block always dominates the block being optimized, and blocks are visited in
 * dominator-tree order, so it is on the scope stack. */
static int scope_depth_of_block(int b)
{
    int i = gvn_depth - 1;
    while (gvn_blocks[i] != b) {
        i--;
    }
    return i;
}

static void print_enode(const struct func *f, int v)
{
    const struct val *val = &f->vals[v];
    if (val->kind == V_UNION) {
        P("v%d = union(v%d, v%d)", v, val->a, val->b);
        return;
    }
    if (val->kind == V_PARAM) {
        P("v%d = block%d param", v, val->blk);
        return;
    }
    const struct inst *in = &f->insts[val->idx];
    P("v%d = ", v);
    switch (in->op) {
    case OP_ICONST:
        P("iconst.i64 %lld", in->imm);
        break;
    case OP_ICMP:
        P("icmp.%s v%d, v%d", cc_names[in->imm], in->a, in->b);
        break;
    case OP_STACK_ADDR:
        P("stack_addr.i64 ss0");
        break;
    case OP_LOAD:
        P("load.i64 v%d", in->a);
        break;
    default: {
        static const char *const names[] = {"iadd", "isub", "imul", "ishl"};
        P("%s.i64 v%d, v%d", names[in->op - OP_IADD], in->a, in->b);
        break;
    }
    }
}

static int is_const(const struct func *f, int v)
{
    const struct val *val = &f->vals[v];
    if (val->kind != V_RESULT) {
        return 0;
    }
    return f->insts[val->idx].op == OP_ICONST;
}

static long long const_value(const struct func *f, int v)
{
    return f->insts[f->vals[v].idx].imm;
}

static unsigned op_cost(int op)
{
    switch (op) {
    case OP_ICONST:
        return 1;
    case OP_IADD:
    case OP_ISUB:
    case OP_ISHL:
        return 3;
    case OP_IMUL:
        return 10;
    default:
        return 4;
    }
}

static int make_union(struct func *f, int a, int b)
{
    const int u = new_val(V_UNION, f->vals[a].ty, 0, -1);
    f->vals[u].a = a;
    f->vals[u].b = b;
    f->vals[u].blk = avail[a];
    avail[u] = avail[a];
    vroot[a] = u;
    vroot[b] = u;
    vroot[u] = u;
    union_count++;
    P("  union ");
    print_enode(f, u);
    P(", available at block%d\n", f->vals[u].blk);
    return u;
}

static int optimize_enode(struct func *f, int value);

static int mk_pure(struct func *f, int ty, int op, int a, int b)
{
    const int id = f->ninsts++;
    struct inst *in = &f->insts[id];
    memset(in, 0, sizeof *in);
    in->op = op;
    in->ty = ty;
    in->a = a;
    in->b = b;
    in->callee = -1;
    in->res = new_val(V_RESULT, ty, cur_block, id);
    const int ra = root_of(a);
    const int rb = root_of(b);
    in->a = ra;
    in->b = rb;
    const int hit = gvn_lookup(ty, op, ra, rb, 0);
    if (hit >= 0) {
        const int orig = root_of(gvn_entries[hit].value);
        vroot[in->res] = orig;
        avail[in->res] = avail[orig];
        P("    new enode v%d is a GVN hit on v%d\n", in->res, orig);
        return orig;
    }
    int blk = f->entry;
    const int roots[2] = {ra, rb};
    for (int i = 0; i < 2; i++) {
        if (dom_depth[avail[roots[i]]] > dom_depth[blk]) {
            blk = avail[roots[i]];
        }
    }
    avail[in->res] = blk;
    const int root = optimize_enode(f, in->res);
    vroot[in->res] = root;
    gvn_insert(ty, op, ra, rb, 0, root, scope_depth_of_block(avail[root]));
    return root;
}

static int mk_const(struct func *f, long long value)
{
    const int id = f->ninsts++;
    struct inst *in = &f->insts[id];
    memset(in, 0, sizeof *in);
    in->op = OP_ICONST;
    in->ty = TY_I64;
    in->a = -1;
    in->b = -1;
    in->imm = value;
    in->callee = -1;
    const int hit = gvn_lookup(TY_I64, OP_ICONST, -1, -1, value);
    if (hit >= 0) {
        f->ninsts--;
        return gvn_entries[hit].value;
    }
    in->res = new_val(V_RESULT, TY_I64, cur_block, id);
    avail[in->res] = f->entry;
    vroot[in->res] = in->res;
    gvn_insert(TY_I64, OP_ICONST, -1, -1, value, in->res, 0);
    return in->res;
}

static int power_of_two_exponent(long long c)
{
    if (c <= 0 || (c & (c - 1)) != 0) {
        return -1;
    }
    int e = 0;
    while ((c >> e) != 1) {
        e++;
    }
    return e;
}

/* Apply the small table of directional rules to one enode. A `subsume` rule narrows the
 * e-class to its right-hand side, as the real README requires when a rule drops a use.
 * Every other rule keeps both forms and unions them. */
static int optimize_enode(struct func *f, int value)
{
    const struct val *val = &f->vals[value];
    const struct inst *in = &f->insts[val->idx];
    const int a = in->a;
    const int b = in->b;
    int produced[MAX_RULES];
    int nproduced = 0;

    if (in->op == OP_IADD) {
        if (is_const(f, a) && is_const(f, b)) {
            const int k = mk_const(f, const_value(f, a) + const_value(f, b));
            P("  rewrite: ");
            print_enode(f, value);
            P(": cprop folds the constants, subsume v%d\n", k);
            return k;
        }
        if (is_const(f, b) && const_value(f, b) == 0) {
            P("  rewrite: ");
            print_enode(f, value);
            P(": iadd_x_plus_zero subsume v%d\n", a);
            return a;
        }
        if (is_const(f, b)) {
            const struct val *av = &f->vals[a];
            if (av->kind == V_RESULT && f->insts[av->idx].op == OP_IADD &&
                is_const(f, f->insts[av->idx].b)) {
                const int x = f->insts[av->idx].a;
                const int k1 = f->insts[av->idx].b;
                const int inner = mk_pure(f, TY_I64, OP_IADD, k1, b);
                const int outer = mk_pure(f, TY_I64, OP_IADD, x, inner);
                P("  rewrite: ");
                print_enode(f, value);
                P(": iadd_reassoc makes ");
                print_enode(f, outer);
                P("\n");
                produced[nproduced++] = outer;
                rule_matches++;
            }
        }
    }
    if (in->op == OP_ISUB) {
        if (is_const(f, a) && is_const(f, b)) {
            const int k = mk_const(f, const_value(f, a) - const_value(f, b));
            P("  rewrite: ");
            print_enode(f, value);
            P(": cprop folds the constants, subsume v%d\n", k);
            return k;
        }
        if (is_const(f, b) && const_value(f, b) == 0) {
            P("  rewrite: ");
            print_enode(f, value);
            P(": isub_x_minus_zero subsume v%d\n", a);
            return a;
        }
        if (a == b) {
            const int k = mk_const(f, 0);
            P("  rewrite: ");
            print_enode(f, value);
            P(": isub_x_minus_x subsume v%d\n", k);
            return k;
        }
    }
    if (in->op == OP_IMUL && is_const(f, b)) {
        const long long k = const_value(f, b);
        if (is_const(f, a)) {
            const int folded = mk_const(f, const_value(f, a) * k);
            P("  rewrite: ");
            print_enode(f, value);
            P(": cprop folds the constants, subsume v%d\n", folded);
            return folded;
        }
        if (k == 1) {
            P("  rewrite: ");
            print_enode(f, value);
            P(": imul_by_one subsume v%d\n", a);
            return a;
        }
        if (k == 2) {
            const int doubled = mk_pure(f, TY_I64, OP_IADD, a, a);
            P("  rewrite: ");
            print_enode(f, value);
            P(": imul_by_two makes ");
            print_enode(f, doubled);
            P("\n");
            produced[nproduced++] = doubled;
            rule_matches++;
        }
        const int e = power_of_two_exponent(k);
        if (e >= 0) {
            const int shift = mk_const(f, e);
            const int shifted = mk_pure(f, TY_I64, OP_ISHL, a, shift);
            P("  rewrite: ");
            print_enode(f, value);
            P(": imul_pow2 makes ");
            print_enode(f, shifted);
            P("\n");
            produced[nproduced++] = shifted;
            rule_matches++;
        }
    }
    if (nproduced == 0) {
        return value;
    }
    int u = value;
    for (int i = 0; i < nproduced; i++) {
        u = make_union(f, root_of(u), root_of(produced[i]));
        vroot[value] = u;
    }
    return u;
}

static void insert_pure_enode(struct func *f, int inst_id)
{
    struct inst *in = &f->insts[inst_id];
    const int ra = in->a >= 0 ? root_of(in->a) : -1;
    const int rb = in->b >= 0 ? root_of(in->b) : -1;
    in->a = ra;
    in->b = rb;
    const int hit = gvn_lookup(in->ty, in->op, ra, rb, in->imm);
    if (hit >= 0) {
        const int orig = root_of(gvn_entries[hit].value);
        P("  ");
        print_enode(f, in->res);
        P(": GVN hit, v%d -> v%d\n", in->res, orig);
        vroot[in->res] = orig;
        avail[in->res] = avail[orig];
        return;
    }
    int blk = f->entry;
    const int roots[2] = {ra, rb};
    for (int i = 0; i < 2; i++) {
        if (roots[i] >= 0 && dom_depth[avail[roots[i]]] > dom_depth[blk]) {
            blk = avail[roots[i]];
        }
    }
    avail[in->res] = blk;
    P("  ");
    print_enode(f, in->res);
    P(": new enode, available at block%d\n", blk);
    const int root = optimize_enode(f, in->res);
    vroot[in->res] = root;
    const int level = scope_depth_of_block(avail[root]);
    gvn_insert(in->ty, in->op, ra, rb, in->imm, root, level);
    if (root != in->res) {
        P("  v%d is represented by v%d at scope depth %d\n", in->res, root, level);
    }
}

static void stage_egraph(struct func *f)
{
    P("== stage_egraph: function %s ==\n", f->name);
    cfg_analyze(f);
    print_cfg();
    gvn_reset();
    for (int i = 0; i < f->nvals; i++) {
        vroot[i] = i;
        avail[i] = -1;
    }
    rule_matches = 0;
    union_count = 0;
    int layout[MAX_BLOCKS][MAX_BSTMT];
    int nlayout[MAX_BLOCKS];

    for (int oi = 0; oi < ndom_order; oi++) {
        const int b = dom_order[oi];
        while (gvn_depth > 0 && gvn_blocks[gvn_depth - 1] != idom[b]) {
            gvn_depth--;
            gvn_trim(gvn_depth);
        }
        gvn_blocks[gvn_depth++] = b;
        cur_block = b;
        P("block%d (scope depth %d):\n", b, gvn_depth - 1);

        const struct block *blk = &f->blocks[b];
        for (int i = 0; i < blk->nparams; i++) {
            vroot[blk->params[i]] = blk->params[i];
            avail[blk->params[i]] = b;
        }
        int keep = 0;
        for (int i = 0; i < blk->nstmts; i++) {
            const int id = blk->stmts[i];
            struct inst *in = &f->insts[id];
            if (in->a >= 0) {
                in->a = root_of(in->a);
            }
            if (in->b >= 0) {
                in->b = root_of(in->b);
            }
            for (int k = 0; k < in->nbargs; k++) {
                in->bargs[k] = root_of(in->bargs[k]);
            }
            for (int k = 0; k < in->nbargs2; k++) {
                in->bargs2[k] = root_of(in->bargs2[k]);
            }
            if (is_pure_inst(in)) {
                insert_pure_enode(f, id);
            } else {
                layout[b][keep++] = id;
                if (in->res >= 0) {
                    vroot[in->res] = in->res;
                    avail[in->res] = b;
                }
            }
        }
        nlayout[b] = keep;
        for (int i = 0; i < nlayout[b]; i++) {
            f->blocks[b].stmts[i] = layout[b][i];
        }
        f->blocks[b].nstmts = nlayout[b];
    }
    while (gvn_depth > 0) {
        gvn_depth--;
        gvn_trim(gvn_depth);
    }

    P("layout after removing the pure nodes:\n");
    for (int b = 0; b < f->nblocks; b++) {
        P("block%d:\n", b);
        for (int i = 0; i < f->blocks[b].nstmts; i++) {
            const struct inst *in = &f->insts[f->blocks[b].stmts[i]];
            P("  ");
            if (in->res >= 0) {
                P("v%d = ", in->res);
            }
            print_inst(f, f->blocks[b].stmts[i]);
        }
    }

    P("e-classes, as union trees over the values that were not deduplicated:\n");
    for (int v = 0; v < f->nvals; v++) {
        if (vroot[v] != v) {
            continue;
        }
        const struct val *val = &f->vals[v];
        if (val->kind == V_RESULT && !is_pure_inst(&f->insts[val->idx])) {
            continue;
        }
        int stack[MAX_VALS];
        int top = 0;
        int leaves[MAX_VALS];
        int nleaves = 0;
        stack[top++] = v;
        while (top > 0) {
            const int x = stack[--top];
            if (f->vals[x].kind == V_UNION) {
                stack[top++] = f->vals[x].b;
                stack[top++] = f->vals[x].a;
            } else {
                leaves[nleaves++] = x;
            }
        }
        P("e-class v%d: %d representation%s\n", v, nleaves, nleaves == 1 ? "" : "s");
        for (int i = 0; i < nleaves; i++) {
            P("  ");
            print_enode(f, leaves[i]);
            P(" at block%d\n", avail[leaves[i]]);
        }
    }
    P("rules fired: %d, union nodes: %d\n", rule_matches, union_count);
}

/* ------------------------------------------------------------------------------------------
 * stage_extract: the cheapest representative of each e-class, weighted by the cost of its
 * opcode and the block it is available in.
 * ---------------------------------------------------------------------------------------- */

static unsigned long long vcost[MAX_VALS];
static unsigned char vdone[MAX_VALS];
static int vbest[MAX_VALS];

static unsigned long long cost_of(const struct func *f, int v)
{
    if (vdone[v]) {
        return vcost[v];
    }
    const struct val *val = &f->vals[v];
    unsigned long long c = 0;
    if (val->kind == V_UNION) {
        const unsigned long long ca = cost_of(f, val->a);
        const unsigned long long cb = cost_of(f, val->b);
        if (cb < ca) {
            c = cb;
            vbest[v] = vbest[val->b];
        } else {
            c = ca;
            vbest[v] = vbest[val->a];
        }
    } else if (val->kind == V_PARAM) {
        vbest[v] = v;
    } else {
        const struct inst *in = &f->insts[val->idx];
        if (!is_pure_inst(in)) {
            vbest[v] = v;
        } else {
            c = (unsigned long long)op_cost(in->op) * (unsigned long long)weight[avail[v]];
            if (in->a >= 0) {
                c += cost_of(f, in->a);
            }
            if (in->b >= 0) {
                c += cost_of(f, in->b);
            }
            vbest[v] = v;
        }
    }
    vcost[v] = c;
    vdone[v] = 1;
    return c;
}

static void stage_extract(struct func *f)
{
    P("== stage_extract: function %s, cheapest representation per e-class ==\n", f->name);
    for (int i = 0; i < f->nvals; i++) {
        vdone[i] = 0;
        vcost[i] = 0;
        vbest[i] = -1;
    }
    for (int v = 0; v < f->nvals; v++) {
        if (vroot[v] != v) {
            continue;
        }
        const struct val *val = &f->vals[v];
        const int pure_root =
            !(val->kind == V_RESULT && !is_pure_inst(&f->insts[val->idx]));
        (void)cost_of(f, v);
        if (!pure_root) {
            continue;
        }
        int stack[MAX_VALS];
        int top = 0;
        int leaves[MAX_VALS];
        int nleaves = 0;
        stack[top++] = v;
        while (top > 0) {
            const int x = stack[--top];
            if (f->vals[x].kind == V_UNION) {
                stack[top++] = f->vals[x].b;
                stack[top++] = f->vals[x].a;
            } else {
                leaves[nleaves++] = x;
            }
        }
        P("e-class v%d:", v);
        for (int i = 0; i < nleaves; i++) {
            P(" [ ");
            print_enode(f, leaves[i]);
            const unsigned long long c = cost_of(f, leaves[i]);
            P(" cost %llu ]", c);
        }
        P("\n  best: v%d, cost %llu\n", vbest[v], vcost[v]);
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_elaborate: put the chosen nodes back into the layout, each in the latest block where
 * all of its arguments are available.
 * ---------------------------------------------------------------------------------------- */

static int placed[MAX_VALS];

/* Demand value v at block b: make sure the chosen representation of its e-class has been
 * emitted, recursively emitting its arguments first, and return the value to use. A chosen
 * pure node lives in its available block (the latest block of its arguments), which dominates
 * every use. When that block is b itself the node is emitted just before the instruction that
 * demands it; otherwise it is appended to the already-emitted home block, just before its
 * terminator. */
static int elab_use(struct func *f, int v, int b, int live)
{
    const int root = root_of(v);
    const int best = vbest[root];
    const struct val *val = &f->vals[best];
    if (val->kind != V_RESULT) {
        return best;
    }
    struct inst *in = &f->insts[val->idx];
    if (!is_pure_inst(in)) {
        return best;
    }
    if (placed[best] >= 0) {
        return best;
    }
    const int home = avail[best];
    const int child_live = live && home == b;
    if (in->a >= 0) {
        in->a = elab_use(f, in->a, home, child_live);
    }
    if (in->b >= 0) {
        in->b = elab_use(f, in->b, home, child_live);
    }
    if (home == b && live) {
        f->eitem[home][f->neitem[home]++] = best + 1;
    } else {
        const int terminator = f->neitem[home] - 1;
        f->eitem[home][f->neitem[home]] = f->eitem[home][terminator];
        f->eitem[home][terminator] = best + 1;
        f->neitem[home]++;
    }
    placed[best] = home;
    P("  place v%d in block%d, the latest block of its arguments\n", best, home);
    return best;
}

static void stage_elaborate(struct func *f)
{
    P("== stage_elaborate: function %s, chosen nodes back in the layout ==\n", f->name);
    for (int i = 0; i < f->nvals; i++) {
        placed[i] = -1;
    }
    for (int b = 0; b < MAX_BLOCKS; b++) {
        f->neitem[b] = 0;
    }
    for (int oi = 0; oi < ndom_order; oi++) {
        const int b = dom_order[oi];
        struct block *blk = &f->blocks[b];
        for (int i = 0; i < blk->nstmts; i++) {
            const int id = blk->stmts[i];
            struct inst *in = &f->insts[id];
            if (in->a >= 0) {
                in->a = elab_use(f, in->a, b, 1);
            }
            if (in->b >= 0) {
                in->b = elab_use(f, in->b, b, 1);
            }
            for (int k = 0; k < in->nbargs; k++) {
                in->bargs[k] = elab_use(f, in->bargs[k], b, 1);
            }
            for (int k = 0; k < in->nbargs2; k++) {
                in->bargs2[k] = elab_use(f, in->bargs2[k], b, 1);
            }
            f->eitem[b][f->neitem[b]++] = -(id + 1);
        }
    }

    int dropped = 0;
    for (int v = 0; v < f->nvals; v++) {
        const struct val *val = &f->vals[v];
        if (vroot[v] == v && val->kind == V_RESULT && is_pure_inst(&f->insts[val->idx]) &&
            placed[v] < 0) {
            dropped++;
        }
    }
    P("dropped %d unused pure values\n", dropped);

    P("elaborated function:\n");
    P("function %%%s() -> i64 {\n", f->name);
    for (int b = 0; b < f->nblocks; b++) {
        const struct block *blk = &f->blocks[b];
        P("block%d", b);
        for (int i = 0; i < blk->nparams; i++) {
            P("%s", i == 0 ? "(" : ", ");
            P("v%d: %s", blk->params[i], ty_names[f->vals[blk->params[i]].ty]);
        }
        P("%s:\n", blk->nparams > 0 ? ")" : "");
        for (int i = 0; i < f->neitem[b]; i++) {
            const int item = f->eitem[b][i];
            P("  ");
            if (item > 0) {
                print_enode(f, item - 1);
                P("\n");
            } else {
                const int id = -item - 1;
                if (f->insts[id].res >= 0) {
                    P("v%d = ", f->insts[id].res);
                }
                print_inst(f, id);
            }
        }
    }
    P("}\n");
}

/* ------------------------------------------------------------------------------------------
 * stage_run: a tree-walking interpreter over the elaborated function. There is no register
 * allocator, no instruction selection and no machine code, so no code.bin is written.
 * ---------------------------------------------------------------------------------------- */

static const char *const strings[] = {"Hello, world!\n"};
static long long *frame_vals;
static long long mem_slot[MAX_DEPTH];

static long long eval_pure(const struct func *f, int v, const long long *vals, int depth)
{
    const struct inst *in = &f->insts[f->vals[v].idx];
    long long x = in->a >= 0 ? vals[in->a] : 0;
    const long long y = in->b >= 0 ? vals[in->b] : 0;
    switch (in->op) {
    case OP_ICONST:
        return in->imm;
    case OP_IADD:
        return x + y;
    case OP_ISUB:
        return x - y;
    case OP_IMUL:
        return x * y;
    case OP_ISHL:
        return (long long)((unsigned long long)x << (unsigned)y);
    case OP_ICMP:
        switch ((int)in->imm) {
        case CC_EQ:
            return x == y;
        case CC_SLT:
            return x < y;
        case CC_LT:
            return (unsigned long long)x < (unsigned long long)y;
        default:
            return (unsigned long long)x <= (unsigned long long)y;
        }
    case OP_STACK_ADDR:
        return 0;
    default:
        /* Only a load can get here: a load with readonly, notrap and can_move memflags is a
         * pure enode, and every example stores the slot before reading it. */
        return mem_slot[depth];
    }
}

static long long run_func(int fi, long long arg, int depth)
{
    const struct func *f = &funcs[fi];
    long long *vals = frame_vals + (size_t)depth * MAX_VALS;
    memset(vals, 0, sizeof(long long) * MAX_VALS);
    mem_slot[depth] = 0;
    if (f->blocks[f->entry].nparams > 0) {
        vals[f->blocks[f->entry].params[0]] = arg;
    }
    int b = f->entry;
    for (;;) {
        const struct block *blk = &f->blocks[b];
        int next = -1;
        for (int i = 0; i < f->neitem[b]; i++) {
            const int item = f->eitem[b][i];
            if (item > 0) {
                const int v = item - 1;
                vals[v] = eval_pure(f, v, vals, depth);
                continue;
            }
            const struct inst *in = &f->insts[-item - 1];
            switch (in->op) {
            case OP_STORE:
                mem_slot[depth] = vals[in->b];
                break;
            case OP_LOAD:
                vals[in->res] = mem_slot[depth];
                break;
            case OP_CALL:
                if (in->callee == NATIVE_PRINT_INT) {
                    printf("%lld\n", vals[in->a]);
                } else if (in->callee == NATIVE_PRINT_STR) {
                    fputs(strings[in->imm], stdout);
                } else {
                    vals[in->res] = run_func(in->callee, vals[in->a], depth + 1);
                }
                break;
            case OP_JUMP:
                next = in->target;
                break;
            case OP_BRIF:
                next = vals[in->a] != 0 ? in->target : in->target2;
                break;
            default:
                return vals[in->a];
            }
        }
        const struct inst *term = &f->insts[blk->stmts[blk->nstmts - 1]];
        const int taken = term->op != OP_BRIF || vals[term->a] != 0;
        for (int i = 0; i < f->blocks[next].nparams; i++) {
            const int arg_v = taken ? term->bargs[i] : term->bargs2[i];
            vals[f->blocks[next].params[i]] = vals[arg_v];
        }
        b = next;
    }
}

static void stage_run(void)
{
    P("== stage_run: interpreting the elaborated function ==\n");
    frame_vals = calloc((size_t)(MAX_DEPTH + 2) * MAX_VALS, sizeof(long long));
    // GCOVR_EXCL_START: allocating one small frame array does not fail on Linux
    if (frame_vals == NULL) {
        exit(1);
    }
    // GCOVR_EXCL_STOP
    run_func(entry_func, 0, 0);
    free(frame_vals);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <example>\n", argv[0]);
        return 2;
    }
    const int which = find_example(argv[1]);
    if (which < 0) {
        fprintf(stderr, "usage: %s <example>\n", argv[0]);
        return 2;
    }
    build_example(which);
    stage_clif();
    for (int fi = 0; fi < nfuncs; fi++) {
        stage_egraph(&funcs[fi]);
        stage_extract(&funcs[fi]);
        stage_elaborate(&funcs[fi]);
    }
    stage_run();
    return 0;
}
