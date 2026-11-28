/*
 * globalisel: a cut-down version of LLVM's GlobalISel.
 *
 * A function starts as generic machine IR (gMIR): virtual registers carry a type
 * (s8, s16, s32, s64, ptr, f64) but no register class. A rule table legalizes
 * every instruction, a register bank selector maps each virtual register to one of
 * three banks (gpr, sgpr, fpr) and inserts cross-bank copies, and an opcode table
 * selects each legal instruction to a made-up register machine, which is then
 * interpreted.
 *
 * Usage: ./a.out <example> [code.bin]
 *   code.bin is accepted for the usual command-line contract and ignored: the
 *   selected code is interpreted, not encoded.
 *
 * Stages, in the order of the real pipeline:
 *   stage_mir        IRTranslator: build the gMIR of a function
 *   stage_legalize   Legalizer: run the rule table to a fixpoint
 *   stage_banks      RegBankSelect: Fast and Greedy mappings, then the copies
 *   stage_select     InstructionSelect: pattern-match gMIR to target instructions
 *   stage_run        interpret the selected code
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define P(...) fprintf(stderr, __VA_ARGS__)

#define MAX_FUNS 2
#define MAX_BLOCKS 8
#define MAX_INSTS 96
#define MAX_VALS 240
#define MAX_PHIS 2
#define MEM_SLOTS 64
#define MEM_BASE 4096
#define STR_HELLO "Hello, world!\n"

enum kind { K_INT, K_PTR, K_FLOAT };
enum bank { BANK_NONE = -1, BANK_GPR = 0, BANK_SGPR = 1, BANK_FPR = 2 };
enum op {
    G_CONSTANT, G_LOAD, G_STORE, G_ADD, G_SUB, G_MUL, G_SHL, G_FDIV,
    G_FPTOSI, G_ICMP, G_ANYEXT, G_TRUNC, G_INTTOPTR, G_PTRTOINT, G_COPY, G_PHI,
    G_BRCOND, G_BR, G_CALL, G_RET
};
/* Target opcodes of the made-up machine. */
enum top {
    T_MOVI, T_MOVF, T_MOV, T_ADD, T_SUB, T_MUL, T_SHL, T_DIVF, T_CMPLT,
    T_ANDI, T_LD, T_ST, T_BRC, T_BR, T_PHI, T_CALL, T_RET
};

struct vreg {
    int kind;
    int bits;
    int bank;
};

struct inst {
    int op;
    int d, a, b;   /* virtual registers; -1 when absent */
    long long imm; /* constant, shift amount, float bits */
    int nphi;
    struct { int val, bb; } phi[MAX_PHIS];
    int bb1, bb2;
    int callee; /* CALL: -1 print_int, -2 print_str, -3 __mul, -4 __fixdfsi, else function */
    int target; /* selected target opcode */
};

struct block {
    char name[8];
    struct inst in[MAX_INSTS];
    int n;
};

struct func {
    const char *name;
    int nparams;
    struct block b[MAX_BLOCKS];
    int nb;
    struct vreg v[MAX_VALS];
    int nv;
};

static struct func funs[MAX_FUNS];
static int nfun;
static const char *const bank_names[] = {"gpr", "sgpr", "fpr"};
static const char *const op_names[] = {
    "G_CONSTANT", "G_LOAD", "G_STORE", "G_ADD", "G_SUB", "G_MUL", "G_SHL",
    "G_FDIV", "G_FPTOSI", "G_ICMP", "G_ANYEXT", "G_TRUNC", "G_INTTOPTR",
    "G_PTRTOINT", "G_COPY", "G_PHI", "G_BRCOND", "G_BR", "G_CALL", "G_RET"
};
static const char *const top_names[] = {
    "MOVI", "MOVF", "MOV", "ADD", "SUB", "MUL", "SHL", "DIVF", "CMPLT",
    "ANDI", "LD", "ST", "BRC", "BR", "PHI", "CALL", "RET"
};

static int new_vreg(struct func *f, int kind, int bits)
{
    int id = f->nv;
    f->v[id].kind = kind;
    f->v[id].bits = bits;
    f->v[id].bank = BANK_NONE;
    f->nv = id + 1;
    return id;
}

static void type_text(int kind, int bits, char *out, size_t size)
{
    if (kind == K_PTR)
        snprintf(out, size, "ptr");
    else if (kind == K_FLOAT)
        snprintf(out, size, "f%d", bits);
    else
        snprintf(out, size, "s%d", bits);
}

