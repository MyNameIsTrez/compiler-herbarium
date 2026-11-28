/*
 * rustc: a cut-down version of the NLL borrow checker in rustc.
 *
 * rustc checks references by solving regions as a graph problem, not by writing rules over
 * facts. Type checking turns the program into a few hundred outlives constraints of the form
 * `'a: 'b` ("'a outlives 'b"). The constraint graph is condensed into strongly connected
 * components, the SCCs are put in dependency order, and every region's set of live CFG points
 * is computed once, by unioning the sets of its successors. Nothing is iterated to a fixpoint
 * over rules: the condensation makes one pass enough.
 *
 * Loans (the actual `&` and `&mut` borrows) are a second, separate analysis. A loan is issued
 * at a `Ref` statement and stays in scope while its region contains the CFG point, which gives
 * each loan one kill point. A forward may-analysis over the CFG carries the set of loans in
 * scope and checks every access against it. A two-phase borrow is split in two: at the `Ref`
 * it only *reserves* the place, which is compatible with reads, and the first later use of the
 * temporary *activates* it, after which it is a full mutable borrow.
 *
 * This entry skips Rust, the type checker, MIR building, drop elaboration, closures and all of
 * the diagnostics. Each example is a hand-built MIR body, so the stages below start where
 * rustc's borrow checker starts. It prints the program's output on stdout and the intermediate
 * form after each stage on stderr. No machine code is generated, so code.bin is ignored.
 *
 * Usage: ./a.out <example> [code.bin]
 *
 * Stages (one run per function, so the dump groups them by function):
 *   stage_mir         print the hand-built MIR: locals, basic blocks, statements, terminators
 *   stage_constraints collect the universal regions, the outlives constraints with their
 *                     categories, the loans, and the liveness of region-carrying locals
 *   stage_regions     condense the constraint graph into SCCs, order them, seed each region
 *                     with its live points, propagate once in that order, run the type tests
 *   stage_loans       resolve two-phase reservations into activations, find each loan's kill
 *                     point from region containment, walk the CFG forward for the live loans
 *                     and report conflicts
 *   stage_check       report accept or reject per borrow, then the verdict for the function
 *   stage_run         run an accepted program on a small interpreter (not part of rustc)
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define MAXST 48     /* statements per function */
#define MAXPT 64     /* CFG points per function (statements plus terminators) */
#define MAXBB 16     /* basic blocks per function */
#define MAXLOCAL 40  /* locals per function */
#define MAXREG 40    /* region variables per function */
#define MAXCON 64    /* outlives constraints per function */
#define MAXLOAN 16   /* loans per function */
#define MAXTEST 8    /* type tests per function */
#define MAXFUNC 4    /* functions per program */
#define MAXDEPTH 8   /* interpreter call depth */

typedef uint64_t bits;

enum ltype { LT_INT, LT_REF };

struct local {
    const char *name;
    const char *var; /* the source variable it stands for, or NULL */
    enum ltype ty;
    int region;      /* for a reference: its region variable */
    int mut;
};

struct place {
    int local;
    int deref; /* 1 for `*_x` */
};

enum rv { RV_INT, RV_COPY, RV_ADD, RV_SUB, RV_MUL, RV_LT, RV_REF, RV_REREF };
enum skind { S_LIVE, S_DEAD, S_ASSIGN };

struct stmt {
    enum skind kind;
    struct place dst;
    enum rv rv;
    struct place a, b;
    long k;
    int two_phase; /* RV_REF: this is a two-phase reservation */
    int mut;
};

enum tkind { TK_GOTO, TK_SWITCH, TK_CALL, TK_RETURN };
enum builtin { BI_NONE, BI_PRINT_INT, BI_PRINT_STR, BI_PUSH };

struct block {
    int first;  /* first statement in func.st */
    int nstmt;
    enum tkind term;
    int target, target2; /* goto target, switch true/false target, call return block */
    int cond;
    int callee;          /* TK_CALL: function index, or -1 for a builtin */
    int builtin;
    int dest;            /* TK_CALL: destination local, or -1 */
    int arg;             /* TK_CALL: the one argument, or -1 */
    int arg2;            /* TK_CALL: the second argument of push, or -1 */
    int callreg;         /* TK_CALL: region of the callee parameter, or -1 */
    const char *str;     /* BI_PRINT_STR */
};

struct func {
    const char *name;
    struct local loc[MAXLOCAL];
    char namebuf[MAXLOCAL][8];
    int nloc;
    const char *regname[MAXREG];
    char regbuf[MAXREG][10];
    int nreg;
    struct block bb[MAXBB];
    int nbb;
    struct stmt st[MAXST];
    int nst;
    int pbase[MAXBB];
    int npoints;
    int pbb[MAXPT];   /* point -> block */
    int pidx[MAXPT];  /* point -> index inside the block */
    int psucc[MAXPT][2];
    int nsucc[MAXPT];
    struct tdecl {
        int local; /* a reference local, or -1 for a plain int */
        int sup;   /* the region its type must outlive */
    } td[4];
    int ntd;
};

struct program {
    struct func f[MAXFUNC];
    int nfunc;
};

/* ------------------------------------------------------------------------------------------
 * Building the hand-written MIR
 * ---------------------------------------------------------------------------------------- */
static struct func *fnew(struct program *p, const char *name)
{
    struct func *f = &p->f[p->nfunc++];
    memset(f, 0, sizeof *f);
    f->name = name;
    f->regname[0] = "'static"; /* the universal region, live at every point */
    f->nreg = 1;
    return f;
}

static int lnew(struct func *f, enum ltype ty, int region, const char *var)
{
    int n = f->nloc++;
    snprintf(f->namebuf[n], sizeof f->namebuf[n], "_%d", n);
    f->loc[n].name = f->namebuf[n];
    f->loc[n].var = var;
    f->loc[n].ty = ty;
    f->loc[n].region = region;
    return n;
}

static int lref(struct func *f, const char *var, int mut, int region)
{
    int n = lnew(f, LT_REF, region, var);
    f->loc[n].mut = mut;
    return n;
}

static int rnew(struct func *f, const char *name)
{
    int r = f->nreg++;
    f->regname[r] = name;
    return r;
}

static int rauto(struct func *f, char kind)
{
    int r = f->nreg++;
    snprintf(f->regbuf[r], sizeof f->regbuf[r], "'%c%d", kind, r);
    f->regname[r] = f->regbuf[r];
    return r;
}

static int bnew(struct func *f)
{
    int b = f->nbb++;
    f->bb[b].first = 0;
    f->bb[b].term = TK_RETURN;
    f->bb[b].target = -1;
    f->bb[b].target2 = -1;
    f->bb[b].dest = -1;
    f->bb[b].arg = -1;
    f->bb[b].arg2 = -1;
    f->bb[b].callreg = -1;
    f->bb[b].callee = -1;
    return b;
}

static struct stmt *snew(struct func *f, int bb)
{
    struct stmt *s = &f->st[f->nst++];
    memset(s, 0, sizeof *s);
    s->dst.local = -1;
    s->a.local = -1;
    s->b.local = -1;
    f->bb[bb].nstmt++;
    return s;
}

