/*
 * go-ssa-interp: a cut-down version of go/ssa/interp from golang.org/x/tools.
 *
 * The interpreter of golang.org/x/tools runs the SSA form itself. There is no lowering to
 * bytecode or machine code between the builder and the program running: a frame maps every SSA
 * value to a boxed value (a tag plus an int, a string or a function), the block loop dispatches
 * on the instruction, and a call builds another such frame. Phi nodes are not instructions in
 * the loop: at a block entry the interpreter copies the incoming values of the selected
 * predecessor into a temporary array and then writes them into the phi values, so phis that
 * mention each other on a back edge swap correctly.
 *
 * Each example is a hardcoded SSA program: one function per Go function, blocks with parameters
 * (the phis), and instructions. The stages are:
 *
 *   stage_cfg    build the function as an SSA CFG and print its blocks, edges and phis
 *   stage_frame  lay out the frame: a boxed cell per value, the locals, the phitemps
 *   stage_phis   show the parallel copy that a phi block entry performs, per predecessor edge
 *   stage_run    run the block loop, calls and all, and print the counters
 *
 * Usage: ./a.out <example> [code.bin]
 *   stdout is the program's output, stderr the intermediate form after each stage. Nothing is
 *   written to code.bin, because the SSA is the executable form.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_FUNCS 4
#define MAX_BLOCKS 6
#define MAX_VALS 40
#define MAX_INSTRS 16
#define MAX_PREDS 2
#define MAX_SUCCS 2
#define MAX_PHIS 3
#define MAX_LOCALS 1
#define MAX_PARAMS 1
#define MAX_STR 4

enum ty { TY_INT, TY_STR, TY_FUNC, TY_VOID };
/* TAG_NIL is 0, so a zeroed frame cell is the zero value of a function-typed slot. */
enum tag { TAG_NIL, TAG_INT, TAG_STR, TAG_FUNC };
enum op { OP_CONST, OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_CMP, OP_PHI, OP_CALL, OP_JUMP, OP_IF, OP_RET };
enum ckind { CK_INT, CK_STR, CK_FUNC };
enum cont { K_NEXT, K_JUMP, K_RETURN };

struct val {
    enum tag tag;
    long i;   /* TAG_INT */
    int idx;  /* TAG_STR: the string, TAG_FUNC: the function */
};

struct instr {
    enum op op;
    int res;           /* the value it defines, or -1 */
    int arg[MAX_PREDS]; /* operands, and for a phi the incoming value per predecessor */
    int callee;        /* OP_CALL: the value holding the function */
    int target[2];     /* OP_JUMP target[0], OP_IF target[0] if true and target[1] if false */
    enum ckind ck;     /* OP_CONST */
    long ival;
    int sval;
    int fval;
};

struct block {
    struct instr instrs[MAX_INSTRS];
    int ninstrs;
    int nphis;         /* the phis are the first nphis instructions */
    int preds[MAX_PREDS];
    int npreds;
    int succs[MAX_SUCCS];
    int nsuccs;
};

struct func {
    const char *name;
    int builtin;
    int nparams;
    int nresults;
    enum ty retty;
    int params[MAX_PARAMS];
    int nblocks;
    int nvals;
    int maxphis;
    enum ty ty[MAX_VALS];
    struct block blocks[MAX_BLOCKS];
};

struct frame {
    int f;
    int block;
    int prev;          /* the predecessor the block was entered from, -1 for the entry block */
    struct val env[MAX_VALS];
    struct val locals[MAX_LOCALS];
    struct val phitemps[MAX_PHIS];
    struct val result;
};

static struct func funcs[MAX_FUNCS];
static int nfuncs;
static const char *strs[MAX_STR] = {""};
static int nstrs = 1;

/* ------------------------------------------------------------------------------------------
 * Building the CFG
 * ---------------------------------------------------------------------------------------- */

static const char *const opnames[] = {
    "const", "add", "sub", "mul", "div", "cmp", "phi", "call", "jump", "if", "return",
};

static struct func *add_func(const char *name)
{
    struct func *f = &funcs[nfuncs++];
    f->name = name;
    return f;
}

static int new_val(struct func *f, enum ty t)
{
    int v = f->nvals++;
    f->ty[v] = t;
    return v;
}

static struct block *add_block(struct func *f)
{
    return &f->blocks[f->nblocks++];
}