static void print_inst(const struct func *f, const struct inst *in)
{
    char t[8];
    int i;
    switch (in->op) {
    case G_CONSTANT:
        type_text(f->v[in->d].kind, f->v[in->d].bits, t, sizeof t);
        if (f->v[in->d].kind == K_FLOAT) {
            double d;
            memcpy(&d, &in->imm, sizeof d);
            P("    %%%d:%s = G_CONSTANT %.1f\n", in->d, t, d);
        } else {
            P("    %%%d:%s = G_CONSTANT %lld\n", in->d, t, in->imm);
        }
        break;
    case G_LOAD:
        type_text(f->v[in->d].kind, f->v[in->d].bits, t, sizeof t);
        P("    %%%d:%s = G_LOAD %%%d\n", in->d, t, in->a);
        break;
    case G_STORE:
        P("    G_STORE %%%d, %%%d\n", in->a, in->b);
        break;
    case G_BRCOND:
        P("    G_BRCOND %%%d, %s, %s\n", in->a, f->b[in->bb1].name,
          f->b[in->bb2].name);
        break;
    case G_BR:
        P("    G_BR %s\n", f->b[in->bb1].name);
        break;
    case G_PHI:
        type_text(f->v[in->d].kind, f->v[in->d].bits, t, sizeof t);
        P("    %%%d:%s = G_PHI", in->d, t);
        for (i = 0; i < in->nphi; i++)
            P(" [%%%d, %s]", in->phi[i].val, f->b[in->phi[i].bb].name);
        P("\n");
        break;
    case G_CALL:
        if (in->d >= 0) {
            type_text(f->v[in->d].kind, f->v[in->d].bits, t, sizeof t);
            P("    %%%d:%s = ", in->d, t);
        } else {
            P("    ");
        }
        if (in->callee == -1)
            P("G_CALL print_int(%%%d)\n", in->a);
        else if (in->callee == -2)
            P("G_CALL print_str(\"Hello, world!\\n\")\n");
        else if (in->callee == -3)
            P("G_CALL __mul(%%%d, %%%d)\n", in->a, in->b);
        else if (in->callee == -4)
            P("G_CALL __fixdfsi(%%%d)\n", in->a);
        else
            P("G_CALL %s(%%%d)\n", funs[in->callee].name, in->a);
        break;
    case G_RET:
        if (in->a < 0)
            P("    G_RET\n");
        else
            P("    G_RET %%%d\n", in->a);
        break;
    default: {
        const char *ops[] = {"", "", "", "G_ADD", "G_SUB", "G_MUL", "G_SHL",
                             "G_FDIV", "G_FPTOSI", "G_ICMP slt", "G_ANYEXT",
                             "G_TRUNC", "G_INTTOPTR", "G_PTRTOINT", "G_COPY",
                             "", "", "", "", ""};
        type_text(f->v[in->d].kind, f->v[in->d].bits, t, sizeof t);
        if (in->b >= 0)
            P("    %%%d:%s = %s %%%d, %%%d\n", in->d, t, ops[in->op], in->a,
              in->b);
        else
            P("    %%%d:%s = %s %%%d\n", in->d, t, ops[in->op], in->a);
        break;
    }
    }
}

static void print_func(const struct func *f)
{
    int i, j;
    P("fn %s:\n", f->name);
    for (i = 0; i < f->nb; i++) {
        P("  %s:\n", f->b[i].name);
        if (i == 0)
            for (j = 0; j < f->nparams; j++) {
                char t[8];
                type_text(f->v[j].kind, f->v[j].bits, t, sizeof t);
                P("    %%%d:%s = ARG\n", j, t);
            }
        for (j = 0; j < f->b[i].n; j++)
            print_inst(f, &f->b[i].in[j]);
    }
}

/* ------------------------------------------------------------------------------------------
 * Building gMIR. The examples are hardcoded: this entry does not parse a language.
 * ---------------------------------------------------------------------------------------- */

static struct func *cf;
static int cb;

static struct inst *push_inst(int op)
{
    struct block *b = &cf->b[cb];
    struct inst *in = &b->in[b->n];
    memset(in, 0, sizeof *in);
    in->op = op;
    in->d = -1;
    in->a = -1;
    in->b = -1;
    in->bb1 = -1;
    in->bb2 = -1;
    in->callee = -1;
    in->target = T_MOVI;
    b->n++;
    return in;
}

static struct func *start_fun(const char *name, int nparams)
{
    struct func *f = &funs[nfun++];
    int i;
    memset(f, 0, sizeof *f);
    f->name = name;
    f->nparams = nparams;
    f->nb = 1;
    strcpy(f->b[0].name, "bb0");
    for (i = 0; i < nparams; i++)
        new_vreg(f, K_INT, 32);
    cf = f;
    cb = 0;
    return f;
}

static int new_block(void)
{
    int id = cf->nb;
    cf->nb++;
    snprintf(cf->b[id].name, sizeof cf->b[id].name, "bb%d", id);
    cb = id;
    return id;
}

static int e_const(int kind, int bits, long long imm)
{
    int d = new_vreg(cf, kind, bits);
    struct inst *in = push_inst(G_CONSTANT);
    in->d = d;
    in->imm = imm;
    return d;
}

static int e_constf(double value, int bits)
{
    long long raw = 0;
    memcpy(&raw, &value, sizeof value);
    return e_const(K_FLOAT, bits, raw);
}

static int e_bin(int op, int kind, int bits, int a, int b)
{
    int d = new_vreg(cf, kind, bits);
    struct inst *in = push_inst(op);
    in->d = d;
    in->a = a;
    in->b = b;
    return d;
}

static int e_un(int op, int kind, int bits, int a)
{
    int d = new_vreg(cf, kind, bits);
    struct inst *in = push_inst(op);
    in->d = d;
    in->a = a;
    return d;
}

static int e_icmp(int a, int b)
{
    int d = new_vreg(cf, K_INT, 32);
    struct inst *in = push_inst(G_ICMP);
    in->d = d;
    in->a = a;
    in->b = b;
    return d;
}

static void e_store(int value, int addr)
{
    struct inst *in = push_inst(G_STORE);
    in->a = value;
    in->b = addr;
}

static void e_brcond(int cond, int bb1, int bb2)
{
    struct inst *in = push_inst(G_BRCOND);
    in->a = cond;
    in->bb1 = bb1;
    in->bb2 = bb2;
}

static void e_br(int bb)
{
    push_inst(G_BR)->bb1 = bb;
}

static int e_phi(int kind, int bits)
{
    int d = new_vreg(cf, kind, bits);
    struct inst *in = push_inst(G_PHI);
    in->d = d;
    return d;
}

static void e_phi_add(int phi, int val, int pred)
{
    struct block *b = &cf->b[cb];
    int i = 0;
    while (b->in[i].d != phi)
        i++;
    b->in[i].phi[b->in[i].nphi].val = val;
    b->in[i].phi[b->in[i].nphi].bb = pred;
    b->in[i].nphi++;
}

static void e_call1(int callee, int arg)
{
    struct inst *in = push_inst(G_CALL);
    in->callee = callee;
    in->a = arg;
}

static int e_call_ret(int callee, int arg, int kind, int bits)
{
    int d = new_vreg(cf, kind, bits);
    struct inst *in = push_inst(G_CALL);
    in->d = d;
    in->callee = callee;
    in->a = arg;
    return d;
}