static void s_live(struct func *f, int bb, int l)
{
    struct stmt *s = snew(f, bb);
    s->kind = S_LIVE;
    s->dst.local = l;
}

static void s_dead(struct func *f, int bb, int l)
{
    struct stmt *s = snew(f, bb);
    s->kind = S_DEAD;
    s->dst.local = l;
}

static void s_int(struct func *f, int bb, int dst, long k)
{
    struct stmt *s = snew(f, bb);
    s->kind = S_ASSIGN;
    s->dst.local = dst;
    s->rv = RV_INT;
    s->k = k;
}

static void s_copy(struct func *f, int bb, int dst, int src)
{
    struct stmt *s = snew(f, bb);
    s->kind = S_ASSIGN;
    s->dst.local = dst;
    s->rv = RV_COPY;
    s->a.local = src;
}

static void s_deref(struct func *f, int bb, int dst, int src)
{
    struct stmt *s = snew(f, bb);
    s->kind = S_ASSIGN;
    s->dst.local = dst;
    s->rv = RV_COPY;
    s->a.local = src;
    s->a.deref = 1;
}

static void s_bin(struct func *f, int bb, int dst, enum rv rv, int a, int b)
{
    struct stmt *s = snew(f, bb);
    s->kind = S_ASSIGN;
    s->dst.local = dst;
    s->rv = rv;
    s->a.local = a;
    s->b.local = b;
}

static void s_ref(struct func *f, int bb, int dst, int src, int mut, int two_phase)
{
    struct stmt *s = snew(f, bb);
    s->kind = S_ASSIGN;
    s->dst.local = dst;
    s->rv = RV_REF;
    s->a.local = src;
    s->mut = mut;
    s->two_phase = two_phase;
}

static void s_reref(struct func *f, int bb, int dst, int src)
{
    struct stmt *s = snew(f, bb);
    s->kind = S_ASSIGN;
    s->dst.local = dst;
    s->rv = RV_REREF;
    s->a.local = src;
}

static void t_goto(struct func *f, int bb, int target)
{
    f->bb[bb].term = TK_GOTO;
    f->bb[bb].target = target;
}

static void t_switch(struct func *f, int bb, int cond, int nonzero, int zero)
{
    f->bb[bb].term = TK_SWITCH;
    f->bb[bb].cond = cond;
    f->bb[bb].target = nonzero;
    f->bb[bb].target2 = zero;
}

static void t_call(struct func *f, int bb, int callee, int builtin, int arg, int dest, int next,
                   const char *str)
{
    f->bb[bb].term = TK_CALL;
    f->bb[bb].callee = callee;
    f->bb[bb].builtin = builtin;
    f->bb[bb].arg = arg;
    f->bb[bb].dest = dest;
    f->bb[bb].target = next;
    f->bb[bb].str = str;
}

/* A call that passes a reference: the callee parameter gets its own region, seeded at the call
 * point, so the argument's region has to outlive the call. */
static void t_call_ref(struct func *f, int bb, int callee, int arg, int dest, int next)
{
    t_call(f, bb, callee, BI_NONE, arg, dest, next, NULL);
    f->bb[bb].callreg = rauto(f, 'p');
}

static void t_push(struct func *f, int bb, int ref, int val, int dest, int next)
{
    t_call(f, bb, -1, BI_PUSH, ref, dest, next, NULL);
    f->bb[bb].arg2 = val;
    f->bb[bb].callreg = rauto(f, 'p');
}

static void t_return(struct func *f, int bb)
{
    f->bb[bb].term = TK_RETURN;
}

/* ------------------------------------------------------------------------------------------
 * The examples, lowered by hand
 * ---------------------------------------------------------------------------------------- */
static void build_hello(struct program *p)
{
    struct func *f = fnew(p, "main");
    int z = lnew(f, LT_INT, 0, NULL);
    int b0 = bnew(f);
    int b1 = bnew(f);
    t_call(f, b0, -1, BI_PRINT_STR, -1, -1, b1, "Hello, world!");
    s_int(f, b1, z, 0);
    t_return(f, b1);
}

static void build_arithmetic(struct program *p)
{
    struct func *f = fnew(p, "main");
    int z = lnew(f, LT_INT, 0, NULL);
    int a = lnew(f, LT_INT, 0, "a");
    int b = lnew(f, LT_INT, 0, "b");
    int c = lnew(f, LT_INT, 0, "c");
    int d = lnew(f, LT_INT, 0, "d");
    int t1 = lnew(f, LT_INT, 0, NULL);
    int t2 = lnew(f, LT_INT, 0, NULL);
    int t3 = lnew(f, LT_INT, 0, NULL);
    int b0 = bnew(f);
    int b1 = bnew(f);
    s_int(f, b0, a, 2);
    s_int(f, b0, b, 3);
    s_bin(f, b0, t1, RV_ADD, a, b);
    s_int(f, b0, c, 4);
    s_bin(f, b0, t2, RV_MUL, t1, c);
    s_int(f, b0, d, 6);
    s_bin(f, b0, t3, RV_SUB, t2, d);
    t_call(f, b0, -1, BI_PRINT_INT, t3, -1, b1, NULL);
    s_int(f, b1, z, 0);
    t_return(f, b1);
}

static void build_branch(struct program *p)
{
    struct func *f = fnew(p, "main");
    int z = lnew(f, LT_INT, 0, NULL);
    int a = lnew(f, LT_INT, 0, "a");
    int b = lnew(f, LT_INT, 0, "b");
    int c = lnew(f, LT_INT, 0, NULL);
    int b0 = bnew(f);
    int b1 = bnew(f);
    int b2 = bnew(f);
    int b3 = bnew(f);
    s_int(f, b0, a, 3);
    s_int(f, b0, b, 5);
    s_bin(f, b0, c, RV_LT, a, b);
    t_switch(f, b0, c, b1, b2);
    t_call(f, b1, -1, BI_PRINT_INT, b, -1, b3, NULL);
    t_call(f, b2, -1, BI_PRINT_INT, a, -1, b3, NULL);
    s_int(f, b3, z, 0);
    t_return(f, b3);
}

static void build_loop(struct program *p)
{
    struct func *f = fnew(p, "main");
    int z = lnew(f, LT_INT, 0, NULL);
    int sum = lnew(f, LT_INT, 0, "sum");
    int iv = lnew(f, LT_INT, 0, "i");
    int c = lnew(f, LT_INT, 0, NULL);
    int t1 = lnew(f, LT_INT, 0, NULL);
    int t2 = lnew(f, LT_INT, 0, NULL);
    int one = lnew(f, LT_INT, 0, NULL);
    int b0 = bnew(f);
    int b1 = bnew(f);
    int b2 = bnew(f);
    int b3 = bnew(f);
    int b4 = bnew(f);
    s_int(f, b0, sum, 0);
    s_int(f, b0, iv, 1);
    t_goto(f, b0, b1);
    s_int(f, b1, t2, 11);
    s_bin(f, b1, c, RV_LT, iv, t2);
    t_switch(f, b1, c, b2, b3);
    s_bin(f, b2, t1, RV_ADD, sum, iv);
    s_copy(f, b2, sum, t1);
    s_int(f, b2, one, 1);
    s_bin(f, b2, t2, RV_ADD, iv, one);
    s_copy(f, b2, iv, t2);
    t_goto(f, b2, b1);
    t_call(f, b3, -1, BI_PRINT_INT, sum, -1, b4, NULL);
    s_int(f, b4, z, 0);
    t_return(f, b4);
}