static struct instr *add_instr(struct block *b, enum op op)
{
    struct instr *in = &b->instrs[b->ninstrs++];
    in->op = op;
    in->res = -1;
    in->arg[0] = -1;
    in->arg[1] = -1;
    in->callee = -1;
    in->target[0] = -1;
    in->target[1] = -1;
    return in;
}

static int add_param(struct func *f, enum ty t)
{
    int v = new_val(f, t);
    f->params[f->nparams++] = v;
    return v;
}

static int add_const_int(struct func *f, struct block *b, long v)
{
    struct instr *in = add_instr(b, OP_CONST);
    in->ck = CK_INT;
    in->ival = v;
    in->res = new_val(f, TY_INT);
    return in->res;
}

static int add_const_str(struct func *f, struct block *b, int s)
{
    struct instr *in = add_instr(b, OP_CONST);
    in->ck = CK_STR;
    in->sval = s;
    in->res = new_val(f, TY_STR);
    return in->res;
}

static int add_const_func(struct func *f, struct block *b, int fi)
{
    struct instr *in = add_instr(b, OP_CONST);
    in->ck = CK_FUNC;
    in->fval = fi;
    in->res = new_val(f, TY_FUNC);
    return in->res;
}

static int add_binop(struct func *f, struct block *b, enum op op, int x, int y)
{
    struct instr *in = add_instr(b, op);
    in->arg[0] = x;
    in->arg[1] = y;
    in->res = new_val(f, f->ty[x]);
    return in->res;
}

/* A phi is reserved before the block that supplies its back-edge value is built. */
static struct instr *add_phi(struct func *f, struct block *b)
{
    struct instr *in = add_instr(b, OP_PHI);
    in->res = new_val(f, TY_INT);
    b->nphis++;
    return in;
}

static void patch_phi(struct func *f, struct instr *in, int a0, int a1)
{
    in->arg[0] = a0;
    in->arg[1] = a1;
    f->ty[in->res] = f->ty[a0];
}

static void add_jump(struct block *b, int target)
{
    struct instr *in = add_instr(b, OP_JUMP);
    in->target[0] = target;
}

static void add_if(struct block *b, int cond, int t, int e)
{
    struct instr *in = add_instr(b, OP_IF);
    in->arg[0] = cond;
    in->target[0] = t;
    in->target[1] = e;
}

/* callee is the value that holds the function, fi the function it names. */
static int add_call(struct func *f, struct block *b, enum ty resty, int callee, int arg)
{
    struct instr *in = add_instr(b, OP_CALL);
    in->callee = callee;
    in->arg[0] = arg;
    if (resty == TY_VOID) {
        return -1;
    }
    in->res = new_val(f, resty);
    return in->res;
}

static void add_ret(struct block *b, int v)
{
    struct instr *in = add_instr(b, OP_RET);
    in->arg[0] = v;
}

static int new_string(const char *s)
{
    strs[nstrs] = s;
    return nstrs++;
}