static void e_print_str(void)
{
    push_inst(G_CALL)->callee = -2;
}

static void e_ret(int a)
{
    push_inst(G_RET)->a = a;
}

static void example_hello(void)
{
    start_fun("main", 0);
    e_print_str();
    e_ret(-1);
}

static void example_arithmetic(void)
{
    int two, three, four, six, five, product;
    start_fun("main", 0);
    two = e_const(K_INT, 32, 2);
    three = e_const(K_INT, 32, 3);
    five = e_bin(G_ADD, K_INT, 32, two, three);
    four = e_const(K_INT, 32, 4);
    product = e_bin(G_MUL, K_INT, 32, five, four);
    six = e_const(K_INT, 32, 6);
    e_call1(-1, e_bin(G_SUB, K_INT, 32, product, six));
    e_ret(-1);
}

static void example_branch(void)
{
    int a, b, lt, then_bb, else_bb;
    start_fun("main", 0);
    a = e_const(K_INT, 32, 3);
    b = e_const(K_INT, 32, 5);
    lt = e_icmp(a, b);
    cb = 0;
    then_bb = new_block();
    else_bb = new_block();
    cb = 0;
    e_brcond(lt, then_bb, else_bb);
    cb = then_bb;
    e_call1(-1, b);
    e_ret(-1);
    cb = else_bb;
    e_call1(-1, a);
    e_ret(-1);
}

static void example_loop(void)
{
    int zero, one, eleven, body, header, exit_bb, sum, next, phisum, phii;
    start_fun("main", 0);
    zero = e_const(K_INT, 32, 0);
    one = e_const(K_INT, 32, 1);
    eleven = e_const(K_INT, 32, 11);
    header = new_block();
    body = new_block();
    exit_bb = new_block();
    cb = 0;
    e_br(header);
    cb = body;
    sum = e_bin(G_ADD, K_INT, 32, 0, 0);
    next = e_bin(G_ADD, K_INT, 32, 0, 0);
    e_br(header);
    cb = header;
    phisum = e_phi(K_INT, 32);
    phii = e_phi(K_INT, 32);
    e_phi_add(phisum, zero, 0);
    e_phi_add(phisum, sum, body);
    e_phi_add(phii, one, 0);
    e_phi_add(phii, next, body);
    e_brcond(e_icmp(phii, eleven), body, exit_bb);
    /* The body reads the PHI results; fill them in now that both exist. */
    cf->b[body].in[0].a = phisum;
    cf->b[body].in[0].b = phii;
    cf->b[body].in[1].a = phii;
    cf->b[body].in[1].b = one;
    cb = exit_bb;
    e_call1(-1, phisum);
    e_ret(-1);
}

static void example_call(void)
{
    int two, one, lt, base, rec, n, arg;
    /* fact(n): if n < 2 return 1 else return n * fact(n - 1) */
    start_fun("fact", 1);
    n = 0;
    two = e_const(K_INT, 32, 2);
    lt = e_icmp(n, two);
    base = new_block();
    rec = new_block();
    cb = 0;
    e_brcond(lt, base, rec);
    cb = base;
    one = e_const(K_INT, 32, 1);
    e_ret(one);
    cb = rec;
    one = e_const(K_INT, 32, 1);
    {
        int sub = e_bin(G_SUB, K_INT, 32, n, one);
        int call = e_call_ret(0, sub, K_INT, 32);
        e_ret(e_bin(G_MUL, K_INT, 32, n, call));
    }
    /* main: print(fact(5)) */
    start_fun("main", 0);
    arg = e_const(K_INT, 32, 5);
    e_call1(-1, e_call_ret(0, arg, K_INT, 32));
    e_ret(-1);
}