static void build_call(struct program *p)
{
    struct func *m = fnew(p, "main");
    int mz = lnew(m, LT_INT, 0, NULL);
    int a = lnew(m, LT_INT, 0, "a");
    int reg2 = rnew(m, "'2");
    int reg3 = rnew(m, "'3");
    int r2 = lref(m, NULL, 0, reg2);
    int r3 = lref(m, NULL, 0, reg3);
    int mres = lnew(m, LT_INT, 0, NULL);
    int mb0 = bnew(m);
    int mb1 = bnew(m);
    int mb2 = bnew(m);
    s_live(m, mb0, r2);
    s_int(m, mb0, a, 5);
    s_ref(m, mb0, r2, a, 0, 0);
    s_live(m, mb0, r3);
    s_reref(m, mb0, r3, r2);
    s_copy(m, mb0, r2, r3);
    t_call_ref(m, mb0, 1, r2, mres, mb1);
    t_call(m, mb1, -1, BI_PRINT_INT, mres, -1, mb2, NULL);
    s_int(m, mb2, mz, 0);
    s_dead(m, mb2, r3);
    s_dead(m, mb2, r2);
    t_return(m, mb2);

    struct func *f = fnew(p, "fact");
    int z = lnew(f, LT_INT, 0, NULL);
    int pa = rnew(f, "'a");
    int n = lref(f, "n", 0, pa);
    int nv = lnew(f, LT_INT, 0, NULL);
    int res = lnew(f, LT_INT, 0, "res");
    int iv = lnew(f, LT_INT, 0, "i");
    int one = lnew(f, LT_INT, 0, NULL);
    int c = lnew(f, LT_INT, 0, NULL);
    int t1 = lnew(f, LT_INT, 0, NULL);
    int t2 = lnew(f, LT_INT, 0, NULL);
    int b0 = bnew(f);
    int b1 = bnew(f);
    int b2 = bnew(f);
    int b3 = bnew(f);
    s_live(f, b0, n);
    s_deref(f, b0, nv, n);
    s_int(f, b0, res, 1);
    s_int(f, b0, iv, 1);
    t_goto(f, b0, b1);
    s_bin(f, b1, c, RV_LT, nv, iv);
    t_switch(f, b1, c, b3, b2);
    s_bin(f, b2, t1, RV_MUL, res, iv);
    s_copy(f, b2, res, t1);
    s_int(f, b2, one, 1);
    s_bin(f, b2, t2, RV_ADD, iv, one);
    s_copy(f, b2, iv, t2);
    t_goto(f, b2, b1);
    s_copy(f, b3, z, res);
    s_dead(f, b3, n);
    t_return(f, b3);
    f->td[f->ntd].local = n;
    f->td[f->ntd].sup = pa;
    f->ntd++;
}

static void build_two_phase(struct program *p)
{
    struct func *f = fnew(p, "main");
    int z = lnew(f, LT_INT, 0, NULL);
    int v = lnew(f, LT_INT, 0, "v");
    int r2 = rnew(f, "'2");
    int r3 = rnew(f, "'3");
    int r4 = rnew(f, "'4");
    int m = lref(f, NULL, 1, r2);
    int s1 = lref(f, NULL, 0, r3);
    int s2 = lref(f, NULL, 0, r4);
    int len = lnew(f, LT_INT, 0, NULL);
    int res = lnew(f, LT_INT, 0, NULL);
    int b0 = bnew(f);
    int b1 = bnew(f);
    int b2 = bnew(f);
    s_live(f, b0, m);
    s_int(f, b0, v, 0);
    s_ref(f, b0, m, v, 1, 1);
    s_live(f, b0, s1);
    s_ref(f, b0, s1, v, 0, 0);
    s_live(f, b0, s2);
    s_copy(f, b0, s2, s1);
    s_deref(f, b0, len, s2);
    s_dead(f, b0, s2);
    s_dead(f, b0, s1);
    t_push(f, b0, m, len, res, b1);
    s_deref(f, b1, len, m);
    t_call(f, b1, -1, BI_PRINT_INT, len, -1, b2, NULL);
    s_int(f, b2, z, 0);
    s_dead(f, b2, m);
    t_return(f, b2);
    f->td[f->ntd].local = -1;
    f->td[f->ntd].sup = 0;
    f->ntd++;

    struct func *g = fnew(p, "main_rejected");
    int gz = lnew(g, LT_INT, 0, NULL);
    int gv = lnew(g, LT_INT, 0, "v");
    int gr2 = rnew(g, "'2");
    int gr3 = rnew(g, "'3");
    int gm = lref(g, NULL, 1, gr2);
    int gs1 = lref(g, NULL, 0, gr3);
    int glen = lnew(g, LT_INT, 0, NULL);
    int gres = lnew(g, LT_INT, 0, NULL);
    int gx = lnew(g, LT_INT, 0, NULL);
    int gb0 = bnew(g);
    int gb1 = bnew(g);
    int gb2 = bnew(g);
    s_live(g, gb0, gm);
    s_int(g, gb0, gv, 0);
    s_ref(g, gb0, gm, gv, 1, 1);
    s_live(g, gb0, gs1);
    s_ref(g, gb0, gs1, gv, 0, 0);
    s_deref(g, gb0, glen, gs1);
    t_push(g, gb0, gm, glen, gres, gb1);
    s_deref(g, gb1, gx, gs1);
    t_call(g, gb1, -1, BI_PRINT_INT, gx, -1, gb2, NULL);
    s_int(g, gb2, gz, 0);
    s_dead(g, gb2, gs1);
    s_dead(g, gb2, gm);
    t_return(g, gb2);

    struct func *h = fnew(p, "main_unused");
    int hz = lnew(h, LT_INT, 0, NULL);
    int hv = lnew(h, LT_INT, 0, "v");
    int hr = rnew(h, "'2");
    int hm = lref(h, NULL, 1, hr);
    int hb0 = bnew(h);
    int hb1 = bnew(h);
    s_live(h, hb0, hm);
    s_int(h, hb0, hv, 0);
    s_ref(h, hb0, hm, hv, 1, 1);
    t_goto(h, hb0, hb1);
    s_int(h, hb1, hz, 0);
    s_dead(h, hb1, hm);
    t_return(h, hb1);
}