/* Successors come from the terminators; predecessors are their reverse, in block order. */
static void link_func(struct func *f)
{
    for (int b = 0; b < f->nblocks; b++) {
        struct block *blk = &f->blocks[b];
        if (blk->nphis > f->maxphis) {
            f->maxphis = blk->nphis;
        }
        for (int i = 0; i < blk->ninstrs; i++) {
            struct instr *in = &blk->instrs[i];
            if (in->op != OP_JUMP && in->op != OP_IF) {
                continue;
            }
            for (int e = 0; e < 2; e++) {
                if (in->target[e] < 0) {
                    continue;
                }
                struct block *to = &f->blocks[in->target[e]];
                blk->succs[blk->nsuccs++] = in->target[e];
                to->preds[to->npreds++] = b;
            }
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * The examples, as SSA programs
 * ---------------------------------------------------------------------------------------- */

static int builtin_int;
static int builtin_str;

static void init_builtins(void)
{
    struct func *pi = add_func("print_int");
    struct func *ps = add_func("print_str");
    pi->builtin = 1;
    add_param(pi, TY_INT);
    ps->builtin = 2;
    add_param(ps, TY_STR);
    builtin_int = 0;
    builtin_str = 1;
}

static void build_hello(void)
{
    struct func *f = add_func("main");
    struct block *b0 = add_block(f);
    int s = new_string("Hello, world!");
    int a = add_const_str(f, b0, s);
    int p = add_const_func(f, b0, builtin_str);
    add_call(f, b0, TY_VOID, p, a);
    add_ret(b0, -1);
    link_func(f);
}

static void build_arithmetic(void)
{
    struct func *f = add_func("main");
    struct block *b0 = add_block(f);
    int a = add_const_int(f, b0, 2);
    int b = add_const_int(f, b0, 3);
    int c = add_binop(f, b0, OP_ADD, a, b);
    int d = add_const_int(f, b0, 4);
    int e = add_binop(f, b0, OP_MUL, c, d);
    int g = add_const_int(f, b0, 6);
    int h = add_binop(f, b0, OP_SUB, e, g);
    int p = add_const_func(f, b0, builtin_int);
    add_call(f, b0, TY_VOID, p, h);
    add_ret(b0, -1);
    link_func(f);
}

static void build_branch(void)
{
    struct func *f = add_func("main");
    struct block *b0 = add_block(f);
    struct block *b1 = add_block(f);
    struct block *b2 = add_block(f);
    struct block *b3 = add_block(f);
    int p = add_const_func(f, b0, builtin_int);
    int a = add_const_int(f, b0, 3);
    int b = add_const_int(f, b0, 5);
    int c = add_binop(f, b0, OP_CMP, a, b);
    add_if(b0, c, 1, 2);
    add_call(f, b1, TY_VOID, p, b);
    add_jump(b1, 3);
    add_call(f, b2, TY_VOID, p, a);
    add_jump(b2, 3);
    add_ret(b3, -1);
    link_func(f);
}

static void build_loop(void)
{
    struct func *f = add_func("main");
    struct block *b0 = add_block(f);
    struct block *b1 = add_block(f);
    struct block *b2 = add_block(f);
    struct block *b3 = add_block(f);
    int zero = add_const_int(f, b0, 0);
    int one = add_const_int(f, b0, 1);
    add_jump(b0, 1);
    struct instr *sum = add_phi(f, b1);
    struct instr *idx = add_phi(f, b1);
    int limit = add_const_int(f, b1, 11);
    int cond = add_binop(f, b1, OP_CMP, idx->res, limit);
    add_if(b1, cond, 2, 3);
    int next_sum = add_binop(f, b2, OP_ADD, sum->res, idx->res);
    int one2 = add_const_int(f, b2, 1);
    int next_idx = add_binop(f, b2, OP_ADD, idx->res, one2);
    add_jump(b2, 1);
    int p = add_const_func(f, b3, builtin_int);
    add_call(f, b3, TY_VOID, p, sum->res);
    add_ret(b3, -1);
    patch_phi(f, sum, zero, next_sum);
    patch_phi(f, idx, one, next_idx);
    link_func(f);
}

static void build_call(void)
{
    int fact_ix = nfuncs;
    struct func *fact = add_func("fact");
    struct func *f;
    struct block *b0;
    struct block *b1;
    struct block *b2;
    fact->retty = TY_INT;
    fact->nresults = 1;
    int n = add_param(fact, TY_INT);
    b0 = add_block(fact);
    b1 = add_block(fact);
    b2 = add_block(fact);
    int two = add_const_int(fact, b0, 2);
    int cmp = add_binop(fact, b0, OP_CMP, n, two);
    add_if(b0, cmp, 1, 2);
    int one = add_const_int(fact, b1, 1);
    add_ret(b1, one);
    int one2 = add_const_int(fact, b2, 1);
    int nm1 = add_binop(fact, b2, OP_SUB, n, one2);
    int self = add_const_func(fact, b2, fact_ix);
    int rec = add_call(fact, b2, TY_INT, self, nm1);
    int prod = add_binop(fact, b2, OP_MUL, n, rec);
    add_ret(b2, prod);
    link_func(fact);

    f = add_func("main");
    b0 = add_block(f);
    int five = add_const_int(f, b0, 5);
    int callee = add_const_func(f, b0, fact_ix);
    int res = add_call(f, b0, TY_INT, callee, five);
    int p = add_const_func(f, b0, builtin_int);
    add_call(f, b0, TY_VOID, p, res);
    add_ret(b0, -1);
    link_func(f);
}

static void build_swap(void)
{
    struct func *f = add_func("main");
    struct block *b0 = add_block(f);
    struct block *b1 = add_block(f);
    struct block *b2 = add_block(f);
    struct block *b3 = add_block(f);
    int one = add_const_int(f, b0, 1);
    int two = add_const_int(f, b0, 2);
    int zero = add_const_int(f, b0, 0);
    add_jump(b0, 1);
    struct instr *a = add_phi(f, b1);
    struct instr *b = add_phi(f, b1);
    struct instr *i = add_phi(f, b1);
    int three = add_const_int(f, b1, 3);
    int cond = add_binop(f, b1, OP_CMP, i->res, three);
    add_if(b1, cond, 2, 3);
    int one2 = add_const_int(f, b2, 1);
    int next_i = add_binop(f, b2, OP_ADD, i->res, one2);
    add_jump(b2, 1);
    int ten = add_const_int(f, b3, 10);
    int scaled = add_binop(f, b3, OP_MUL, a->res, ten);
    int sum = add_binop(f, b3, OP_ADD, scaled, b->res);
    int p = add_const_func(f, b3, builtin_int);
    add_call(f, b3, TY_VOID, p, sum);
    add_ret(b3, -1);
    patch_phi(f, a, one, b->res);
    patch_phi(f, b, two, a->res);
    patch_phi(f, i, zero, next_i);
    link_func(f);
}

static void build_diamond(void)
{
    struct func *f = add_func("main");
    struct block *b0 = add_block(f);
    struct block *b1 = add_block(f);
    struct block *b2 = add_block(f);
    struct block *b3 = add_block(f);
    int n = add_const_int(f, b0, 3);
    int three = add_const_int(f, b0, 3);
    int q = add_binop(f, b0, OP_DIV, n, three);
    int five = add_const_int(f, b0, 5);
    int cond = add_binop(f, b0, OP_CMP, n, five);
    add_if(b0, cond, 1, 2);
    int two = add_const_int(f, b1, 2);
    int twice = add_binop(f, b1, OP_MUL, n, two);
    add_jump(b1, 3);
    int one = add_const_int(f, b2, 1);
    int plus1 = add_binop(f, b2, OP_ADD, q, one);
    add_jump(b2, 3);
    struct instr *r = add_phi(f, b3);
    int total = add_binop(f, b3, OP_ADD, r->res, q);
    int p = add_const_func(f, b3, builtin_int);
    add_call(f, b3, TY_VOID, p, total);
    add_ret(b3, -1);
    patch_phi(f, r, twice, plus1);
    link_func(f);
}

/* ------------------------------------------------------------------------------------------
 * stage_cfg: the SSA CFG, as the builder leaves it
 * ---------------------------------------------------------------------------------------- */

static const char *const tynames[] = {"int", "string", "func", "void"};

static void print_val(int v)
{
    fprintf(stderr, "v%d", v);
}

static int is_binop(enum op op)
{
    if (op == OP_ADD) {
        return 1;
    }
    if (op == OP_SUB) {
        return 1;
    }
    if (op == OP_MUL) {
        return 1;
    }
    if (op == OP_DIV) {
        return 1;
    }
    if (op == OP_CMP) {
        return 1;
    }
    return 0;
}

static void print_instr(const struct block *b, const struct instr *in)
{
    if (in->res >= 0) {
        print_val(in->res);
        fprintf(stderr, " = ");
    }
    if (in->op == OP_CONST) {
        fprintf(stderr, "const ");
        if (in->ck == CK_INT) {
            fprintf(stderr, "%ld\n", in->ival);
        } else if (in->ck == CK_STR) {
            fprintf(stderr, "\"%s\"\n", strs[in->sval]);
        } else {
            fprintf(stderr, "func %s\n", funcs[in->fval].name);
        }
    } else if (is_binop(in->op)) {
        fprintf(stderr, "%s ", opnames[in->op]);
        print_val(in->arg[0]);
        fprintf(stderr, ", ");
        print_val(in->arg[1]);
        fprintf(stderr, "\n");
    } else if (in->op == OP_PHI) {
        fprintf(stderr, "phi [");
        for (int i = 0; i < b->npreds; i++) {
            if (i > 0) {
                fprintf(stderr, ", ");
            }
            fprintf(stderr, "(");
            print_val(in->arg[i]);
            fprintf(stderr, ", b%d)", b->preds[i]);
        }
        fprintf(stderr, "]\n");
    } else if (in->op == OP_CALL) {
        fprintf(stderr, "call ");
        print_val(in->callee);
        fprintf(stderr, "(");
        print_val(in->arg[0]);
        fprintf(stderr, ")\n");
    } else if (in->op == OP_JUMP) {
        fprintf(stderr, "jump b%d\n", in->target[0]);
    } else if (in->op == OP_IF) {
        fprintf(stderr, "if ");
        print_val(in->arg[0]);
        fprintf(stderr, " jump b%d else b%d\n", in->target[0], in->target[1]);
    } else {
        fprintf(stderr, "return");
        if (in->arg[0] >= 0) {
            fprintf(stderr, " ");
            print_val(in->arg[0]);
        }
        fprintf(stderr, "\n");
    }
}

static void stage_cfg(void)
{
    fprintf(stderr, "== stage_cfg: the SSA CFG of each function ==\n");
    for (int fi = 0; fi < nfuncs; fi++) {
        struct func *f = &funcs[fi];
        fprintf(stderr, "func %s: %d blocks, %d values", f->name, f->nblocks, f->nvals);
        if (f->builtin != 0) {
            fprintf(stderr, ", builtin\n");
            continue;
        }
        fprintf(stderr, ", %d result(s), params [", f->nresults);
        for (int i = 0; i < f->nparams; i++) {
            print_val(f->params[i]);
            fprintf(stderr, ":%s", tynames[f->ty[f->params[i]]]);
        }
        fprintf(stderr, "]\n");
        for (int bi = 0; bi < f->nblocks; bi++) {
            struct block *b = &f->blocks[bi];
            fprintf(stderr, "  b%d: preds [", bi);
            for (int i = 0; i < b->npreds; i++) {
                fprintf(stderr, "%s%d", i > 0 ? " " : "", b->preds[i]);
            }
            fprintf(stderr, "] succs [");
            for (int i = 0; i < b->nsuccs; i++) {
                fprintf(stderr, "%s%d", i > 0 ? " " : "", b->succs[i]);
            }
            fprintf(stderr, "]\n");
            for (int i = 0; i < b->ninstrs; i++) {
                fprintf(stderr, "    ");
                print_instr(b, &b->instrs[i]);
            }
        }
        for (int bi = 0; bi < f->nblocks; bi++) {
            struct block *b = &f->blocks[bi];
            if (b->nphis == 0) {
                continue;
            }
            fprintf(stderr, "  phi edges into b%d:\n", bi);
            for (int p = 0; p < b->npreds; p++) {
                fprintf(stderr, "    from b%d:", b->preds[p]);
                for (int i = 0; i < b->nphis; i++) {
                    fprintf(stderr, " phi v%d <- ", b->instrs[i].res);
                    print_val(b->instrs[i].arg[p]);
                }
                fprintf(stderr, "\n");
            }
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_frame: the frame callSSA allocates
 * ---------------------------------------------------------------------------------------- */

static struct val zero_of(enum ty t)
{
    struct val v;
    v.tag = TAG_NIL;
    v.i = 0;
    v.idx = 0;
    if (t == TY_INT) {
        v.tag = TAG_INT;
    } else if (t == TY_STR) {
        v.tag = TAG_STR;
    }
    return v;
}

static void print_zero(enum ty t)
{
    struct val v = zero_of(t);
    if (v.tag == TAG_INT) {
        fprintf(stderr, "0");
    } else if (v.tag == TAG_STR) {
        fprintf(stderr, "\"\"");
    } else {
        fprintf(stderr, "nil");
    }
}

static void stage_frame(void)
{
    fprintf(stderr, "== stage_frame: one boxed cell per SSA value, plus the locals and the phitemps ==\n");
    for (int fi = 0; fi < nfuncs; fi++) {
        struct func *f = &funcs[fi];
        fprintf(stderr, "func %s: %d value cells, %d params, %d locals\n", f->name, f->nvals,
                f->nparams, 0);
        for (int v = 0; v < f->nvals; v++) {
            fprintf(stderr, "  v%d: %s zero ", v, tynames[f->ty[v]]);
            print_zero(f->ty[v]);
            fprintf(stderr, "\n");
        }
        for (int i = 0; i < f->nparams; i++) {
            fprintf(stderr, "  param %d -> v%d\n", i, f->params[i]);
        }
        fprintf(stderr, "  locals: 0 cells (no Alloc, every local is an SSA value)\n");
        if (f->maxphis == 0) {
            fprintf(stderr, "  phitemps: none\n");
        } else {
            fprintf(stderr, "  phitemps: %d cell%s\n", f->maxphis, f->maxphis == 1 ? "" : "s");
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_phis: the parallel copy at a block entry
 * ---------------------------------------------------------------------------------------- */

static void stage_phis(void)
{
    fprintf(stderr, "== stage_phis: the parallel copy at each block entry, by predecessor ==\n");
    for (int fi = 0; fi < nfuncs; fi++) {
        struct func *f = &funcs[fi];
        for (int bi = 0; bi < f->nblocks; bi++) {
            struct block *b = &f->blocks[bi];
            if (b->nphis == 0) {
                continue;
            }
            fprintf(stderr, "func %s, b%d: %d phi%s, %d predecessors\n", f->name, bi, b->nphis,
                    b->nphis == 1 ? "" : "s", b->npreds);
            for (int p = 0; p < b->npreds; p++) {
                fprintf(stderr, "  b%d from b%d:\n", bi, b->preds[p]);
                for (int i = 0; i < b->nphis; i++) {
                    fprintf(stderr, "    phitemp[%d] = ", i);
                    print_val(b->instrs[i].arg[p]);
                    fprintf(stderr, "  (for phi v%d)\n", b->instrs[i].res);
                }
                for (int i = 0; i < b->nphis; i++) {
                    fprintf(stderr, "    v%d = phitemp[%d]\n", b->instrs[i].res, i);
                }
            }
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_run: the block loop of runFrame, with a frame per call
 * ---------------------------------------------------------------------------------------- */

static long n_blocks_run;
static long n_instrs_run;
static long n_phis_run;
static long n_edge_copies;

static void print_value(struct val v)
{
    if (v.tag == TAG_INT) {
        printf("%ld\n", v.i);
    } else {
        printf("%s\n", strs[v.idx]);
    }
}

static struct val run_func(int fi, struct val arg);
static int frame_depth;

/* executePhis: read every incoming value into phitemps, then write the phis. */
static void execute_phis(struct frame *fr)
{
    struct func *f = &funcs[fr->f];
    struct block *b = &f->blocks[fr->block];
    if (b->nphis == 0) {
        return;
    }
    int pred = 0;
    for (int i = 0; i < b->npreds; i++) {
        if (b->preds[i] == fr->prev) {
            pred = i;
        }
    }
    for (int i = 0; i < b->nphis; i++) {
        fr->phitemps[i] = fr->env[b->instrs[i].arg[pred]];
    }
    for (int i = 0; i < b->nphis; i++) {
        fr->env[b->instrs[i].res] = fr->phitemps[i];
    }
    n_phis_run += b->nphis;
    n_edge_copies++;
}

static struct val eval_call(struct frame *fr, const struct instr *in)
{
    struct val callee = fr->env[in->callee];
    struct val arg = fr->env[in->arg[0]];
    struct val res;
    struct func *g = &funcs[callee.idx];
    if (g->builtin == 1) {
        print_value(arg);
        res.tag = TAG_NIL;
        res.i = 0;
        res.idx = 0;
        return res;
    }
    if (g->builtin == 2) {
        print_value(arg);
        res.tag = TAG_NIL;
        res.i = 0;
        res.idx = 0;
        return res;
    }
    return run_func(callee.idx, arg);
}

static enum cont visit_instr(struct frame *fr, const struct instr *in)
{
    struct func *f = &funcs[fr->f];
    struct val r;
    r.tag = TAG_NIL;
    r.i = 0;
    r.idx = 0;
    n_instrs_run++;
    if (in->op == OP_CONST) {
        if (in->ck == CK_INT) {
            r.tag = TAG_INT;
            r.i = in->ival;
        } else if (in->ck == CK_STR) {
            r.tag = TAG_STR;
            r.idx = in->sval;
        } else {
            r.tag = TAG_FUNC;
            r.idx = in->fval;
        }
        fr->env[in->res] = r;
        return K_NEXT;
    }
    if (is_binop(in->op)) {
        r.tag = TAG_INT;
        if (in->op == OP_ADD) {
            r.i = fr->env[in->arg[0]].i + fr->env[in->arg[1]].i;
        } else if (in->op == OP_SUB) {
            r.i = fr->env[in->arg[0]].i - fr->env[in->arg[1]].i;
        } else if (in->op == OP_MUL) {
            r.i = fr->env[in->arg[0]].i * fr->env[in->arg[1]].i;
        } else if (in->op == OP_DIV) {
            r.i = fr->env[in->arg[0]].i / fr->env[in->arg[1]].i;
        } else {
            r.i = fr->env[in->arg[0]].i < fr->env[in->arg[1]].i;
        }
        fr->env[in->res] = r;
        return K_NEXT;
    }
    if (in->op == OP_CALL) {
        if (in->res >= 0) {
            fr->env[in->res] = eval_call(fr, in);
        } else {
            struct val discard = eval_call(fr, in);
            (void)discard;
        }
        return K_NEXT;
    }
    if (in->op == OP_JUMP) {
        fr->prev = fr->block;
        fr->block = in->target[0];
        return K_JUMP;
    }
    if (in->op == OP_IF) {
        fr->prev = fr->block;
        if (fr->env[in->arg[0]].i != 0) {
            fr->block = in->target[0];
        } else {
            fr->block = in->target[1];
        }
        return K_JUMP;
    }
    fr->result = in->arg[0] < 0 ? zero_of(f->retty) : fr->env[in->arg[0]];
    fr->block = -1;
    return K_RETURN;
}

/* runFrame: execute the phis at the block entry, then the other instructions. */
static void run_frame(struct frame *fr)
{
    struct func *f = &funcs[fr->f];
    for (;;) {
        struct block *b = &f->blocks[fr->block];
        n_blocks_run++;
        fprintf(stderr, "%*senter b%d", frame_depth * 2, "", fr->block);
        if (fr->prev >= 0) {
            fprintf(stderr, " from b%d", fr->prev);
        }
        fprintf(stderr, "\n");
        execute_phis(fr);
        for (int i = b->nphis; i < b->ninstrs; i++) {
            if (visit_instr(fr, &b->instrs[i]) == K_RETURN) {
                return;
            }
        }
    }
}

/* callSSA: a new frame, the parameters bound, the block loop run to a return. */
static struct val run_func(int fi, struct val arg)
{
    struct func *f = &funcs[fi];
    struct frame fr;
    memset(&fr, 0, sizeof fr);
    fr.f = fi;
    fr.block = 0;
    fr.prev = -1;
    fr.result = zero_of(f->retty);
    fprintf(stderr, "%*scall %s\n", frame_depth * 2, "", f->name);
    frame_depth++;
    for (int i = 0; i < f->nparams; i++) {
        fr.env[f->params[i]] = arg;
    }
    run_frame(&fr);
    frame_depth--;
    fprintf(stderr, "%*sreturn from %s\n", frame_depth * 2, "", f->name);
    return fr.result;
}

static void stage_run(void)
{
    fprintf(stderr, "== stage_run: the block loop, calls with real frames ==\n");
    struct val none;
    none.tag = TAG_NIL;
    none.i = 0;
    none.idx = 0;
    run_func(nfuncs - 1, none);
    fprintf(stderr, "counters: blocks %ld, instructions %ld, phis %ld, edge copies %ld\n",
            n_blocks_run, n_instrs_run, n_phis_run, n_edge_copies);
}

/* ------------------------------------------------------------------------------------------
 * The example table
 * ---------------------------------------------------------------------------------------- */

struct example {
    const char *name;
    void (*build)(void);
};

static const struct example examples[] = {
    {"arithmetic", build_arithmetic},
    {"branch", build_branch},
    {"call", build_call},
    {"diamond", build_diamond},
    {"hello", build_hello},
    {"loop", build_loop},
    {"swap", build_swap},
};

int main(int argc, char **argv)
{
    const struct example *ex = NULL;
    if (argc < 2) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }
    for (size_t i = 0; i < sizeof examples / sizeof examples[0]; i++) {
        if (strcmp(argv[1], examples[i].name) == 0) {
            ex = &examples[i];
        }
    }
    if (ex == NULL) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }
    init_builtins();
    ex->build();
    stage_cfg();
    stage_frame();
    stage_phis();
    stage_run();
    return 0;
}