static void stage_mir(void)
{
    int i;
    P("=== stage_mir: generic machine IR ===\n");
    for (i = 0; i < nfun; i++) {
        print_func(&funs[i]);
        P("\n");
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_legalize: the rule table and the actions of LegalizerHelper.
 * ---------------------------------------------------------------------------------------- */

enum action { A_LEGAL, A_WIDEN, A_LOWER_PTR, A_LOWER_MUL, A_LIBCALL };
static const char *const action_names[] = {"legal", "WidenScalar", "Lower",
                                           "Lower", "Libcall"};
static int legalize_count[5];

static struct inst mk_inst(int op)
{
    struct inst in;
    memset(&in, 0, sizeof in);
    in.op = op;
    in.d = -1;
    in.a = -1;
    in.b = -1;
    in.bb1 = -1;
    in.bb2 = -1;
    in.callee = -1;
    in.target = T_MOVI;
    return in;
}

static int rule_action(const struct func *f, const struct inst *in)
{
    const struct vreg *d;
    if (in->d < 0)
        return A_LEGAL;
    d = &f->v[in->d];
    switch (in->op) {
    case G_ADD:
    case G_SUB:
        if (d->kind == K_PTR)
            return A_LOWER_PTR;
        if (d->bits < 32)
            return A_WIDEN;
        return A_LEGAL;
    case G_MUL:
        return d->bits < 64 ? A_LOWER_MUL : A_LEGAL;
    case G_FPTOSI:
        return A_LIBCALL;
    default:
        return A_LEGAL;
    }
}

static void replace_with_seq(struct func *f, int bi, int idx,
                             const struct inst *seq, int n)
{
    struct block *b = &f->b[bi];
    int i;
    b->in[idx] = seq[0];
    for (i = 1; i < n; i++) {
        memmove(&b->in[idx + i + 1], &b->in[idx + i],
                (size_t)(b->n - idx - i) * sizeof(struct inst));
        b->in[idx + i] = seq[i];
        b->n++;
    }
}

static int to_s64(struct inst *out, struct func *f, int reg)
{
    int d = new_vreg(f, K_INT, 64);
    *out = mk_inst(f->v[reg].kind == K_PTR ? G_PTRTOINT : G_ANYEXT);
    out->d = d;
    out->a = reg;
    return d;
}

static void apply_widen(struct func *f, int bi, int idx)
{
    struct inst seq[4];
    struct inst *in = &f->b[bi].in[idx];
    int orig = in->d;
    int bits = f->v[orig].bits;
    int w = new_vreg(f, K_INT, 32);
    int ea = new_vreg(f, K_INT, 32);
    int eb = new_vreg(f, K_INT, 32);
    int op = in->op;
    int a = in->a;
    int b = in->b;
    seq[0] = mk_inst(G_ANYEXT);
    seq[0].d = ea;
    seq[0].a = a;
    seq[1] = mk_inst(G_ANYEXT);
    seq[1].d = eb;
    seq[1].a = b;
    seq[2] = mk_inst(op);
    seq[2].d = w;
    seq[2].a = ea;
    seq[2].b = eb;
    seq[3] = mk_inst(G_TRUNC);
    seq[3].d = orig;
    seq[3].a = w;
    f->v[orig].bits = bits;
    replace_with_seq(f, bi, idx, seq, 4);
}

static int constant_operand(const struct func *f, const struct inst *mul,
                            int *other)
{
    int imm_a = 0, imm_b = 0;
    int bi, ii;
    for (bi = 0; bi < f->nb; bi++)
        for (ii = 0; ii < f->b[bi].n; ii++) {
            const struct inst *def = &f->b[bi].in[ii];
            if (def->op == G_CONSTANT && def->d == mul->a)
                imm_a = (int)def->imm;
            if (def->op == G_CONSTANT && def->d == mul->b)
                imm_b = (int)def->imm;
        }
    if (imm_b > 0 && imm_b <= 32) {
        *other = mul->a;
        return imm_b;
    }
    if (imm_a > 0 && imm_a <= 32) {
        *other = mul->b;
        return imm_a;
    }
    return 0;
}

static void apply_lower_mul(struct func *f, int bi, int idx)
{
    struct inst seq[10];
    struct inst *in = &f->b[bi].in[idx];
    int orig = in->d;
    int bits = f->v[orig].bits;
    int width = bits < 32 ? 32 : bits;
    int other = 0;
    int k = constant_operand(f, in, &other);
    int n = 0;
    int x, acc, i, first = 1;
    if (k == 0) {
        seq[0] = mk_inst(G_CALL);
        seq[0].d = orig;
        seq[0].callee = -3;
        seq[0].a = in->a;
        seq[0].b = in->b;
        replace_with_seq(f, bi, idx, seq, 1);
        return;
    }
    if (width != bits) {
        int e = new_vreg(f, K_INT, width);
        seq[n] = mk_inst(G_ANYEXT);
        seq[n].d = e;
        seq[n].a = other;
        n++;
        x = e;
    } else {
        x = other;
    }
    acc = -1;
    for (i = 0; i < 6; i++) {
        int bit = 1 << i;
        int t;
        if ((k & bit) == 0)
            continue;
        t = new_vreg(f, K_INT, width);
        seq[n] = mk_inst(G_SHL);
        seq[n].d = t;
        seq[n].a = x;
        seq[n].imm = i;
        n++;
        if (first) {
            acc = t;
            first = 0;
        } else {
            int s = new_vreg(f, K_INT, width);
            seq[n] = mk_inst(G_ADD);
            seq[n].d = s;
            seq[n].a = acc;
            seq[n].b = t;
            n++;
            acc = s;
        }
    }
    if (width != bits) {
        seq[n] = mk_inst(G_TRUNC);
        seq[n].d = orig;
        seq[n].a = acc;
        n++;
    } else {
        seq[n - 1].d = orig;
    }
    replace_with_seq(f, bi, idx, seq, n);
}

static void apply_lower_ptr(struct func *f, int bi, int idx)
{
    struct inst seq[4];
    struct inst *in = &f->b[bi].in[idx];
    int d = in->d;
    int a = in->a;
    int b = in->b;
    int ia = to_s64(&seq[0], f, a);
    int ib = to_s64(&seq[1], f, b);
    int sum = new_vreg(f, K_INT, 64);
    seq[2] = mk_inst(G_ADD);
    seq[2].d = sum;
    seq[2].a = ia;
    seq[2].b = ib;
    seq[3] = mk_inst(G_INTTOPTR);
    seq[3].d = d;
    seq[3].a = sum;
    replace_with_seq(f, bi, idx, seq, 4);
}

static void apply_libcall(struct func *f, int bi, int idx)
{
    struct inst seq[1];
    struct inst *in = &f->b[bi].in[idx];
    seq[0] = mk_inst(G_CALL);
    seq[0].d = in->d;
    seq[0].callee = -4;
    seq[0].a = in->a;
    replace_with_seq(f, bi, idx, seq, 1);
}

static int legalize_step(void)
{
    int bi, ii;
    for (bi = 0; bi < nfun; bi++) {
        struct func *f = &funs[bi];
        int b;
        for (b = 0; b < f->nb; b++) {
            for (ii = f->b[b].n - 1; ii >= 0; ii--) {
                struct inst *in = &f->b[b].in[ii];
                int act = rule_action(f, in);
                int d_before = in->d;
                int op_before = in->op;
                if (act == A_LEGAL)
                    continue;
                if (act == A_WIDEN) {
                    apply_widen(f, b, ii);
                } else if (act == A_LOWER_PTR) {
                    apply_lower_ptr(f, b, ii);
                } else if (act == A_LOWER_MUL) {
                    apply_lower_mul(f, b, ii);
                } else {
                    apply_libcall(f, b, ii);
                }
                P("legalize: fn %s %s %%%d: %s -> %s\n", f->name, f->b[b].name, d_before,
                  op_names[op_before], action_names[act]);
                legalize_count[act]++;
                return 1;
            }
        }
    }
    return 0;
}

static void stage_legalize(void)
{
    int fi, changed;
    P("=== stage_legalize: the rule table ===\n");
    P("  G_ADD, G_SUB   s32,s64 legal | s8,s16 WidenScalar s32 | ptr Lower\n");
    P("  G_MUL          s64 legal | s8,s16,s32 Lower (shifts and adds, or __mul)\n");
    P("  G_FPTOSI       Libcall __fixdfsi\n");
    P("  everything else legal\n");
    P("  order: from the bottom of each block up, restarting at the top after every\n");
    P("  rewrite, so the rules compose\n\n");
    do {
        changed = legalize_step();
        if (changed) {
            for (fi = 0; fi < nfun; fi++) {
                print_func(&funs[fi]);
                P("\n");
            }
        }
    } while (changed);
    P("legalize: widen=%d lower=%d libcall=%d\n\n", legalize_count[A_WIDEN],
      legalize_count[A_LOWER_PTR] + legalize_count[A_LOWER_MUL],
      legalize_count[A_LIBCALL]);
}

/* ------------------------------------------------------------------------------------------
 * stage_banks: RegBankSelect. A mapping is a bank for the result and one bank for the
 * uses; the Fast mode takes the first mapping, the Greedy mode the cheapest one after
 * charging a copy for every use that is in another bank.
 * ---------------------------------------------------------------------------------------- */

struct mapping {
    int def, a, b, cost;
};

static void add_map(struct mapping *out, int *n, int def, int a, int b, int cost)
{
    out[*n].def = def;
    out[*n].a = a;
    out[*n].b = b;
    out[*n].cost = cost;
    *n = *n + 1;
}

struct map_spec {
    int def, a, b, cost;
};

/* X86-like default mappings: arithmetic defaults to the narrow bank, a phi defaults
   to the bank the calling convention returns values in, and a constant has one home.
   Greedy mode ignores the order and picks the entry with the lowest total cost. */
static const struct map_spec bank_maps[][3] = {
    [G_CONSTANT] = {{BANK_SGPR, BANK_SGPR, BANK_SGPR, 0}},
    [G_LOAD] = {{BANK_GPR, BANK_GPR, BANK_GPR, 0}},
    [G_STORE] = {{BANK_SGPR, BANK_SGPR, BANK_GPR, 0}},
    [G_ADD] = {{BANK_SGPR, BANK_SGPR, BANK_SGPR, 1},
               {BANK_GPR, BANK_GPR, BANK_GPR, 0}},
    [G_SUB] = {{BANK_SGPR, BANK_SGPR, BANK_SGPR, 1},
               {BANK_GPR, BANK_GPR, BANK_GPR, 0}},
    [G_MUL] = {{BANK_SGPR, BANK_SGPR, BANK_SGPR, 1},
               {BANK_GPR, BANK_GPR, BANK_GPR, 0}},
    [G_SHL] = {{BANK_SGPR, BANK_SGPR, BANK_SGPR, 1},
               {BANK_GPR, BANK_GPR, BANK_GPR, 0}},
    [G_FDIV] = {{BANK_FPR, BANK_FPR, BANK_FPR, 0}},
    [G_FPTOSI] = {{BANK_GPR, BANK_FPR, BANK_GPR, 0}},
    [G_ICMP] = {{BANK_GPR, BANK_SGPR, BANK_SGPR, 1},
                {BANK_GPR, BANK_GPR, BANK_GPR, 0}},
    [G_ANYEXT] = {{BANK_SGPR, BANK_SGPR, BANK_SGPR, 1},
                  {BANK_GPR, BANK_GPR, BANK_GPR, 0}},
    [G_TRUNC] = {{BANK_SGPR, BANK_SGPR, BANK_SGPR, 1},
                 {BANK_GPR, BANK_GPR, BANK_GPR, 0}},
    [G_INTTOPTR] = {{BANK_GPR, BANK_GPR, BANK_GPR, 0}},
    [G_PTRTOINT] = {{BANK_GPR, BANK_GPR, BANK_GPR, 0}},
    [G_COPY] = {{BANK_SGPR, BANK_SGPR, BANK_SGPR, 0},
                {BANK_GPR, BANK_GPR, BANK_GPR, 0}},
    [G_PHI] = {{BANK_GPR, BANK_GPR, BANK_GPR, 1},
               {BANK_SGPR, BANK_SGPR, BANK_SGPR, 0}},
    [G_BRCOND] = {{BANK_GPR, BANK_GPR, BANK_GPR, 0}},
    [G_BR] = {{BANK_GPR, BANK_GPR, BANK_GPR, 0}},
    [G_CALL] = {{BANK_GPR, BANK_GPR, BANK_GPR, 0}},
    [G_RET] = {{BANK_GPR, BANK_GPR, BANK_GPR, 0}},
};

static const int bank_map_count[] = {
    [G_CONSTANT] = 1, [G_LOAD] = 1, [G_STORE] = 1, [G_ADD] = 2, [G_SUB] = 2,
    [G_MUL] = 2, [G_SHL] = 2, [G_FDIV] = 1, [G_FPTOSI] = 1, [G_ICMP] = 2,
    [G_ANYEXT] = 2, [G_TRUNC] = 2, [G_INTTOPTR] = 1, [G_PTRTOINT] = 1,
    [G_COPY] = 2, [G_PHI] = 2, [G_BRCOND] = 1, [G_BR] = 1, [G_CALL] = 1,
    [G_RET] = 1,
};

static int bank_for_kind(int kind)
{
    return kind == K_FLOAT ? BANK_FPR : BANK_GPR;
}

static int n_mappings(const struct func *f, const struct inst *in,
                      struct mapping *out)
{
    int n = 0;
    int i;
    for (i = 0; i < bank_map_count[in->op]; i++)
        add_map(out, &n, bank_maps[in->op][i].def, bank_maps[in->op][i].a,
                bank_maps[in->op][i].b, bank_maps[in->op][i].cost);
    if (in->op == G_CONSTANT) {
        int kind = f->v[in->d].kind;
        if (kind == K_FLOAT)
            out[0].def = out[0].a = BANK_FPR;
        else if (kind == K_PTR)
            out[0].def = out[0].a = BANK_GPR;
    }
    if (in->op == G_CALL) {
        if (in->a >= 0)
            out[0].a = bank_for_kind(f->v[in->a].kind);
        if (in->b >= 0)
            out[0].b = bank_for_kind(f->v[in->b].kind);
    }
    return n;
}

static int mismatch_cost(const struct func *f, const struct inst *in,
                         const struct mapping *m)
{
    int cost = 0;
    int i;
    if (in->a >= 0 && f->v[in->a].bank != m->a)
        cost++;
    if (in->b >= 0 && f->v[in->b].bank != m->b)
        cost++;
    if (in->op == G_PHI)
        for (i = 0; i < in->nphi; i++)
            if (f->v[in->phi[i].val].bank != BANK_NONE &&
                f->v[in->phi[i].val].bank != m->def)
                cost++;
    return cost;
}

static struct inst mk_copy(int d, int a)
{
    struct inst in = mk_inst(G_COPY);
    in.d = d;
    in.a = a;
    return in;
}

static void insert_inst(struct func *f, int bi, int at, struct inst in)
{
    struct block *b = &f->b[bi];
    memmove(&b->in[at + 1], &b->in[at], (size_t)(b->n - at) * sizeof(struct inst));
    b->in[at] = in;
    b->n++;
}

static int bank_copies;

/* Add a copy in block bi at at, and return the new register. */
static int make_copy(struct func *f, int bi, int at, int reg, int bank)
{
    int d = new_vreg(f, f->v[reg].kind, f->v[reg].bits);
    f->v[d].bank = bank;
    insert_inst(f, bi, at, mk_copy(d, reg));
    bank_copies++;
    P("  copy: %%%d:%s = G_COPY %%%d:%s (into %s)\n", d, bank_names[bank], reg,
      bank_names[f->v[reg].bank], bank_names[bank]);
    return d;
}

static void run_banks(struct func *f, int greedy)
{
    int bi, ii;
    /* Arguments arrive in the gpr bank, as call lowering puts them there. */
    for (ii = 0; ii < f->nparams; ii++)
        f->v[ii].bank = BANK_GPR;
    for (bi = 0; bi < f->nb; bi++) {
        for (ii = 0; ii < f->b[bi].n; ii++) {
            struct inst *in = &f->b[bi].in[ii];
            struct mapping maps[3];
            int n = n_mappings(f, in, maps);
            int forced = in->d >= 0 ? f->v[in->d].bank : BANK_NONE;
            int best = 0, bestcost = 0, found = 0;
            int k, ins = 0, i;
            for (k = 0; k < n; k++) {
                int c;
                if (forced != BANK_NONE && maps[k].def != forced)
                    continue;
                c = maps[k].cost + mismatch_cost(f, in, &maps[k]);
                if (!found || (greedy && c < bestcost)) {
                    best = k;
                    bestcost = c;
                    found = 1;
                }
            }
            if (in->d >= 0)
                f->v[in->d].bank = maps[best].def;
            if (in->d >= 0)
                P("  map %%%d: %s (%s, cost %d)\n", in->d, op_names[in->op],
                  bank_names[maps[best].def], maps[best].cost);
            else
                P("  map %s (%s)\n", op_names[in->op],
                  bank_names[maps[best].a]);
            /* Repairs shift the instruction right; fetch it again after each. */
            if (in->a >= 0 && f->v[in->a].bank != maps[best].a) {
                int na = make_copy(f, bi, ii + ins, in->a, maps[best].a);
                ins++;
                in = &f->b[bi].in[ii + ins];
                in->a = na;
            }
            if (in->b >= 0 && f->v[in->b].bank != maps[best].b) {
                int nb = make_copy(f, bi, ii + ins, in->b, maps[best].b);
                ins++;
                in = &f->b[bi].in[ii + ins];
                in->b = nb;
            }
            for (i = 0; i < in->nphi; i++) {
                int src = in->phi[i].val;
                int pred = in->phi[i].bb;
                if (f->v[src].bank == BANK_NONE)
                    f->v[src].bank = maps[best].def;
                if (f->v[src].bank != maps[best].def) {
                    int at = f->b[pred].n - 1;
                    in->phi[i].val =
                        make_copy(f, pred, at, src, maps[best].def);
                    in = &f->b[bi].in[ii + ins];
                }
            }
            ii += ins;
        }
    }
}

static struct func bank_saved[MAX_FUNS];

static void stage_banks(void)
{
    int i;
    memcpy(bank_saved, funs, sizeof funs);
    P("=== stage_banks: RegBankSelect, Fast mode ===\n");
    bank_copies = 0;
    for (i = 0; i < nfun; i++)
        run_banks(&funs[i], 0);
    P("fast: %d copies\n\n", bank_copies);
    memcpy(funs, bank_saved, sizeof funs);
    P("=== stage_banks: RegBankSelect, Greedy mode ===\n");
    bank_copies = 0;
    for (i = 0; i < nfun; i++)
        run_banks(&funs[i], 1);
    P("greedy: %d copies\n\n", bank_copies);
    P("=== stage_banks: after register bank selection ===\n");
    for (i = 0; i < nfun; i++) {
        print_func(&funs[i]);
        P("\n");
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_select: a pattern table from legal gMIR to the made-up register machine.
 * ---------------------------------------------------------------------------------------- */

static int selected_count;

static void reg_text(const struct func *f, int r, char *out, size_t size)
{
    const char *p = "g";
    if (f->v[r].bank == BANK_SGPR)
        p = "s";
    else if (f->v[r].bank == BANK_FPR)
        p = "f";
    snprintf(out, size, "%s%d", p, r);
}

static void print_selected(const struct func *f)
{
    int bi, ii;
    P("fn %s:\n", f->name);
    for (bi = 0; bi < f->nb; bi++) {
        P("  %s:\n", f->b[bi].name);
        for (ii = 0; ii < f->b[bi].n; ii++) {
            const struct inst *in = &f->b[bi].in[ii];
            char d[8], a[8], b[8];
            if (in->d >= 0)
                reg_text(f, in->d, d, sizeof d);
            else
                strcpy(d, "-");
            if (in->a >= 0)
                reg_text(f, in->a, a, sizeof a);
            else
                strcpy(a, "-");
            if (in->b >= 0)
                reg_text(f, in->b, b, sizeof b);
            else
                strcpy(b, "-");
            P("    %-5s ", top_names[in->target]);
            switch (in->target) {
            case T_MOVI:
                P("%s, %lld", d, in->imm);
                break;
            case T_MOVF: {
                double v;
                memcpy(&v, &in->imm, sizeof v);
                P("%s, %.1f", d, v);
                break;
            }
            case T_MOV:
                P("%s, %s", d, a);
                break;
            case T_ANDI:
                P("%s, %s, %lld", d, a, in->imm);
                break;
            case T_LD:
                P("%s, [%s]", d, a);
                break;
            case T_ST:
                P("%s, [%s]", a, b);
                break;
            case T_BRC:
                P("%s, %s, %s", a, f->b[in->bb1].name, f->b[in->bb2].name);
                break;
            case T_BR:
                P("%s", f->b[in->bb1].name);
                break;
            case T_PHI:
                P("%s", d);
                for (int i = 0; i < in->nphi; i++) {
                    char v[8];
                    reg_text(f, in->phi[i].val, v, sizeof v);
                    P(", [%s, %s]", v, f->b[in->phi[i].bb].name);
                }
                break;
            case T_CALL: {
                char x[8], y[8];
                if (in->a >= 0)
                    reg_text(f, in->a, x, sizeof x);
                else
                    strcpy(x, "-");
                if (in->b >= 0)
                    reg_text(f, in->b, y, sizeof y);
                else
                    strcpy(y, "-");
                if (in->callee == -1)
                    P("print_int, %s", x);
                else if (in->callee == -2)
                    P("print_str, \"Hello, world!\\n\"");
                else if (in->callee == -3)
                    P("__mul, %s, %s -> %s", x, y, d);
                else if (in->callee == -4)
                    P("__fixdfsi, %s -> %s", x, d);
                else
                    P("%s, %s -> %s", funs[in->callee].name, x, d);
                break;
            }
            case T_RET:
                if (in->a >= 0)
                    P("%s", a);
                break;
            default:
                P("%s, %s, %s", d, a, b);
                break;
            }
            P("\n");
        }
    }
}

static int select_op(const struct func *f, const struct inst *in)
{
    static const int table[] = {
        T_MOVI, T_LD, T_ST, T_ADD, T_SUB, T_MUL, T_SHL, T_DIVF, T_MOV,
        T_CMPLT, T_MOV, T_MOV, T_MOV, T_MOV, T_MOV, T_PHI, T_BRC, T_BR,
        T_CALL, T_RET
    };
    int t = table[in->op];
    if (in->op == G_CONSTANT && f->v[in->d].kind == K_FLOAT)
        t = T_MOVF;
    if (in->op == G_TRUNC && f->v[in->d].bits < 32)
        t = T_ANDI;
    return t;
}

static void stage_select(void)
{
    int fi, bi, ii;
    P("=== stage_select: selected target code ===\n");
    for (fi = 0; fi < nfun; fi++) {
        struct func *f = &funs[fi];
        for (bi = 0; bi < f->nb; bi++)
            for (ii = 0; ii < f->b[bi].n; ii++) {
                struct inst *in = &f->b[bi].in[ii];
                in->target = select_op(f, in);
                if (in->op == G_TRUNC && in->target == T_ANDI)
                    in->imm = f->v[in->d].bits == 8 ? 0xff : 0xffff;
                selected_count++;
            }
        print_selected(f);
        P("\n");
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_run: interpret the selected code.
 * ---------------------------------------------------------------------------------------- */

static int64_t memory[MEM_SLOTS];
static unsigned long long executed;

static double as_double(int64_t bits)
{
    double v;
    memcpy(&v, &bits, sizeof v);
    return v;
}

static int64_t from_double(double v)
{
    int64_t bits;
    memcpy(&bits, &v, sizeof bits);
    return bits;
}

static int64_t run_fn(int fi, int64_t arg)
{
    struct func *f = &funs[fi];
    int64_t vals[MAX_VALS];
    int block = 0;
    int prev = -1;
    int pc = 0;
    memset(vals, 0, sizeof vals);
    if (f->nparams > 0)
        vals[0] = arg;
    for (;;) {
        struct inst *in = &f->b[block].in[pc];
        int64_t *v = vals;
        executed++;
        /* Every target opcode has a case; the implicit no-match edge is unreachable. */
        switch (in->target) { // GCOVR_EXCL_BR_LINE
        case T_MOVI:
        case T_MOVF:
            v[in->d] = in->imm;
            pc++;
            break;
        case T_MOV:
            v[in->d] = v[in->a];
            pc++;
            break;
        case T_ADD:
            v[in->d] = v[in->a] + v[in->b];
            pc++;
            break;
        case T_SUB:
            v[in->d] = v[in->a] - v[in->b];
            pc++;
            break;
        case T_MUL:
            v[in->d] = v[in->a] * v[in->b];
            pc++;
            break;
        case T_SHL:
            v[in->d] = v[in->a] << in->imm;
            pc++;
            break;
        case T_DIVF:
            v[in->d] = from_double(as_double(v[in->a]) / as_double(v[in->b]));
            pc++;
            break;
        case T_CMPLT:
            v[in->d] = v[in->a] < v[in->b];
            pc++;
            break;
        case T_ANDI:
            v[in->d] = v[in->a] & in->imm;
            pc++;
            break;
        case T_LD:
            v[in->d] = memory[(v[in->a] - MEM_BASE) / 8];
            pc++;
            break;
        case T_ST:
            memory[(v[in->b] - MEM_BASE) / 8] = v[in->a];
            pc++;
            break;
        case T_BRC:
            prev = block;
            block = v[in->a] != 0 ? in->bb1 : in->bb2;
            pc = 0;
            break;
        case T_BR:
            prev = block;
            block = in->bb1;
            pc = 0;
            break;
        case T_PHI: {
            int i;
            for (i = 0; i < in->nphi; i++)
                if (in->phi[i].bb == prev)
                    v[in->d] = v[in->phi[i].val];
            pc++;
            break;
        }
        case T_CALL:
            if (in->callee == -1) {
                printf("%lld\n", (long long)v[in->a]);
                pc++;
            } else if (in->callee == -2) {
                fputs(STR_HELLO, stdout);
                pc++;
            } else if (in->callee == -3) {
                v[in->d] = v[in->a] * v[in->b];
                pc++;
            } else if (in->callee == -4) {
                v[in->d] = (int64_t)as_double(v[in->a]);
                pc++;
            } else {
                v[in->d] = run_fn(in->callee, v[in->a]);
                pc++;
            }
            break;
        case T_RET:
            return in->a >= 0 ? v[in->a] : 0;
        // GCOVR_EXCL_START: stage_select gives every instruction a target opcode
        default:
            fprintf(stderr, "bad target opcode\n");
            exit(1);
        // GCOVR_EXCL_STOP
        }
    }
}

static void stage_run(void)
{
    (void)run_fn(nfun - 1, 0);
    P("=== stage_run ===\n");
    P("  executed %llu target instructions\n", executed);
    P("  legalize: widen=%d lower=%d libcall=%d\n", legalize_count[A_WIDEN],
      legalize_count[A_LOWER_PTR] + legalize_count[A_LOWER_MUL],
      legalize_count[A_LIBCALL]);
    P("  bank copies: %d\n", bank_copies);
    P("  instructions selected: %d\n", selected_count);
}

/* ------------------------------------------------------------------------------------------
 * The two extra examples.
 * ---------------------------------------------------------------------------------------- */

static void example_legalize(void)
{
    int a, b, c, d, ten, e, t, t32, f1, f2, q, qi, base, off, p, one, m, m32;
    int two, w, w32, s1, s2;
    int a16, b16, c16, c16_32, big, big1, big2;
    start_fun("main", 0);
    a = e_const(K_INT, 8, 100);
    b = e_const(K_INT, 8, 20);
    c = e_bin(G_ADD, K_INT, 8, a, b);
    d = e_const(K_INT, 8, 7);
    ten = e_const(K_INT, 8, 10);
    e = e_bin(G_MUL, K_INT, 8, d, ten);
    t = e_bin(G_SUB, K_INT, 8, c, e);
    two = e_const(K_INT, 8, 2);
    w = e_bin(G_MUL, K_INT, 8, two, t);
    t32 = e_un(G_ANYEXT, K_INT, 32, t);
    w32 = e_un(G_ANYEXT, K_INT, 32, w);
    a16 = e_const(K_INT, 16, 300);
    b16 = e_const(K_INT, 16, 200);
    c16 = e_bin(G_ADD, K_INT, 16, a16, b16);
    c16_32 = e_un(G_ANYEXT, K_INT, 32, c16);
    big = e_const(K_INT, 8, 40);
    big1 = e_bin(G_MUL, K_INT, 8, t, big);
    big2 = e_bin(G_MUL, K_INT, 8, big, t);
    f1 = e_constf(10.0, 64);
    f2 = e_constf(4.0, 64);
    q = e_bin(G_FDIV, K_FLOAT, 64, f1, f2);
    qi = e_un(G_FPTOSI, K_INT, 32, q);
    base = e_const(K_PTR, 64, MEM_BASE);
    off = e_const(K_INT, 32, 8);
    p = e_bin(G_ADD, K_PTR, 64, base, off);
    one = e_const(K_INT, 64, 1);
    e_store(one, p);
    m = e_un(G_LOAD, K_INT, 64, p);
    m32 = e_un(G_TRUNC, K_INT, 32, m);
    s1 = e_bin(G_ADD, K_INT, 32, t32, qi);
    s2 = e_bin(G_ADD, K_INT, 32, s1, m32);
    s2 = e_bin(G_ADD, K_INT, 32, s2, w32);
    s2 = e_bin(G_ADD, K_INT, 32, s2, c16_32);
    e_call1(-1, s2);
    e_ret(-1);
    (void)big1;
    (void)big2;
}

static void example_banks(void)
{
    int base, n2048, n, two, m, p, n42, r;
    start_fun("main", 0);
    base = e_const(K_PTR, 64, MEM_BASE);
    n2048 = e_const(K_INT, 64, 2048);
    e_store(n2048, base);
    n = e_un(G_LOAD, K_INT, 64, base);
    two = e_const(K_INT, 64, 2);
    m = e_bin(G_MUL, K_INT, 64, n, two);
    p = e_un(G_INTTOPTR, K_PTR, 64, m);
    n42 = e_const(K_INT, 64, 42);
    e_store(n42, base);
    r = e_un(G_LOAD, K_INT, 64, p);
    e_call1(-1, r);
    e_ret(-1);
}

int main(int argc, char **argv)
{
    const char *name;
    if (argc < 2) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }
    name = argv[1];
    if (strcmp(name, "hello") == 0)
        example_hello();
    else if (strcmp(name, "arithmetic") == 0)
        example_arithmetic();
    else if (strcmp(name, "branch") == 0)
        example_branch();
    else if (strcmp(name, "loop") == 0)
        example_loop();
    else if (strcmp(name, "call") == 0)
        example_call();
    else if (strcmp(name, "legalize") == 0)
        example_legalize();
    else if (strcmp(name, "banks") == 0)
        example_banks();
    else {
        fprintf(stderr, "unknown example: %s\n", name);
        return 2;
    }
    stage_mir();
    stage_legalize();
    stage_banks();
    stage_select();
    stage_run();
    return 0;
}