static void build_nll_loop(struct program *p)
{
    struct func *f = fnew(p, "main");
    int z = lnew(f, LT_INT, 0, NULL);
    int sum = lnew(f, LT_INT, 0, "sum");
    int iv = lnew(f, LT_INT, 0, "i");
    int c = lnew(f, LT_INT, 0, NULL);
    int t1 = lnew(f, LT_INT, 0, NULL);
    int t2 = lnew(f, LT_INT, 0, NULL);
    int one = lnew(f, LT_INT, 0, NULL);
    int r6 = rnew(f, "'6");
    int r = lref(f, NULL, 0, r6);
    int b0 = bnew(f);
    int b1 = bnew(f);
    int b2 = bnew(f);
    int b3 = bnew(f);
    int b4 = bnew(f);
    s_int(f, b0, sum, 0);
    s_int(f, b0, iv, 1);
    t_goto(f, b0, b1);
    s_int(f, b1, t2, 4);
    s_bin(f, b1, c, RV_LT, iv, t2);
    t_switch(f, b1, c, b2, b3);
    s_live(f, b2, r);
    s_ref(f, b2, r, iv, 0, 0);
    s_deref(f, b2, t1, r);
    s_bin(f, b2, sum, RV_ADD, sum, t1);
    s_dead(f, b2, r);
    s_int(f, b2, one, 1);
    s_bin(f, b2, t2, RV_ADD, iv, one);
    s_copy(f, b2, iv, t2);
    t_goto(f, b2, b1);
    t_call(f, b3, -1, BI_PRINT_INT, sum, -1, b4, NULL);
    s_int(f, b4, z, 0);
    t_return(f, b4);

    struct func *g = fnew(p, "main_rejected");
    int gz = lnew(g, LT_INT, 0, NULL);
    int gsum = lnew(g, LT_INT, 0, "sum");
    int giv = lnew(g, LT_INT, 0, "i");
    int gc = lnew(g, LT_INT, 0, NULL);
    int gt1 = lnew(g, LT_INT, 0, NULL);
    int gt2 = lnew(g, LT_INT, 0, NULL);
    int gone = lnew(g, LT_INT, 0, NULL);
    int gr6 = rnew(g, "'6");
    int gr = lref(g, NULL, 0, gr6);
    int gr7 = rnew(g, "'7");
    int gk = lref(g, NULL, 0, gr7);
    int gb0 = bnew(g);
    int gb1 = bnew(g);
    int gb2 = bnew(g);
    int gb3 = bnew(g);
    int gb4 = bnew(g);
    s_int(g, gb0, gsum, 0);
    s_int(g, gb0, giv, 1);
    s_live(g, gb0, gr);
    s_ref(g, gb0, gr, giv, 0, 0);
    s_live(g, gb0, gk);
    s_ref(g, gb0, gk, giv, 0, 0);
    t_goto(g, gb0, gb1);
    s_int(g, gb1, gt2, 4);
    s_bin(g, gb1, gc, RV_LT, giv, gt2);
    t_switch(g, gb1, gc, gb2, gb3);
    s_deref(g, gb2, gt1, gr);
    s_bin(g, gb2, gsum, RV_ADD, gsum, gt1);
    s_int(g, gb2, gone, 1);
    s_bin(g, gb2, gt2, RV_ADD, giv, gone);
    s_copy(g, gb2, giv, gt2);
    t_goto(g, gb2, gb1);
    t_call(g, gb3, -1, BI_PRINT_INT, gsum, -1, gb4, NULL);
    s_dead(g, gb4, gk);
    s_dead(g, gb4, gr);
    s_int(g, gb4, gz, 0);
    t_return(g, gb4);
    g->td[g->ntd].local = gk;
    g->td[g->ntd].sup = 0;
    g->ntd++;
}

/* Each block's statements were appended in block order, so hand them their range now. */
static void fixup(struct func *f)
{
    int b, p = 0;
    for (b = 0; b < f->nbb; b++) {
        f->bb[b].first = p;
        p += f->bb[b].nstmt;
    }
}

static int build_example(struct program *p, const char *name)
{
    if (strcmp(name, "hello") == 0) {
        build_hello(p);
    } else if (strcmp(name, "arithmetic") == 0) {
        build_arithmetic(p);
    } else if (strcmp(name, "branch") == 0) {
        build_branch(p);
    } else if (strcmp(name, "call") == 0) {
        build_call(p);
    } else if (strcmp(name, "loop") == 0) {
        build_loop(p);
    } else if (strcmp(name, "two-phase") == 0) {
        build_two_phase(p);
    } else if (strcmp(name, "nll-loop") == 0) {
        build_nll_loop(p);
    } else {
        return -1;
    }
    for (int i = 0; i < p->nfunc; i++)
        fixup(&p->f[i]);
    return 0;
}

/* ------------------------------------------------------------------------------------------
 * Program points: one per statement and one per terminator, numbered block by block.
 * ---------------------------------------------------------------------------------------- */
static int point_of(struct func *f, int bb, int idx)
{
    return f->pbase[bb] + idx;
}

static void layout(struct func *f)
{
    int b, i, p = 0;
    for (b = 0; b < f->nbb; b++) {
        f->pbase[b] = p;
        for (i = 0; i <= f->bb[b].nstmt; i++) {
            f->pbb[p] = b;
            f->pidx[p] = i;
            p++;
        }
    }
    f->npoints = p;
    for (p = 0; p < f->npoints; p++) {
        b = f->pbb[p];
        i = f->pidx[p];
        f->nsucc[p] = 0;
        if (i < f->bb[b].nstmt) {
            f->psucc[p][f->nsucc[p]++] = p + 1;
            continue;
        }
        /* The terminator point: a goto or a switch leaves the block, a call falls through. */
        if (f->bb[b].term == TK_SWITCH) {
            f->psucc[p][f->nsucc[p]++] = point_of(f, f->bb[b].target, 0);
            f->psucc[p][f->nsucc[p]++] = point_of(f, f->bb[b].target2, 0);
        } else if (f->bb[b].term == TK_GOTO || f->bb[b].term == TK_CALL) {
            f->psucc[p][f->nsucc[p]++] = point_of(f, f->bb[b].target, 0);
        }
    }
}

static int last_point(struct func *f, int bb)
{
    return f->pbase[bb] + f->bb[bb].nstmt;
}

/* ------------------------------------------------------------------------------------------
 * stage_mir: print the body.
 * ---------------------------------------------------------------------------------------- */
static void pr_place(struct place pl)
{
    if (pl.deref)
        fprintf(stderr, "(*_%d)", pl.local);
    else
        fprintf(stderr, "_%d", pl.local);
}

static void pr_local(struct func *f, int l)
{
    struct local *lo = &f->loc[l];
    if (lo->ty == LT_INT) {
        fprintf(stderr, "%s: int", lo->name);
    } else {
        fprintf(stderr, "%s: &%s%s int", lo->name, lo->mut ? "mut " : "", f->regname[lo->region]);
    }
    if (lo->var != NULL)
        fprintf(stderr, "  // %s", lo->var);
    fputc('\n', stderr);
}

static void pr_stmt(struct stmt *s)
{
    if (s->kind == S_LIVE) {
        fprintf(stderr, "    _%d: live;", s->dst.local);
        return;
    }
    if (s->kind == S_DEAD) {
        fprintf(stderr, "    _%d: dead;", s->dst.local);
        return;
    }
    fputs("    ", stderr);
    pr_place(s->dst);
    fputs(" = ", stderr);
    if (s->rv == RV_INT) {
        fprintf(stderr, "%ld;", s->k);
        return;
    }
    if (s->rv == RV_COPY) {
        pr_place(s->a);
        fputs(";", stderr);
        return;
    }
    if (s->rv == RV_REF) {
        fprintf(stderr, "&%s", s->mut ? "mut " : "");
        pr_place(s->a);
        fputs(s->two_phase ? ";  // two-phase reservation" : ";", stderr);
        return;
    }
    if (s->rv == RV_REREF) {
        fprintf(stderr, "&*");
        pr_place(s->a);
        fputs(";", stderr);
        return;
    }
    pr_place(s->a);
    fprintf(stderr, " %s ", s->rv == RV_ADD ? "+" : s->rv == RV_SUB ? "-" : s->rv == RV_MUL ? "*" : "<");
    pr_place(s->b);
    fputs(";", stderr);
}

static void pr_term(struct func *f, int bb)
{
    struct block *bl = &f->bb[bb];
    if (bl->term == TK_GOTO) {
        fprintf(stderr, "    goto -> bb%d;\n", bl->target);
        return;
    }
    if (bl->term == TK_SWITCH) {
        fprintf(stderr, "    switch(_%d) -> [0: bb%d, otherwise: bb%d];\n", bl->cond, bl->target2,
                bl->target);
        return;
    }
    if (bl->term == TK_CALL) {
        fprintf(stderr, "    call ");
        if (bl->builtin == BI_PRINT_STR)
            fprintf(stderr, "print_str(\"%s\")", bl->str);
        else if (bl->builtin == BI_PRINT_INT)
            fprintf(stderr, "print_int(_%d)", bl->arg);
        else if (bl->builtin == BI_PUSH)
            fprintf(stderr, "push(_%d, _%d)", bl->arg, bl->arg2);
        else
            fprintf(stderr, "fn%d(_%d)", bl->callee, bl->arg);
        fprintf(stderr, " -> [return: bb%d]\n", bl->target);
        return;
    }
    fputs("    return;\n", stderr);
}

static void stage_mir(struct func *f)
{
    int b, i;
    fprintf(stderr, "stage_mir: fn %s {\n", f->name);
    for (i = 0; i < f->nloc; i++)
        pr_local(f, i);
    for (b = 0; b < f->nbb; b++) {
        fprintf(stderr, "  bb%d: {\n", b);
        for (i = 0; i < f->bb[b].nstmt; i++) {
            fprintf(stderr, "  bb%d[%d]  ", b, i);
            pr_stmt(&f->st[f->bb[b].first + i]);
            fputc('\n', stderr);
        }
        fputc(' ', stderr);
        pr_term(f, b);
        fputs("  }\n", stderr);
    }
    fputs("}\n\n", stderr);
}

/* ------------------------------------------------------------------------------------------
 * Region constraints, liveness and loans
 * ---------------------------------------------------------------------------------------- */
struct con {
    int from, to; /* 'from: 'to, so every point of 'to is in 'from */
    const char *cat;
};

struct loan {
    int region;
    int point; /* where the borrow happens */
    int local; /* the reference local it is stored in */
    int place; /* the borrowed local, or -1 when it is behind an unknown reference */
    int mut;
    int two_phase;
    int act; /* activation point, or -1 */
};

struct test {
    int local; /* -1 means a plain int, which has no regions */
    int region;
    int sup;
    int point;
    int holds;
};

struct ana {
    struct con con[MAXCON];
    int ncon;
    struct loan loan[MAXLOAN];
    int nloan;
    struct test test[MAXTEST];
    int ntest;
    int pointee[MAXLOCAL];   /* for a reference local: the local it points at, or -1 */
    int ref_loan[MAXLOCAL];  /* for a reference local: the loan it denotes, or -1 */
    bits live[MAXLOCAL];     /* points where each local is live */
    bits kill[MAXPT];        /* loans out of scope at each point */
    uint32_t gen[MAXPT];     /* loans issued at each point */
    uint32_t act[MAXPT];     /* loans activated at each point */
    bits pts[MAXREG];        /* solved region point sets */
    int scc[MAXREG];
    int nscc;
    int order[MAXREG]; /* scc ids, successors first */
    int nord;
    int nconflict;
    int ntypeerr;
};

static struct stmt *point_stmt(struct func *f, int q)
{
    int b = f->pbb[q];
    int i = f->pidx[q];
    if (i == f->bb[b].nstmt)
        return NULL;
    return &f->st[f->bb[b].first + i];
}

static void pr_pts(struct func *f, bits m)
{
    int q, first = 1;
    fputc('{', stderr);
    for (q = 0; q < f->npoints; q++) {
        if ((m >> q) & 1) {
            if (!first)
                fputs(", ", stderr);
            fprintf(stderr, "bb%d[%d]", f->pbb[q], f->pidx[q]);
            first = 0;
        }
    }
    fputc('}', stderr);
}

/* The activation point is the first point after the reservation that uses the reference. */
static int find_activation(struct func *f, const bits *use, int q0, int local)
{
    bits reach = (bits)1 << q0;
    int q, i, best = -1, found = 0;

    for (;;) {
        bits old = reach;
        for (q = 0; q < f->npoints; q++)
            if ((reach >> q) & 1)
                for (i = 0; i < f->nsucc[q]; i++)
                    reach |= (bits)1 << f->psucc[q][i];
        if (reach == old)
            break;
    }
    for (q = 0; q < f->npoints; q++) {
        if (found)
            break;
        if (((reach >> q) & 1) & ((use[q] >> local) & 1) & (q != q0)) {
            best = q;
            found = 1;
        }
    }
    return best;
}

static void collect(struct func *f, struct ana *a)
{
    bits use[MAXPT], def[MAXPT], in[MAXPT], out[MAXPT];
    int q, l, i, changed;

    memset(a, 0, sizeof *a);
    for (i = 0; i < f->nloc; i++) {
        a->pointee[i] = -1;
        a->ref_loan[i] = -1;
    }

    /* Liveness of the locals, by a backward may-analysis over the CFG points. */
    memset(use, 0, sizeof use);
    memset(def, 0, sizeof def);
    memset(in, 0, sizeof in);
    memset(out, 0, sizeof out);
    for (q = 0; q < f->npoints; q++) {
        struct stmt *s = point_stmt(f, q);
        if (s == NULL) {
            struct block *bl = &f->bb[f->pbb[q]];
            if (bl->term == TK_SWITCH)
                use[q] |= (bits)1 << bl->cond;
            if (bl->term == TK_CALL) {
                if (bl->arg >= 0)
                    use[q] |= (bits)1 << bl->arg;
                if (bl->arg2 >= 0)
                    use[q] |= (bits)1 << bl->arg2;
            }
        } else if (s->kind == S_LIVE || s->kind == S_DEAD) {
            def[q] |= (bits)1 << s->dst.local;
        } else {
            def[q] |= (bits)1 << s->dst.local;
            if (s->a.local >= 0)
                use[q] |= (bits)1 << s->a.local;
            if (s->b.local >= 0)
                use[q] |= (bits)1 << s->b.local;
        }
    }
    changed = 1;
    while (changed) {
        changed = 0;
        for (q = 0; q < f->npoints; q++) {
            bits live = use[q];
            for (i = 0; i < f->nsucc[q]; i++)
                live |= in[f->psucc[q][i]];
            live &= ~def[q];
            if (live != in[q]) {
                in[q] = live;
                changed = 1;
            }
        }
    }
    for (q = 0; q < f->npoints; q++)
        for (l = 0; l < f->nloc; l++)
            a->live[l] |= (bits)((in[q] >> l) & 1) << q;

    /* Loans, outlives constraints and the point-to map, by walking the statements. */
    for (q = 0; q < f->npoints; q++) {
        struct stmt *s = point_stmt(f, q);
        if (s == NULL) {
            struct block *bl = &f->bb[f->pbb[q]];
            if (bl->term == TK_CALL && bl->callreg >= 0) {
                a->con[a->ncon].from = f->loc[bl->arg].region;
                a->con[a->ncon].to = bl->callreg;
                a->con[a->ncon].cat = "call";
                a->ncon++;
                a->pts[bl->callreg] |= (bits)1 << q;
            }
            continue;
        }
        if (s->kind != S_ASSIGN)
            continue;
        if (s->rv == RV_REF || s->rv == RV_REREF) {
            struct loan *ln = &a->loan[a->nloan];
            int place = s->a.local;
            ln->region = f->loc[s->dst.local].region;
            ln->point = q;
            ln->local = s->dst.local;
            ln->mut = s->mut;
            ln->two_phase = s->two_phase;
            ln->act = -1;
            if (s->rv == RV_REREF)
                place = a->pointee[s->a.local];
            ln->place = place;
            a->pointee[s->dst.local] = place;
            a->ref_loan[s->dst.local] = a->nloan;
            a->gen[q] |= (uint32_t)1 << a->nloan;
            a->pts[ln->region] |= (bits)1 << q;
            if (ln->two_phase)
                ln->act = find_activation(f, use, q, s->dst.local);
            if (ln->act >= 0)
                a->act[ln->act] |= (uint32_t)1 << a->nloan;
            a->nloan++;
            if (s->rv == RV_REREF) {
                a->con[a->ncon].from = f->loc[s->a.local].region;
                a->con[a->ncon].to = f->loc[s->dst.local].region;
                a->con[a->ncon].cat = "reborrow";
                a->ncon++;
            }
        } else if (s->rv == RV_COPY && f->loc[s->dst.local].ty == LT_REF) {
            a->pointee[s->dst.local] = a->pointee[s->a.local];
            a->ref_loan[s->dst.local] = a->ref_loan[s->a.local];
            a->con[a->ncon].from = f->loc[s->a.local].region;
            a->con[a->ncon].to = f->loc[s->dst.local].region;
            a->con[a->ncon].cat = "assign";
            a->ncon++;
        }
    }

    /* The regions of the locals, and the universal 'static. */
    a->pts[0] = ((bits)1 << f->npoints) - 1;
    for (l = 0; l < f->nloc; l++)
        if (f->loc[l].ty == LT_REF)
            a->pts[f->loc[l].region] |= a->live[l];

    /* Type tests: the region inside a local's type against a required region. */
    for (i = 0; i < f->ntd; i++) {
        struct test *t = &a->test[a->ntest];
        t->local = f->td[i].local;
        t->sup = f->td[i].sup;
        t->region = t->local < 0 ? -1 : f->loc[t->local].region;
        t->point = 0;
        if (t->local >= 0)
            for (q = 0; q < f->npoints; q++)
                if ((a->live[t->local] >> q) & 1)
                    t->point = q;
        a->ntest++;
    }
}

/* ------------------------------------------------------------------------------------------
 * The region graph: condense it into SCCs, then propagate the point sets once.
 * ---------------------------------------------------------------------------------------- */
static int popcount(bits m)
{
    int n = 0;
    while (m != 0) {
        m &= m - 1;
        n++;
    }
    return n;
}

static void solve(struct func *f, struct ana *a)
{
    bits reach[MAXREG];
    bits sedge[MAXREG];
    bits placed;
    int rep[MAXREG];
    int map[MAXREG];
    int i, j, k, r;

    for (i = 0; i < f->nreg; i++)
        reach[i] = (bits)1 << i;
    for (i = 0; i < a->ncon; i++)
        reach[a->con[i].from] |= (bits)1 << a->con[i].to;
    for (k = 0; k < f->nreg; k++)
        for (i = 0; i < f->nreg; i++)
            if ((reach[i] >> k) & 1)
                reach[i] |= reach[k];

    /* Two regions share an SCC when each can reach the other. */
    for (i = 0; i < f->nreg; i++) {
        rep[i] = i;
        for (j = 0; j < i; j++)
            if (((reach[i] >> j) & 1) & ((reach[j] >> i) & 1)) {
                rep[i] = rep[j];
                break;
            }
    }
    for (i = 0; i < MAXREG; i++)
        map[i] = -1;
    a->nscc = 0;
    a->nscc = 0;
    for (i = 0; i < f->nreg; i++) {
        if (map[rep[i]] < 0)
            map[rep[i]] = a->nscc++;
        a->scc[i] = map[rep[i]];
    }

    for (i = 0; i < a->nscc; i++)
        sedge[i] = 0;
    for (i = 0; i < a->ncon; i++)
        if (a->scc[a->con[i].from] != a->scc[a->con[i].to])
            sedge[a->scc[a->con[i].from]] |= (bits)1 << a->scc[a->con[i].to];

    /* Successors first, so that a single pass over the SCCs is enough. */
    a->nord = 0;
    placed = 0;
    while (a->nord < a->nscc) {
        int pick = -1;
        for (i = 0; i < a->nscc; i++)
            if (!((placed >> i) & 1) && !(sedge[i] & ~placed))
                pick = i;
        placed |= (bits)1 << pick;
        a->order[a->nord++] = pick;
    }

    for (i = 0; i < a->nscc; i++) {
        int id = a->order[i];
        bits m = 0;
        for (r = 0; r < f->nreg; r++)
            if (a->scc[r] == id)
                m |= a->pts[r];
        for (j = 0; j < a->ncon; j++)
            if (a->scc[a->con[j].from] == id && a->scc[a->con[j].to] != id)
                m |= a->pts[a->con[j].to];
        for (r = 0; r < f->nreg; r++)
            if (a->scc[r] == id)
                a->pts[r] = m;
    }
}

static void finish(struct func *f, struct ana *a)
{
    int i, q;
    a->nconflict = 0;
    a->ntypeerr = 0;
    for (i = 0; i < a->ntest; i++) {
        struct test *t = &a->test[i];
        bits missing = 0;
        if (t->region >= 0)
            missing = a->pts[t->sup] & ~a->pts[t->region];
        t->holds = (missing == 0);
        a->ntypeerr += !t->holds;
    }
    for (i = 0; i < a->nloan; i++)
        for (q = 0; q < f->npoints; q++)
            if (!((a->pts[a->loan[i].region] >> q) & 1))
                a->kill[q] |= (bits)1 << i;
}

/* ------------------------------------------------------------------------------------------
 * stage_constraints and stage_regions: print what the two stages computed.
 * ---------------------------------------------------------------------------------------- */
static void stage_constraints(struct func *f, struct ana *a)
{
    int i;

    fprintf(stderr, "stage_constraints: fn %s\n", f->name);
    fputs("  universal regions: 'static", stderr);
    for (i = 0; i < f->nloc; i++)
        if ((f->loc[i].ty == LT_REF) & (f->loc[i].var != NULL))
            fprintf(stderr, ", %s", f->regname[f->loc[i].region]);
    fputc('\n', stderr);
    fputs("  outlives:\n", stderr);
    for (i = 0; i < a->ncon; i++)
        fprintf(stderr, "    %s: %s  [%s]\n", f->regname[a->con[i].from],
                f->regname[a->con[i].to], a->con[i].cat);
    fputs("  loans:\n", stderr);
    for (i = 0; i < a->nloan; i++) {
        struct loan *ln = &a->loan[i];
        fprintf(stderr, "    L%d = &%s_%d  in %s, at bb%d[%d]", i, ln->mut ? "mut " : "",
                ln->place, f->regname[ln->region], f->pbb[ln->point], f->pidx[ln->point]);
        if (ln->two_phase)
            fputs(" (two-phase reservation)", stderr);
        fputc('\n', stderr);
    }
    fputs("  liveness of reference locals:\n", stderr);
    for (i = 0; i < f->nloc; i++) {
        if (f->loc[i].ty != LT_REF)
            continue;
        fprintf(stderr, "    %s: ", f->loc[i].name);
        pr_pts(f, a->live[i]);
        fputc('\n', stderr);
    }
}

static void stage_regions(struct func *f, struct ana *a)
{
    int i, r;

    fprintf(stderr, "stage_regions: fn %s\n", f->name);
    fprintf(stderr, "  %d regions, %d SCCs, propagation order (successors first):\n", f->nreg,
            a->nscc);
    for (i = 0; i < a->nord; i++) {
        int id = a->order[i];
        fprintf(stderr, "    scc%d:", id);
        for (r = 0; r < f->nreg; r++)
            if (a->scc[r] == id)
                fprintf(stderr, " %s", f->regname[r]);
        fputc('\n', stderr);
    }
    fputs("  region points:\n", stderr);
    for (r = 0; r < f->nreg; r++) {
        fprintf(stderr, "    %s = ", f->regname[r]);
        pr_pts(f, a->pts[r]);
        fputc('\n', stderr);
    }
    fputs("  type tests:\n", stderr);
    for (i = 0; i < a->ntest; i++) {
        struct test *t = &a->test[i];
        int missing = t->region < 0 ? 0 : popcount(a->pts[t->sup] & ~a->pts[t->region]);
        fprintf(stderr, "    at bb%d[%d]: ", f->pbb[t->point], f->pidx[t->point]);
        if (t->local < 0)
            fprintf(stderr, "int: %s", f->regname[t->sup]);
        else
            fprintf(stderr, "&%s int: %s", f->regname[t->region], f->regname[t->sup]);
        if (t->holds)
            fputs("  holds\n", stderr);
        else
            fprintf(stderr, "  fails (%d points missing)\n", missing);
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_loans: the forward may-analysis over the CFG, then the conflict checks.
 * ---------------------------------------------------------------------------------------- */
static void pr_loans(uint32_t m, uint32_t active)
{
    int i, first = 1;
    if (m == 0) {
        fputc('-', stderr);
        return;
    }
    for (i = 0; i < MAXLOAN; i++) {
        if (!((m >> i) & 1))
            continue;
        if (!first)
            fputc(' ', stderr);
        fprintf(stderr, "L%d%s", i, ((active >> i) & 1) ? "*" : "");
        first = 0;
    }
}

static void check_place(struct ana *a, int place, const char *what, int write, int self,
                        uint32_t lv, uint32_t ac)
{
    int i;
    for (i = 0; i < a->nloan; i++) {
        if (i == self)
            continue;
        if (!((lv >> i) & 1))
            continue;
        if (a->loan[i].place != place)
            continue;
        if (!(write | (a->loan[i].mut & ((ac >> i) & 1))))
            continue;
        a->nconflict++;
        fprintf(stderr, "      %s _%d conflicts with L%d\n", what, place, i);
    }
}

/* A read of a reference reads what it points at, through the loan it denotes. */
static int read_place(struct ana *a, int l)
{
    return a->pointee[l] >= 0 ? a->pointee[l] : l;
}

static int read_self(struct ana *a, int l)
{
    return a->pointee[l] >= 0 ? a->ref_loan[l] : -1;
}

static void check_accesses(struct func *f, struct ana *a, int q, uint32_t lv, uint32_t ac)
{
    struct stmt *s = point_stmt(f, q);
    struct block *bl = &f->bb[f->pbb[q]];
    if (s == NULL) {
        if (bl->term == TK_SWITCH)
            check_place(a, read_place(a, bl->cond), "read", 0, read_self(a, bl->cond), lv, ac);
        if (bl->term == TK_CALL) {
            if (bl->arg >= 0)
                check_place(a, read_place(a, bl->arg), "read", 0, read_self(a, bl->arg), lv, ac);
            if (bl->arg2 >= 0)
                check_place(a, read_place(a, bl->arg2), "read", 0, read_self(a, bl->arg2), lv, ac);
        }
        return;
    }
    if (s->kind != S_ASSIGN)
        return;
    check_place(a, s->dst.local, "write", 1, -1, lv, ac);
    if (s->a.local >= 0)
        check_place(a, read_place(a, s->a.local), "read", s->rv == RV_REF && s->mut,
                    read_self(a, s->a.local), lv, ac);
    if (s->b.local >= 0)
        check_place(a, read_place(a, s->b.local), "read", 0, read_self(a, s->b.local), lv, ac);
}

static void loan_pass(struct func *f, struct ana *a)
{
    uint32_t out[MAXBB], aout[MAXBB];
    int pred[MAXBB][MAXBB], npred[MAXBB];
    uint32_t lv, ac;
    int b, q, i, changed;

    memset(out, 0, sizeof out);
    memset(aout, 0, sizeof aout);
    memset(npred, 0, sizeof npred);
    /* The predecessor blocks of each block, since only a block's entry starts its state. */
    for (q = 0; q < f->npoints; q++)
        for (i = 0; i < f->nsucc[q]; i++) {
            int sp = f->psucc[q][i];
            int pb = f->pbb[sp];
            if (f->pidx[sp] != 0)
                continue;
            pred[pb][npred[pb]++] = f->pbb[q];
        }

    /* The fixed point: a loan is live where it was issued and has not been killed yet. */
    for (changed = 1; changed;) {
        changed = 0;
        for (b = 0; b < f->nbb; b++) {
            lv = 0;
            ac = 0;
            for (i = 0; i < npred[b]; i++) {
                lv |= out[pred[b][i]];
                ac |= aout[pred[b][i]];
            }
            for (q = f->pbase[b]; q <= last_point(f, b); q++) {
                lv &= ~(uint32_t)a->kill[q];
                ac = (ac & lv) | a->act[q];
                lv |= a->gen[q];
            }
            if ((lv == out[b]) & (ac == aout[b]))
                continue;
            out[b] = lv;
            aout[b] = ac;
            changed = 1;
        }
    }

    for (b = 0; b < f->nbb; b++) {
        lv = 0;
        ac = 0;
        for (i = 0; i < npred[b]; i++) {
            lv |= out[pred[b][i]];
            ac |= aout[pred[b][i]];
        }
        for (q = f->pbase[b]; q <= last_point(f, b); q++) {
            lv &= ~(uint32_t)a->kill[q];
            ac &= lv;
            fprintf(stderr, "    bb%d[%d]: ", f->pbb[q], f->pidx[q]);
            pr_loans(lv, ac);
            fputc('\n', stderr);
            /* Activation is a write, and a two-phase loan is not active before it. */
            for (i = 0; i < a->nloan; i++)
                if ((a->act[q] >> i) & 1)
                    check_place(a, a->loan[i].place, "activation", 1, i, lv, ac);
            ac |= a->act[q];
            check_accesses(f, a, q, lv, ac);
            lv |= a->gen[q];
        }
    }
}

static void stage_loans(struct func *f, struct ana *a)
{
    fprintf(stderr, "stage_loans: fn %s\n", f->name);
    fputs("  live loans at each point ('*' means active):\n", stderr);
    loan_pass(f, a);
    fprintf(stderr, "  %d conflict%s\n", a->nconflict, a->nconflict == 1 ? "" : "s");
}

static void stage_check(struct func *f, struct ana *a)
{
    int i;
    fprintf(stderr, "stage_check: fn %s: %d conflict%s, %d failed type test%s: ", f->name,
            a->nconflict, a->nconflict == 1 ? "" : "s", a->ntypeerr,
            a->ntypeerr == 1 ? "" : "s");
    fputs(((a->nconflict == 0) & (a->ntypeerr == 0)) ? "accepted\n" : "rejected\n", stderr);
    for (i = 0; i < a->ntest; i++)
        if (!a->test[i].holds)
            fprintf(stderr, "  the type at bb%d[%d] does not outlive %s\n",
                    f->pbb[a->test[i].point], f->pidx[a->test[i].point],
                    f->regname[a->test[i].sup]);
}

/* ------------------------------------------------------------------------------------------
 * stage_run: a tiny interpreter for the accepted programs, so stdout has something to show.
 * It is not part of the borrow checker.
 * ---------------------------------------------------------------------------------------- */
struct cell {
    long v;
};

struct frame {
    struct cell slot[MAXLOCAL];
    struct cell *point[MAXLOCAL];
};

static struct frame frames[MAXDEPTH];

static long run_func(struct program *p, int fi, struct cell *arg);

static long read_cell(struct frame *fr, int l)
{
    return fr->slot[l].v;
}

static void write_cell(struct frame *fr, int l, long v)
{
    fr->slot[l].v = v;
}

static long run_func(struct program *p, int fi, struct cell *arg)
{
    struct func *f = &p->f[fi];
    struct frame *fr = &frames[fi];
    int b = 0, i;
    for (i = 0; i < f->nloc; i++)
        fr->point[i] = NULL;
    if (arg != NULL)
        fr->point[1] = arg;
    for (;;) {
        for (i = 0; i < f->bb[b].nstmt; i++) {
            struct stmt *s = &f->st[f->bb[b].first + i];
            if (s->kind != S_ASSIGN)
                continue;
            if (s->rv == RV_INT) {
                write_cell(fr, s->dst.local, s->k);
            } else if (s->rv == RV_COPY) {
                if (s->a.deref)
                    write_cell(fr, s->dst.local, fr->point[s->a.local]->v);
                else if (f->loc[s->a.local].ty == LT_REF)
                    fr->point[s->dst.local] = fr->point[s->a.local];
                else
                    write_cell(fr, s->dst.local, read_cell(fr, s->a.local));
            } else if (s->rv == RV_REF || s->rv == RV_REREF) {
                fr->point[s->dst.local] =
                    s->rv == RV_REF ? &fr->slot[s->a.local] : fr->point[s->a.local];
            } else {
                long x = read_cell(fr, s->a.local);
                long y = read_cell(fr, s->b.local);
                long v = s->rv == RV_ADD   ? x + y
                         : s->rv == RV_SUB ? x - y
                         : s->rv == RV_MUL ? x * y
                                           : x < y;
                write_cell(fr, s->dst.local, v);
            }
        }
        if (f->bb[b].term == TK_RETURN)
            return fr->slot[0].v;
        if (f->bb[b].term == TK_GOTO) {
            b = f->bb[b].target;
        } else if (f->bb[b].term == TK_SWITCH) {
            b = read_cell(fr, f->bb[b].cond) != 0 ? f->bb[b].target : f->bb[b].target2;
        } else {
            struct block *bl = &f->bb[b];
            if (bl->builtin == BI_PRINT_INT) {
                printf("%ld\n", read_cell(fr, bl->arg));
                b = bl->target;
            } else if (bl->builtin == BI_PRINT_STR) {
                puts(bl->str);
                b = bl->target;
            } else if (bl->builtin == BI_PUSH) {
                long len = fr->point[bl->arg]->v + 1;
                fr->point[bl->arg]->v = len;
                write_cell(fr, bl->dest, len);
                b = bl->target;
            } else {
                long r = run_func(p, bl->callee, fr->point[bl->arg]);
                write_cell(fr, bl->dest, r);
                b = bl->target;
            }
        }
    }
}

static void stage_run(struct program *p)
{
    int i;
    for (i = 0; i < p->nfunc; i++)
        if (strcmp(p->f[i].name, "main") == 0)
            run_func(p, i, NULL);
}

/* ------------------------------------------------------------------------------------------
 * Driver
 * ---------------------------------------------------------------------------------------- */
static void analyse(struct func *f, struct ana *a)
{
    layout(f);
    collect(f, a);
    solve(f, a);
    finish(f, a);
}

static void dump_analysis(struct program *p)
{
    int i;
    struct ana a;
    for (i = 0; i < p->nfunc; i++) {
        analyse(&p->f[i], &a);
        stage_constraints(&p->f[i], &a);
        stage_regions(&p->f[i], &a);
        stage_loans(&p->f[i], &a);
        stage_check(&p->f[i], &a);
    }
}

static void dump_mir(struct program *p)
{
    int i;
    for (i = 0; i < p->nfunc; i++) {
        layout(&p->f[i]);
        stage_mir(&p->f[i]);
    }
}

int main(int argc, char **argv)
{
    struct program p;
    int i;
    if (argc < 2) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }
    memset(&p, 0, sizeof p);
    if (build_example(&p, argv[1]) != 0) {
        fprintf(stderr, "unknown example: %s\n", argv[1]);
        return 2;
    }
    for (i = 0; i < p.nfunc; i++)
        layout(&p.f[i]);
    dump_mir(&p);
    dump_analysis(&p);
    stage_run(&p);
    return 0;
}
