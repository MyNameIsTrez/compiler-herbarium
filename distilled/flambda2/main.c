/*
 * flambda2: a cut-down copy of the CPS optimiser in OCaml's Flambda2.
 *
 * Flambda2 represents a program in continuation-passing style: a term is a chain of let
 * bindings and let_cont definitions that ends in one of three terminators, apply, apply_cont or
 * switch. Expressions never nest, so inlining a function or a continuation is just splicing a
 * block into a hole. The optimiser, Simplify, is one traversal with two halves: downwards it
 * propagates what it can (constants, aliases, the value of a switch, which calls are worth
 * inlining), and upwards it rebuilds the term and deletes what turned out to be dead (unused
 * lets, unused continuation parameters, continuations nobody jumps to).
 *
 * This entry writes the term by hand, then runs Simplify as a fixpoint of two passes, then
 * interprets the result. Continuations become closures that capture their environment, so the
 * order in which a continuation is defined and jumped to is visible in the dumps.
 *
 * Usage: ./a.out <example> [code.bin]
 *   Prints the program's output on stdout and the program after each pass on stderr. The
 *   program is interpreted, so the code.bin argument is ignored.
 *
 * Stages:
 *   stage_term      the program as CPS terms: let, let_cont, apply, apply_cont, switch
 *   stage_simplify  Simplify to a fixpoint: pass 1 propagates constants and aliases, folds a
 *                   switch on a known scrutinee and deletes dead lets and continuations; pass 2
 *                   inlines small functions and linearly used continuations, specialises a call
 *                   with constant arguments, and drops continuation parameters nobody reads
 *   stage_run       interpret the simplified program, continuations as captured closures
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAXV 128   /* variables in an example */
#define MAXA 4     /* arguments of an apply or apply_cont */
#define MAXC 4     /* arms of a switch */
#define MAXP 4     /* parameters of a function or continuation */
#define MAXF 16    /* functions in an example */
#define MAXS 16    /* string constants in an example */
#define MAXB 128   /* nested simplifier bindings */
#define POOL 60000 /* terms built by the simplifier */
#define MAXFRAMES 256
#define MAXENV 2048
#define INLINE_MAX 6 /* function body size above which a call is kept */
#define MAX_DEPTH 2  /* nested inlines before a call is kept */
#define MAX_ROUNDS 12

/* ---------------------------------------------------------------------------------------- */
/* Types, variables, strings, functions                                                     */
/* ---------------------------------------------------------------------------------------- */

enum { TY_INT, TY_BOOL, TY_FUN, TY_CONT, TY_STR };
static const char *const TY_NAME[] = {"int", "bool", "fun", "cont", "str"};

enum { S_VAR, S_CST, S_FUN };
enum { OP_CONST, OP_ALIAS, OP_ADD, OP_SUB, OP_MUL, OP_LT, OP_EQ };
static const char *const OP_NAME[] = {"", "", "+", "-", "*", "<", "=="};

typedef struct {
    int kind; /* S_VAR, S_CST or S_FUN */
    int type; /* TY_* */
    int val;  /* variable id, constant, string id or function id */
} Simple;

static struct {
    const char *name;
    int type;
} g_vars[MAXV];
static int g_nvars;

static const char *g_strs[MAXS];
static int g_nstrs;

typedef struct Fn {
    const char *name;
    int nparam;
    int param[MAXP];
    int kret; /* the return continuation, a parameter of type cont */
    struct Term *body;
    int recursive;
    int builtin; /* 0: OCaml code, 1: print_int, 2: print_str */
} Fn;

static Fn g_fns[MAXF];
static int g_nfns;
static int g_entry;

/* ---------------------------------------------------------------------------------------- */
/* The term                                                                                 */
/* ---------------------------------------------------------------------------------------- */

enum { K_LET, K_LETCONT, K_APPLY, K_CONT, K_SWITCH };

typedef struct Term Term;
struct Term {
    int kind;
    union {
        struct {
            int var;
            int op;
            Simple arg[2];
            int nargs;
            Term *body;
        } let;
        struct {
            int cont; /* the continuation variable being bound */
            int nparam;
            int param[MAXP];
            Term *handler;
            Term *body;
            int recursive;
        } letcont;
        struct {
            Simple callee;
            int nargs;
            Simple arg[MAXA];
            Simple k;
        } app;
        struct {
            Simple k;
            int nargs;
            Simple arg[MAXA];
        } cont;
        struct {
            Simple scrut;
            int ncase;
            int case_val[MAXC];
            Term *case_body[MAXC];
            Term *deflt;
        } sw;
    } u;
};

static Term g_terms[POOL];
static int g_nterms;

static Term *new_term(int kind)
{
    Term *t;
    if (g_nterms >= POOL) { // GCOVR_EXCL_BR_LINE: the examples build a few thousand terms
        abort();             // GCOVR_EXCL_LINE: see above
    }
    t = &g_terms[g_nterms];
    g_nterms = g_nterms + 1;
    memset(t, 0, sizeof(*t));
    t->kind = kind;
    return t;
}

static Simple make_simple(int kind, int type, int val)
{
    Simple s;
    s.kind = kind;
    s.type = type;
    s.val = val;
    return s;
}

static Simple s_var(int v)
{
    return make_simple(S_VAR, g_vars[v].type, v);
}

static Simple s_int(int v)
{
    return make_simple(S_CST, TY_INT, v);
}

static Simple s_bool(int v)
{
    return make_simple(S_CST, TY_BOOL, v);
}

static Simple s_str(int v)
{
    return make_simple(S_CST, TY_STR, v);
}

static Simple s_fun(int f)
{
    return make_simple(S_FUN, TY_FUN, f);
}

static int simple_eq(Simple a, Simple b)
{
    long ka = (long)a.kind * 1000000L + (long)a.type * 10000L + a.val;
    long kb = (long)b.kind * 1000000L + (long)b.type * 10000L + b.val;
    return ka == kb;
}

static Term *mk_let(int var, int op, Simple a, Simple b, Term *body)
{
    Term *t = new_term(K_LET);
    t->u.let.var = var;
    t->u.let.op = op;
    t->u.let.arg[0] = a;
    t->u.let.arg[1] = b;
    t->u.let.nargs = (op == OP_CONST || op == OP_ALIAS) ? 1 : 2;
    t->u.let.body = body;
    return t;
}

static Term *let1(int var, int op, Simple a, Term *body)
{
    return mk_let(var, op, a, s_int(0), body);
}

static Term *let2(int var, int op, Simple a, Simple b, Term *body)
{
    return mk_let(var, op, a, b, body);
}

static Term *mk_letcont(int cont, int nparam, const int *param, Term *handler, Term *body,
                        int recursive)
{
    Term *t = new_term(K_LETCONT);
    int i;
    t->u.letcont.cont = cont;
    t->u.letcont.nparam = nparam;
    for (i = 0; i < nparam; i = i + 1) {
        t->u.letcont.param[i] = param[i];
    }
    t->u.letcont.handler = handler;
    t->u.letcont.body = body;
    t->u.letcont.recursive = recursive;
    return t;
}

static Term *mk_apply(Simple callee, int nargs, const Simple *arg, Simple k)
{
    Term *t = new_term(K_APPLY);
    int i;
    t->u.app.callee = callee;
    t->u.app.nargs = nargs;
    for (i = 0; i < nargs; i = i + 1) {
        t->u.app.arg[i] = arg[i];
    }
    t->u.app.k = k;
    return t;
}

static Term *mk_cont(Simple k, int nargs, const Simple *arg)
{
    Term *t = new_term(K_CONT);
    int i;
    t->u.cont.k = k;
    t->u.cont.nargs = nargs;
    for (i = 0; i < nargs; i = i + 1) {
        t->u.cont.arg[i] = arg[i];
    }
    return t;
}

static Term *mk_switch(Simple scrut, int ncase, const int *val, Term **body, Term *deflt)
{
    Term *t = new_term(K_SWITCH);
    int i;
    t->u.sw.scrut = scrut;
    t->u.sw.ncase = ncase;
    for (i = 0; i < ncase; i = i + 1) {
        t->u.sw.case_val[i] = val[i];
        t->u.sw.case_body[i] = body[i];
    }
    t->u.sw.deflt = deflt;
    return t;
}

static Term *jump0(Simple k)
{
    return mk_cont(k, 0, NULL);
}

static Term *jump1(Simple k, Simple a)
{
    Simple args[1];
    args[0] = a;
    return mk_cont(k, 1, args);
}

static Term *jump2(Simple k, Simple a, Simple b)
{
    Simple args[2];
    args[0] = a;
    args[1] = b;
    return mk_cont(k, 2, args);
}

static Term *call1(int f, Simple a, Simple k)
{
    Simple args[1];
    args[0] = a;
    return mk_apply(s_fun(f), 1, args, k);
}

static Term *call2(int f, Simple a, Simple b, Simple k)
{
    Simple args[2];
    args[0] = a;
    args[1] = b;
    return mk_apply(s_fun(f), 2, args, k);
}

static int new_var(const char *name, int type)
{
    int v;
    if (g_nvars >= MAXV) { // GCOVR_EXCL_BR_LINE: every example stays far below MAXV
        abort();           // GCOVR_EXCL_LINE: see above
    }
    v = g_nvars;
    g_nvars = g_nvars + 1;
    g_vars[v].name = name;
    g_vars[v].type = type;
    return v;
}

static int new_str(const char *text)
{
    int i = g_nstrs;
    if (g_nstrs >= MAXS) { // GCOVR_EXCL_BR_LINE: the examples use one string
        abort();           // GCOVR_EXCL_LINE: see above
    }
    g_nstrs = g_nstrs + 1;
    g_strs[i] = text;
    return i;
}

static int new_fn(const char *name, int nparam, const int *param, int kret, Term *body,
                  int recursive, int builtin)
{
    int f = g_nfns;
    int i;
    g_nfns = g_nfns + 1;
    g_fns[f].name = name;
    g_fns[f].nparam = nparam;
    for (i = 0; i < nparam; i = i + 1) {
        g_fns[f].param[i] = param[i];
    }
    g_fns[f].kret = kret;
    g_fns[f].body = body;
    g_fns[f].recursive = recursive;
    g_fns[f].builtin = builtin;
    return f;
}

/* ---------------------------------------------------------------------------------------- */
/* The examples                                                                             */
/* ---------------------------------------------------------------------------------------- */

static int g_print_int;
static int g_print_str;

static void add_builtins(void)
{
    int p;
    int k;

    p = new_var("x", TY_INT);
    k = new_var("k_ret", TY_CONT);
    g_print_int = new_fn("print_int", 1, &p, k, NULL, 0, 1);
    p = new_var("s", TY_STR);
    k = new_var("k_ret", TY_CONT);
    g_print_str = new_fn("print_str", 1, &p, k, NULL, 0, 2);
}

/* print("Hello, world!") */
static void build_hello(void)
{
    int k_exit;
    int str;
    Term *body;

    k_exit = new_var("k_exit", TY_CONT);
    str = new_str("Hello, world!");
    body = call1(g_print_str, s_str(str), s_var(k_exit));
    g_entry = new_fn("main", 0, NULL, k_exit, body, 0, 0);
}

/* print((2 + 3) * 4 - 6) */
static void build_arithmetic(void)
{
    int k_exit;
    int a;
    int b;
    int c;
    Term *body;

    k_exit = new_var("k_exit", TY_CONT);
    a = new_var("a", TY_INT);
    b = new_var("b", TY_INT);
    c = new_var("c", TY_INT);

    body = call1(g_print_int, s_var(c), s_var(k_exit));
    body = let2(c, OP_SUB, s_var(b), s_int(6), body);
    body = let2(b, OP_MUL, s_var(a), s_int(4), body);
    body = let2(a, OP_ADD, s_int(2), s_int(3), body);
    g_entry = new_fn("main", 0, NULL, k_exit, body, 0, 0);
}

/* local a = 3; local b = 5; if a < b then print(b) else print(a) end */
static void build_branch(void)
{
    int k_exit;
    int a;
    int b;
    int c;
    int k_then;
    int k_else;
    int vals[1];
    Term *arms[1];
    Term *switch_term;
    Term *body;

    k_exit = new_var("k_exit", TY_CONT);
    a = new_var("a", TY_INT);
    b = new_var("b", TY_INT);
    c = new_var("c", TY_BOOL);
    k_then = new_var("k_then", TY_CONT);
    k_else = new_var("k_else", TY_CONT);

    arms[0] = jump0(s_var(k_then));
    vals[0] = 1;
    switch_term = mk_switch(s_var(c), 1, vals, arms, jump0(s_var(k_else)));
    body = mk_letcont(k_else, 0, NULL, call1(g_print_int, s_var(a), s_var(k_exit)), switch_term,
                      0);
    body = mk_letcont(k_then, 0, NULL, call1(g_print_int, s_var(b), s_var(k_exit)), body, 0);
    body = let2(c, OP_LT, s_var(a), s_var(b), body);
    body = let1(b, OP_CONST, s_int(5), body);
    body = let1(a, OP_CONST, s_int(3), body);
    g_entry = new_fn("main", 0, NULL, k_exit, body, 0, 0);
}

/*
 * local function fact(n)
 *   if n < 2 then return 1 end
 *   return n * fact(n - 1)
 * end
 * print(fact(5))
 */
static void build_call(void)
{
    int fact;
    int k_exit;
    int k_print;
    int n;
    int k_ret;
    int c;
    int k_base;
    int k_rec;
    int m;
    int p;
    int r;
    int k_mul;
    int vals[1];
    Term *arms[1];
    Term *rec_handler;
    Term *mul_handler;
    Term *fact_body;
    Term *main_body;

    fact = g_nfns; /* the index the function will get once its body is built */
    k_exit = new_var("k_exit", TY_CONT);
    k_print = new_var("k_print", TY_CONT);
    n = new_var("n", TY_INT);
    k_ret = new_var("k_ret", TY_CONT);
    c = new_var("c", TY_BOOL);
    k_base = new_var("k_base", TY_CONT);
    k_rec = new_var("k_rec", TY_CONT);
    m = new_var("m", TY_INT);
    p = new_var("p", TY_INT);
    r = new_var("r", TY_INT);
    k_mul = new_var("k_mul", TY_CONT);

    /* the recursive branch, with the continuation that multiplies by n */
    rec_handler = call1(fact, s_var(m), s_var(k_mul));
    mul_handler = let2(p, OP_MUL, s_var(n), s_var(r), jump1(s_var(k_ret), s_var(p)));
    rec_handler = mk_letcont(k_mul, 1, &r, mul_handler, rec_handler, 0);
    rec_handler = let2(m, OP_SUB, s_var(n), s_int(1), rec_handler);

    arms[0] = jump0(s_var(k_base));
    vals[0] = 1;
    fact_body = mk_switch(s_var(c), 1, vals, arms, jump0(s_var(k_rec)));
    fact_body = mk_letcont(k_rec, 0, NULL, rec_handler, fact_body, 0);
    fact_body = mk_letcont(k_base, 0, NULL, jump1(s_var(k_ret), s_int(1)), fact_body, 0);
    fact_body = let2(c, OP_LT, s_var(n), s_int(2), fact_body);
    (void)new_fn("fact", 1, &n, k_ret, fact_body, 1, 0);

    main_body = mk_letcont(k_print, 1, &r, call1(g_print_int, s_var(r), s_var(k_exit)),
                           call1(fact, s_int(5), s_var(k_print)), 0);
    g_entry = new_fn("main", 0, NULL, k_exit, main_body, 0, 0);
}

/* local sum = 0; local i = 1; while i < 11 do sum = sum + i; i = i + 1 end; print(sum) */
static void build_loop(void)
{
    int k_exit;
    int i;
    int sum;
    int k_loop;
    int c;
    int k_body;
    int k_done;
    int s2;
    int i2;
    int params[2];
    int vals[1];
    Term *arms[1];
    Term *loop_handler;
    Term *body;

    k_exit = new_var("k_exit", TY_CONT);
    i = new_var("i", TY_INT);
    sum = new_var("sum", TY_INT);
    k_loop = new_var("k_loop", TY_CONT);
    c = new_var("c", TY_BOOL);
    k_body = new_var("k_body", TY_CONT);
    k_done = new_var("k_done", TY_CONT);
    s2 = new_var("s2", TY_INT);
    i2 = new_var("i2", TY_INT);
    params[0] = i;
    params[1] = sum;

    /* the recursive handler: define k_done and k_body, then test the counter */
    {
        Term *done_term = call1(g_print_int, s_var(sum), s_var(k_exit));
        Term *body_term = let2(i2, OP_ADD, s_var(i), s_int(1),
                               let2(s2, OP_ADD, s_var(sum), s_var(i),
                                    jump2(s_var(k_loop), s_var(i2), s_var(s2))));
        Term *test;
        arms[0] = jump0(s_var(k_body));
        vals[0] = 1;
        test = mk_switch(s_var(c), 1, vals, arms, jump0(s_var(k_done)));
        test = let2(c, OP_LT, s_var(i), s_int(11), test);
        test = mk_letcont(k_body, 0, NULL, body_term, test, 0);
        loop_handler = mk_letcont(k_done, 0, NULL, done_term, test, 0);
    }
    body = mk_letcont(k_loop, 2, params, loop_handler,
                      jump2(s_var(k_loop), s_int(1), s_int(0)), 1);
    g_entry = new_fn("main", 0, NULL, k_exit, body, 0, 0);
}

/*
 * local function inc(x, ignored) return x + 1 end
 * local function pick(x) if x == 1 then return 20 else return 2 end
 * local function a(x) return inc(x, 0) end
 * local function b(x) return a(x) end
 * local function c(x) return b(x) end
 * local unused = 6 * 7
 * print(inc(41, 0) + inc(pick(4), 1) + c(1))
 */
static void build_inline(void)
{
    int k_exit;
    int k_b;
    int k_c;
    int va;
    int vb;
    int vc;
    int s1;
    int s2;
    int k_inc1;
    int k_pick;
    int v2;
    int dead;
    int inc;
    int pick;
    int fa;
    int fb;
    int fc;
    int x;
    int y;
    int k_ret;
    int t;
    int c;
    int vals[1];
    Term *arms[1];
    Term *body;
    Term *fn_body;

    k_exit = new_var("k_exit", TY_CONT);
    k_b = new_var("k_b", TY_CONT);
    k_c = new_var("k_c", TY_CONT);
    va = new_var("va", TY_INT);
    vb = new_var("vb", TY_INT);
    vc = new_var("vc", TY_INT);
    s1 = new_var("s1", TY_INT);
    s2 = new_var("s2", TY_INT);
    k_inc1 = new_var("k_inc1", TY_CONT);
    k_pick = new_var("k_pick", TY_CONT);
    v2 = new_var("v2", TY_INT);
    dead = new_var("dead", TY_INT);
    inc = g_nfns;
    pick = g_nfns + 1;
    fa = g_nfns + 2;
    fb = g_nfns + 3;
    fc = g_nfns + 4;

    x = new_var("x", TY_INT);
    y = new_var("y", TY_INT);
    k_ret = new_var("k_inc", TY_CONT);
    t = new_var("t", TY_INT);
    fn_body = let2(t, OP_ADD, s_var(x), s_int(1), jump1(s_var(k_ret), s_var(t)));
    (void)new_fn("inc", 2, (int[]){x, y}, k_ret, fn_body, 0, 0);

    x = new_var("x", TY_INT);
    k_ret = new_var("k_pick_fn", TY_CONT);
    c = new_var("c", TY_BOOL);
    arms[0] = jump1(s_var(k_ret), s_int(20));
    vals[0] = 1;
    fn_body = let2(c, OP_EQ, s_var(x), s_int(1),
                   mk_switch(s_var(c), 1, vals, arms, jump1(s_var(k_ret), s_int(2))));
    (void)new_fn("pick", 1, &x, k_ret, fn_body, 0, 0);

    /* a, b and c form a chain that is deeper than MAX_DEPTH */
    x = new_var("u", TY_INT);
    k_ret = new_var("k_a", TY_CONT);
    fn_body = call2(inc, s_var(x), s_int(0), s_var(k_ret));
    (void)new_fn("a", 1, &x, k_ret, fn_body, 0, 0);
    x = new_var("v", TY_INT);
    k_ret = new_var("k_b_fn", TY_CONT);
    fn_body = call1(fa, s_var(x), s_var(k_ret));
    (void)new_fn("b", 1, &x, k_ret, fn_body, 0, 0);
    x = new_var("w", TY_INT);
    k_ret = new_var("k_c_fn", TY_CONT);
    fn_body = call1(fb, s_var(x), s_var(k_ret));
    (void)new_fn("c", 1, &x, k_ret, fn_body, 0, 0);

    /* main */
    body = call1(g_print_int, s_var(s2), s_var(k_exit));
    body = let2(s2, OP_ADD, s_var(s1), s_var(vc), body);
    body = let2(s1, OP_ADD, s_var(va), s_var(vb), body);
    body = mk_letcont(k_c, 1, &vc, body, call1(fc, s_int(1), s_var(k_c)), 0);
    body = mk_letcont(k_b, 1, &vb, body, call2(inc, s_var(v2), s_int(1), s_var(k_b)), 0);
    body = mk_letcont(k_pick, 1, &v2, body, call1(pick, s_int(4), s_var(k_pick)), 0);
    body = mk_letcont(k_inc1, 1, &va, body, call2(inc, s_int(41), s_int(0), s_var(k_inc1)), 0);
    body = let2(dead, OP_MUL, s_int(6), s_int(7), body);
    g_entry = new_fn("main", 0, NULL, k_exit, body, 0, 0);
}

/*
 * local function find(n)
 *   local unused = n * 3
 *   if n == 3 then return 100 end
 *   return n * 2
 * end
 * print(find(3) + find(4))
 */
static void build_continuation(void)
{
    int dbl;
    int dn;
    int dacc;
    int dk_ret;
    int dc;
    int dm;
    int dacc2;
    int find;
    int k_exit;
    int n;
    int k_ret;
    int scale;
    int unused;
    int k_join;
    int tag;
    int v;
    int k_hit;
    int k_miss;
    int k_double;
    int m;
    int ignored;
    int hit;
    int b;
    int k_f1;
    int k_f2;
    int r1;
    int r2;
    int sum;
    int params[2];
    int vals[1];
    Term *arms[1];
    Term *body;
    Term *find_body;
    Term *main_body;

    /*
     * local function double(n, acc)
     *   if n == 0 then return acc end
     *   return double(n - 1, acc + 2)
     * end
     */
    dbl = g_nfns;
    dn = new_var("dn", TY_INT);
    dacc = new_var("dacc", TY_INT);
    dk_ret = new_var("k_dret", TY_CONT);
    dc = new_var("dc", TY_BOOL);
    dm = new_var("dm", TY_INT);
    dacc2 = new_var("dacc2", TY_INT);
    params[0] = dn;
    params[1] = dacc;
    body = call2(dbl, s_var(dm), s_var(dacc2), s_var(dk_ret));
    body = let2(dacc2, OP_ADD, s_var(dacc), s_int(2), body);
    body = let2(dm, OP_SUB, s_var(dn), s_int(1), body);
    arms[0] = jump1(s_var(dk_ret), s_var(dacc));
    vals[0] = 1;
    body = mk_switch(s_var(dc), 1, vals, arms, body);
    body = let2(dc, OP_EQ, s_var(dn), s_int(0), body);
    (void)new_fn("double", 2, params, dk_ret, body, 1, 0);

    find = g_nfns;
    k_exit = new_var("k_exit", TY_CONT);
    n = new_var("n", TY_INT);
    k_ret = new_var("k_ret", TY_CONT);
    scale = new_var("scale", TY_INT);
    unused = new_var("unused", TY_INT);
    k_join = new_var("k_join", TY_CONT);
    tag = new_var("tag", TY_INT);
    v = new_var("v", TY_INT);
    k_hit = new_var("k_hit", TY_CONT);
    k_miss = new_var("k_miss", TY_CONT);
    k_double = new_var("k_double", TY_CONT);
    m = new_var("m", TY_INT);
    ignored = new_var("ignored", TY_INT);
    hit = new_var("hit", TY_BOOL);
    b = new_var("b", TY_INT);

    /* if n = 3 then (let ignored = n * 10 in jump k_hit) else jump k_miss */
    arms[0] = let2(ignored, OP_MUL, s_var(n), s_int(10), jump0(s_var(k_hit)));
    vals[0] = 3;
    {
        Term *outer = mk_switch(s_var(n), 1, vals, arms, jump0(s_var(k_miss)));
        Term *hit_body;

        /* k_double (m): if n == scale then jump k_join (0, m + scale) else jump k_join (0, m) */
        arms[0] = jump2(s_var(k_join), s_int(0), s_var(m));
        vals[0] = 0;
        hit_body = mk_switch(s_var(hit), 1, vals, arms,
                             let2(b, OP_ADD, s_var(m), s_var(scale),
                                  jump2(s_var(k_join), s_int(0), s_var(b))));
        hit_body = let2(hit, OP_EQ, s_var(n), s_var(scale), hit_body);
        {
            Term *miss =
                mk_letcont(k_double, 1, &m, hit_body,
                           call2(dbl, s_var(n), s_int(0), s_var(k_double)), 0);
            find_body = mk_letcont(k_miss, 0, NULL, miss, outer, 0);
        }
    }
    find_body = mk_letcont(k_hit, 0, NULL, jump2(s_var(k_join), s_int(1), s_int(100)),
                           find_body, 0);
    /* k_join takes a tag the handler never reads, so the tag and its arguments are dropped */
    params[0] = tag;
    params[1] = v;
    find_body = mk_letcont(k_join, 2, params, jump1(s_var(k_ret), s_var(v)), find_body, 0);
    find_body = let1(scale, OP_CONST, s_int(2), find_body);
    find_body = let2(unused, OP_MUL, s_var(n), s_int(3), find_body);
    (void)new_fn("find", 1, &n, k_ret, find_body, 0, 0);

    k_f1 = new_var("k_f1", TY_CONT);
    k_f2 = new_var("k_f2", TY_CONT);
    r1 = new_var("r1", TY_INT);
    r2 = new_var("r2", TY_INT);
    sum = new_var("sum", TY_INT);
    main_body = let2(sum, OP_ADD, s_var(r1), s_var(r2), call1(g_print_int, s_var(sum), s_var(k_exit)));
    main_body = mk_letcont(k_f2, 1, &r2, main_body, call1(find, s_int(4), s_var(k_f2)), 0);
    main_body = mk_letcont(k_f1, 1, &r1, main_body, call1(find, s_int(3), s_var(k_f1)), 0);
    g_entry = new_fn("main", 0, NULL, k_exit, main_body, 0, 0);
}

static void reset_program(void)
{
    g_nvars = 0;
    g_nstrs = 0;
    g_nfns = 0;
    g_nterms = 0;
    g_entry = -1;
    memset(g_fns, 0, sizeof(g_fns));
    add_builtins();
}

static int build_program(const char *name)
{
    reset_program();
    if (strcmp(name, "hello") == 0) {
        build_hello();
    } else if (strcmp(name, "arithmetic") == 0) {
        build_arithmetic();
    } else if (strcmp(name, "branch") == 0) {
        build_branch();
    } else if (strcmp(name, "call") == 0) {
        build_call();
    } else if (strcmp(name, "loop") == 0) {
        build_loop();
    } else if (strcmp(name, "inline") == 0) {
        build_inline();
    } else if (strcmp(name, "continuation") == 0) {
        build_continuation();
    } else {
        return 0;
    }
    return 1;
}

/* ---------------------------------------------------------------------------------------- */
/* Printing the term                                                                        */
/* ---------------------------------------------------------------------------------------- */

static void show_simple(Simple s, char *buf, size_t cap)
{
    if (s.kind == S_VAR) {
        snprintf(buf, cap, "%s", g_vars[s.val].name);
    } else if (s.kind == S_FUN) {
        snprintf(buf, cap, "@%s", g_fns[s.val].name);
    } else if (s.type == TY_STR) {
        snprintf(buf, cap, "\"%s\"", g_strs[s.val]);
    } else if (s.type == TY_BOOL) {
        snprintf(buf, cap, "%s", s.val != 0 ? "true" : "false");
    } else {
        snprintf(buf, cap, "%d", s.val);
    }
}

static void indent(int n)
{
    int i;
    for (i = 0; i < n; i = i + 1) {
        fputc(' ', stderr);
    }
}

static void print_args(const Simple *arg, int nargs)
{
    int i;
    for (i = 0; i < nargs; i = i + 1) {
        char buf[64];
        show_simple(arg[i], buf, sizeof buf);
        fprintf(stderr, "%s%s", i == 0 ? "" : ", ", buf);
    }
}

static void print_term(Term *t, int ind)
{
    int i;
    if (t->kind == K_LET) {
        char a0[64];
        char a1[64];
        indent(ind);
        fprintf(stderr, "let %s : %s = ", g_vars[t->u.let.var].name,
                TY_NAME[g_vars[t->u.let.var].type]);
        show_simple(t->u.let.arg[0], a0, sizeof a0);
        if (t->u.let.nargs == 1) {
            fprintf(stderr, "%s", a0);
        } else {
            show_simple(t->u.let.arg[1], a1, sizeof a1);
            fprintf(stderr, "%s %s %s", a0, OP_NAME[t->u.let.op], a1);
        }
        fprintf(stderr, " in\n");
        print_term(t->u.let.body, ind);
    } else if (t->kind == K_LETCONT) {
        indent(ind);
        fprintf(stderr, "let_cont %s (", g_vars[t->u.letcont.cont].name);
        for (i = 0; i < t->u.letcont.nparam; i = i + 1) {
            int p = t->u.letcont.param[i];
            fprintf(stderr, "%s%s : %s", i == 0 ? "" : ", ", g_vars[p].name, TY_NAME[g_vars[p].type]);
        }
        fprintf(stderr, ") =\n");
        print_term(t->u.letcont.handler, ind + 2);
        indent(ind);
        fprintf(stderr, "in\n");
        print_term(t->u.letcont.body, ind);
    } else if (t->kind == K_APPLY) {
        char callee[64];
        char k[64];
        indent(ind);
        show_simple(t->u.app.callee, callee, sizeof callee);
        show_simple(t->u.app.k, k, sizeof k);
        fprintf(stderr, "apply %s (", callee);
        print_args(t->u.app.arg, t->u.app.nargs);
        fprintf(stderr, ") %s\n", k);
    } else if (t->kind == K_CONT) {
        char k[64];
        indent(ind);
        show_simple(t->u.cont.k, k, sizeof k);
        fprintf(stderr, "apply_cont %s (", k);
        print_args(t->u.cont.arg, t->u.cont.nargs);
        fprintf(stderr, ")\n");
    } else {
        char scrut[64];
        indent(ind);
        show_simple(t->u.sw.scrut, scrut, sizeof scrut);
        fprintf(stderr, "switch %s {\n", scrut);
        for (i = 0; i < t->u.sw.ncase; i = i + 1) {
            int val = t->u.sw.case_val[i];
            indent(ind + 2);
            if (t->u.sw.scrut.type == TY_BOOL) {
                fprintf(stderr, "%s ->\n", val != 0 ? "true" : "false");
            } else {
                fprintf(stderr, "%d ->\n", val);
            }
            print_term(t->u.sw.case_body[i], ind + 4);
        }
        indent(ind + 2);
        fprintf(stderr, "default ->\n");
        print_term(t->u.sw.deflt, ind + 4);
        indent(ind);
        fprintf(stderr, "}\n");
    }
}

static void print_params(const Fn *fn)
{
    int i;
    for (i = 0; i < fn->nparam; i = i + 1) {
        int p = fn->param[i];
        fprintf(stderr, "%s%s : %s", i == 0 ? "" : ", ", g_vars[p].name, TY_NAME[g_vars[p].type]);
    }
}

static void print_program(void)
{
    int f;
    for (f = 0; f < g_nfns; f = f + 1) {
        Fn *fn = &g_fns[f];
        if (fn->builtin != 0) {
            fprintf(stderr, "external fun %s (", fn->name);
            print_params(fn);
            fprintf(stderr, ") {%s : cont}\n", g_vars[fn->kret].name);
        } else {
            fprintf(stderr, "fun %s (", fn->name);
            print_params(fn);
            fprintf(stderr, ") {%s : cont}:\n", g_vars[fn->kret].name);
            print_term(fn->body, 2);
        }
        fprintf(stderr, "\n");
    }
}

/* ---------------------------------------------------------------------------------------- */
/* Simplify: helpers                                                                        */
/* ---------------------------------------------------------------------------------------- */

typedef struct {
    Term *handler;
    int nparam;
    int param[MAXP];
    int dropped[MAXP]; /* arguments the handler never reads, for a kept continuation */
    int ndeaf;
    int recursive;
    int linear;
} ContInfo;

static struct {
    int nval;
    struct {
        int var;
        Simple s;
    } val[MAXB];
    int ncont;
    struct {
        int var;
        ContInfo ci;
    } cont[MAXB];
} g_env;

static int g_changed;

static void note(const char *fmt, ...)
{
    va_list ap;
    fprintf(stderr, "  note: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fprintf(stderr, "\n");
}

static Simple resolve(Simple s)
{
    int i;
    if (s.kind != S_VAR) {
        return s;
    }
    for (i = g_env.nval - 1; i >= 0; i = i - 1) {
        if (g_env.val[i].var == s.val) {
            return g_env.val[i].s;
        }
    }
    return s;
}

static void env_push_val(int var, Simple s)
{
    if (g_env.nval >= MAXB) { // GCOVR_EXCL_BR_LINE: the examples nest far below MAXB
        abort();              // GCOVR_EXCL_LINE: see above
    }
    g_env.val[g_env.nval].var = var;
    g_env.val[g_env.nval].s = resolve(s);
    g_env.nval = g_env.nval + 1;
}

static void env_push_cont(int var, ContInfo ci)
{
    if (g_env.ncont >= MAXB) { // GCOVR_EXCL_BR_LINE: the examples nest far below MAXB
        abort();               // GCOVR_EXCL_LINE: see above
    }
    g_env.cont[g_env.ncont].var = var;
    g_env.cont[g_env.ncont].ci = ci;
    g_env.ncont = g_env.ncont + 1;
}

static ContInfo *find_cont(int var)
{
    int i;
    for (i = g_env.ncont - 1; i >= 0; i = i - 1) {
        if (g_env.cont[i].var == var) {
            return &g_env.cont[i].ci;
        }
    }
    return NULL;
}

/* Does the term use the variable anywhere other than as a binder? */
static int uses_var(Term *t, int var)
{
    int i;
    if (t->kind == K_LET) {
        int j;
        for (j = 0; j < t->u.let.nargs; j = j + 1) {
            if (t->u.let.arg[j].kind == S_VAR && t->u.let.arg[j].val == var) {
                return 1;
            }
        }
        return uses_var(t->u.let.body, var);
    }
    if (t->kind == K_LETCONT) {
        if (uses_var(t->u.letcont.handler, var)) {
            return 1;
        }
        return uses_var(t->u.letcont.body, var);
    }
    if (t->kind == K_APPLY) {
        if (t->u.app.k.val == var) {
            return 1;
        }
        for (i = 0; i < t->u.app.nargs; i = i + 1) {
            if (t->u.app.arg[i].kind == S_VAR && t->u.app.arg[i].val == var) {
                return 1;
            }
        }
        return 0;
    }
    if (t->kind == K_CONT) {
        if (t->u.cont.k.val == var) {
            return 1;
        }
        for (i = 0; i < t->u.cont.nargs; i = i + 1) {
            if (t->u.cont.arg[i].kind == S_VAR && t->u.cont.arg[i].val == var) {
                return 1;
            }
        }
        return 0;
    }
    if (t->u.sw.scrut.val == var) {
        return 1;
    }
    for (i = 0; i < t->u.sw.ncase; i = i + 1) {
        if (uses_var(t->u.sw.case_body[i], var)) {
            return 1;
        }
    }
    return uses_var(t->u.sw.deflt, var);
}

/*
 * Count the uses of a continuation. This IR has no first-class continuations: one is only ever
 * named as the continuation of an apply or apply_cont, never passed as an argument, so those two
 * positions are the whole story.
 */
static void count_cont(Term *t, int cont, int *all, int *applied)
{
    int i;
    if (t->kind == K_LET) {
        count_cont(t->u.let.body, cont, all, applied);
    } else if (t->kind == K_LETCONT) {
        count_cont(t->u.letcont.handler, cont, all, applied);
        count_cont(t->u.letcont.body, cont, all, applied);
    } else if (t->kind == K_APPLY) {
        if (t->u.app.k.val == cont) {
            *all = *all + 1;
        }
    } else if (t->kind == K_CONT) {
        if (t->u.cont.k.val == cont) {
            *all = *all + 1;
            *applied = *applied + 1;
        }
    } else {
        for (i = 0; i < t->u.sw.ncase; i = i + 1) {
            count_cont(t->u.sw.case_body[i], cont, all, applied);
        }
        count_cont(t->u.sw.deflt, cont, all, applied);
    }
}

static int term_size(Term *t)
{
    int i;
    int n = 1;
    if (t->kind == K_LET) {
        return n + term_size(t->u.let.body);
    }
    if (t->kind == K_LETCONT) {
        return n + term_size(t->u.letcont.handler) + term_size(t->u.letcont.body);
    }
    if (t->kind == K_APPLY || t->kind == K_CONT) {
        return n;
    }
    for (i = 0; i < t->u.sw.ncase; i = i + 1) {
        n = n + term_size(t->u.sw.case_body[i]);
    }
    return n + term_size(t->u.sw.deflt);
}

/* ---------------------------------------------------------------------------------------- */
/* Simplify, pass 1: constants, aliases, switches, dead lets and continuations              */
/* ---------------------------------------------------------------------------------------- */

static int fold_const(int op, Simple a, Simple b, Simple *out)
{
    if (op == OP_ADD) {
        *out = s_int(a.val + b.val);
    } else if (op == OP_SUB) {
        *out = s_int(a.val - b.val);
    } else if (op == OP_MUL) {
        *out = s_int(a.val * b.val);
    } else if (op == OP_LT) {
        *out = s_bool(a.val < b.val);
    } else {
        *out = s_bool(a.val == b.val);
    }
    return 1;
}

static Term *pass1(Term *t)
{
    if (t->kind == K_LET) {
        Simple a0 = resolve(t->u.let.arg[0]);
        Simple a1 = resolve(t->u.let.arg[1]);
        int var = t->u.let.var;
        int saved;
        int changed;
        Term *body;
        char show0[64];
        if (t->u.let.op == OP_CONST) {
            show_simple(a0, show0, sizeof show0);
            note("propagate %s = %s into its uses", g_vars[var].name, show0);
            saved = g_env.nval;
            env_push_val(var, a0);
            body = pass1(t->u.let.body);
            g_env.nval = saved;
            g_changed = 1;
            return body;
        }
        if (t->u.let.op == OP_ALIAS) {
            show_simple(a0, show0, sizeof show0);
            note("alias %s := %s", g_vars[var].name, show0);
            saved = g_env.nval;
            env_push_val(var, a0);
            body = pass1(t->u.let.body);
            g_env.nval = saved;
            g_changed = 1;
            return body;
        }
        if (a0.kind == S_CST && a1.kind == S_CST) {
            Simple folded = s_int(0);
            char show1[64];
            char shown[64];
            (void)fold_const(t->u.let.op, a0, a1, &folded);
            show_simple(a0, show0, sizeof show0);
            show_simple(a1, show1, sizeof show1);
            show_simple(folded, shown, sizeof shown);
            note("fold %s = %s %s %s = %s", g_vars[var].name, show0, OP_NAME[t->u.let.op], show1,
                 shown);
            saved = g_env.nval;
            env_push_val(var, folded);
            body = pass1(t->u.let.body);
            g_env.nval = saved;
            g_changed = 1;
            return body;
        }
        body = pass1(t->u.let.body);
        if (!uses_var(body, var)) {
            note("drop let %s, nothing reads it", g_vars[var].name);
            g_changed = 1;
            return body;
        }
        changed = (int)(body != t->u.let.body) | (int)!simple_eq(a0, t->u.let.arg[0])
                  | (int)!simple_eq(a1, t->u.let.arg[1]);
        if (changed) {
            g_changed = 1;
            return mk_let(var, t->u.let.op, a0, a1, body);
        }
        return t;
    }
    if (t->kind == K_LETCONT) {
        int cont = t->u.letcont.cont;
        Term *handler = pass1(t->u.letcont.handler);
        Term *body = pass1(t->u.letcont.body);
        if (!uses_var(body, cont)) {
            note("drop continuation %s, the body never jumps to it", g_vars[cont].name);
            g_changed = 1;
            return body;
        }
        if (handler != t->u.letcont.handler || body != t->u.letcont.body) {
            g_changed = 1;
            return mk_letcont(cont, t->u.letcont.nparam, t->u.letcont.param, handler, body,
                              t->u.letcont.recursive);
        }
        return t;
    }
    if (t->kind == K_APPLY) {
        Simple callee = resolve(t->u.app.callee);
        Simple k = resolve(t->u.app.k);
        Simple args[MAXA];
        int i;
        int diff = 0;
        int changed;
        for (i = 0; i < t->u.app.nargs; i = i + 1) {
            args[i] = resolve(t->u.app.arg[i]);
            if (!simple_eq(args[i], t->u.app.arg[i])) {
                diff = 1;
            }
        }
        changed = diff | (int)!simple_eq(callee, t->u.app.callee) | (int)!simple_eq(k, t->u.app.k);
        if (!changed) {
            return t;
        }
        g_changed = 1;
        return mk_apply(callee, t->u.app.nargs, args, k);
    }
    if (t->kind == K_CONT) {
        Simple k = resolve(t->u.cont.k);
        Simple args[MAXA];
        int i;
        int diff = 0;
        int changed;
        for (i = 0; i < t->u.cont.nargs; i = i + 1) {
            args[i] = resolve(t->u.cont.arg[i]);
            if (!simple_eq(args[i], t->u.cont.arg[i])) {
                diff = 1;
            }
        }
        changed = diff | (int)!simple_eq(k, t->u.cont.k);
        if (!changed) {
            return t;
        }
        g_changed = 1;
        return mk_cont(k, t->u.cont.nargs, args);
    }
    /* switch */
    {
        Simple scrut = resolve(t->u.sw.scrut);
        int i;
        if (scrut.kind == S_CST) {
            int chosen = -1;
            Term *pick;
            char show[64];
            char named[64];
            for (i = 0; i < t->u.sw.ncase; i = i + 1) {
                if (t->u.sw.case_val[i] == scrut.val) {
                    chosen = i;
                }
            }
            show_simple(scrut, show, sizeof show);
            show_simple(t->u.sw.scrut, named, sizeof named);
            note("switch on %s = %s: keep %s", named, show,
                 chosen >= 0 ? "that arm" : "the default");
            g_changed = 1;
            pick = chosen >= 0 ? t->u.sw.case_body[chosen] : t->u.sw.deflt;
            return pass1(pick);
        }
        {
            Term *arms[MAXC];
            Term *deflt;
            int diff = 0;
            int changed;
            for (i = 0; i < t->u.sw.ncase; i = i + 1) {
                arms[i] = pass1(t->u.sw.case_body[i]);
                if (arms[i] != t->u.sw.case_body[i]) {
                    diff = 1;
                }
            }
            deflt = pass1(t->u.sw.deflt);
            changed = diff | (int)(deflt != t->u.sw.deflt) | (int)!simple_eq(scrut, t->u.sw.scrut);
            if (!changed) {
                return t;
            }
            g_changed = 1;
            return mk_switch(scrut, t->u.sw.ncase, t->u.sw.case_val, arms, deflt);
        }
    }
}

/* ---------------------------------------------------------------------------------------- */
/* Simplify, pass 2: inlining, specialisation, continuation cleanup                         */
/* ---------------------------------------------------------------------------------------- */

static int all_constant(int nargs, const Simple *args)
{
    int i;
    for (i = 0; i < nargs; i = i + 1) {
        if (args[i].kind != S_CST) {
            return 0;
        }
    }
    return 1;
}

static Term *pass2(Term *t, int depth)
{
    if (t->kind == K_LET) {
        int saved = g_env.nval;
        Term *body;
        if (t->u.let.op == OP_ALIAS) {
            env_push_val(t->u.let.var, resolve(t->u.let.arg[0]));
        }
        body = pass2(t->u.let.body, depth);
        g_env.nval = saved;
        if (body == t->u.let.body) {
            return t;
        }
        g_changed = 1;
        return mk_let(t->u.let.var, t->u.let.op, t->u.let.arg[0], t->u.let.arg[1], body);
    }
    if (t->kind == K_LETCONT) {
        int cont = t->u.letcont.cont;
        int saved = g_env.ncont;
        int nall = 0;
        int napp = 0;
        ContInfo ci;
        Term *handler;
        Term *body;
        int dead[MAXP];
        int ndeaf = 0;
        int keep = 0;
        int params[MAXP];
        int i;

        /* A continuation used exactly once, by apply_cont, is a join point: inline it. */
        count_cont(t->u.letcont.body, cont, &nall, &napp);
        ci.handler = NULL;
        ci.nparam = t->u.letcont.nparam;
        ci.recursive = t->u.letcont.recursive;
        ci.linear = t->u.letcont.recursive == 0 && nall == 1 && napp == 1;
        for (i = 0; i < t->u.letcont.nparam; i = i + 1) {
            ci.param[i] = t->u.letcont.param[i];
            dead[i] = ci.linear == 0 && !uses_var(t->u.letcont.handler, t->u.letcont.param[i]);
            ci.dropped[i] = dead[i];
            if (dead[i]) {
                ndeaf = ndeaf + 1;
            }
        }
        ci.ndeaf = ndeaf;
        env_push_cont(cont, ci);
        handler = pass2(t->u.letcont.handler, depth);
        g_env.cont[g_env.ncont - 1].ci.handler = handler;
        body = pass2(t->u.letcont.body, depth);
        g_env.ncont = saved;
        if (t->u.letcont.recursive) {
            note("keep recursive continuation %s, its jumps to itself forbid inlining",
                 g_vars[cont].name);
        } else if (ci.linear) {
            note("drop let_cont %s, its one use was inlined", g_vars[cont].name);
            g_changed = 1;
            return body;
        } else if (nall > 1) {
            note("keep continuation %s, %d uses", g_vars[cont].name, nall);
        }
        if (ndeaf > 0) {
            for (i = 0; i < t->u.letcont.nparam; i = i + 1) {
                if (dead[i]) {
                    note("drop parameter %s of %s, the handler never reads it",
                         g_vars[t->u.letcont.param[i]].name, g_vars[cont].name);
                } else {
                    params[keep] = t->u.letcont.param[i];
                    keep = keep + 1;
                }
            }
            g_changed = 1;
            return mk_letcont(cont, keep, params, handler, body, t->u.letcont.recursive);
        }
        if (handler != t->u.letcont.handler || body != t->u.letcont.body) {
            g_changed = 1;
            return mk_letcont(cont, t->u.letcont.nparam, t->u.letcont.param, handler, body,
                              t->u.letcont.recursive);
        }
        return t;
    }
    if (t->kind == K_APPLY) {
        Simple callee = resolve(t->u.app.callee);
        Fn *fn = &g_fns[callee.val];
        if (fn->builtin != 0) {
            note("apply %s: no Flambda code, keep the call", fn->name);
        } else if (fn->recursive) {
            note("apply %s: recursive, keep the call", fn->name);
        } else if (term_size(fn->body) > INLINE_MAX) {
            note("apply %s: size %d > %d, keep the call", fn->name, term_size(fn->body),
                 INLINE_MAX);
        } else if (depth >= MAX_DEPTH) {
            note("apply %s: inlining depth %d reached the limit of %d, keep the call", fn->name,
                 depth, MAX_DEPTH);
        } else {
            Simple args[MAXA];
            int i;
            Term *s;
            int allconst;
            for (i = 0; i < t->u.app.nargs; i = i + 1) {
                args[i] = resolve(t->u.app.arg[i]);
            }
            allconst = all_constant(t->u.app.nargs, args);
            s = mk_let(fn->kret, OP_ALIAS, resolve(t->u.app.k), s_int(0), fn->body);
            for (i = fn->nparam - 1; i >= 0; i = i - 1) {
                s = mk_let(fn->param[i], OP_ALIAS, args[i], s_int(0), s);
            }
            if (allconst) {
                note("specialise %s, its arguments are constant, then inline it (size %d)",
                     fn->name, term_size(fn->body));
            } else {
                note("inline %s (size %d)", fn->name, term_size(fn->body));
            }
            g_changed = 1;
            return pass2(s, depth + 1);
        }
        {
            Simple k = resolve(t->u.app.k);
            Simple args[MAXA];
            int i;
            int diff = 0;
            int changed;
            for (i = 0; i < t->u.app.nargs; i = i + 1) {
                args[i] = resolve(t->u.app.arg[i]);
                if (!simple_eq(args[i], t->u.app.arg[i])) {
                    diff = 1;
                }
            }
            changed = diff | (int)!simple_eq(callee, t->u.app.callee) | (int)!simple_eq(k, t->u.app.k);
            if (!changed) {
                return t;
            }
            g_changed = 1;
            return mk_apply(callee, t->u.app.nargs, args, k);
        }
    }
    if (t->kind == K_CONT) {
        Simple k = resolve(t->u.cont.k);
        ContInfo *ci = find_cont(k.val);
        if (ci != NULL && ci->linear) {
            Term *s = ci->handler;
            int i;
            for (i = ci->nparam - 1; i >= 0; i = i - 1) {
                s = mk_let(ci->param[i], OP_ALIAS, resolve(t->u.cont.arg[i]), s_int(0), s);
            }
            note("inline continuation %s at its one use", g_vars[k.val].name);
            g_changed = 1;
            return s;
        }
        {
            Simple args[MAXA];
            int n = 0;
            int i;
            int diff = 0;
            for (i = 0; i < t->u.cont.nargs; i = i + 1) {
                Simple a = resolve(t->u.cont.arg[i]);
                if (ci != NULL && ci->dropped[i]) {
                    diff = 1;
                } else {
                    args[n] = a;
                    if (n != i) {
                        diff = 1;
                    }
                    n = n + 1;
                }
            }
            if (!diff && simple_eq(k, t->u.cont.k)) {
                return t;
            }
            g_changed = 1;
            return mk_cont(k, n, args);
        }
    }
    /* switch */
    {
        Term *arms[MAXC];
        Term *deflt;
        int i;
        int diff = 0;
        int changed;
        Simple scrut = resolve(t->u.sw.scrut);
        for (i = 0; i < t->u.sw.ncase; i = i + 1) {
            arms[i] = pass2(t->u.sw.case_body[i], depth);
            if (arms[i] != t->u.sw.case_body[i]) {
                diff = 1;
            }
        }
        deflt = pass2(t->u.sw.deflt, depth);
        changed = diff | (int)(deflt != t->u.sw.deflt) | (int)!simple_eq(scrut, t->u.sw.scrut);
        if (!changed) {
            return t;
        }
        g_changed = 1;
        return mk_switch(scrut, t->u.sw.ncase, t->u.sw.case_val, arms, deflt);
    }
}

/* ---------------------------------------------------------------------------------------- */
/* The stage that runs both passes to a fixpoint                                            */
/* ---------------------------------------------------------------------------------------- */

static void stage_simplify(void)
{
    int round;
    fprintf(stderr, "== stage_simplify: Simplify, to a fixpoint\n");
    for (round = 1; round <= MAX_ROUNDS; round = round + 1) { // GCOVR_EXCL_BR_LINE: a cap for a bug, not a path
        int f;
        int changed1;
        int changed2;
        fprintf(stderr, "\n-- round %d, pass 1: propagate, fold, switch, dead lets and "
                        "continuations\n", round);
        g_changed = 0;
        for (f = 0; f < g_nfns; f = f + 1) {
            if (g_fns[f].builtin == 0) {
                g_fns[f].body = pass1(g_fns[f].body);
            }
        }
        changed1 = g_changed;
        print_program();
        fprintf(stderr, "-- round %d, pass 2: inline, specialise, continuation cleanup\n", round);
        g_changed = 0;
        g_fns[g_entry].body = pass2(g_fns[g_entry].body, 0);
        for (f = 0; f < g_nfns; f = f + 1) {
            if (g_fns[f].builtin == 0 && f != g_entry) {
                g_fns[f].body = pass2(g_fns[f].body, 0);
            }
        }
        changed2 = g_changed;
        print_program();
        if (changed1 == 0 && changed2 == 0) {
            fprintf(stderr, "-- fixpoint after %d round(s)\n", round);
            break;
        }
    }
}

/* ---------------------------------------------------------------------------------------- */
/* The interpreter                                                                          */
/* ---------------------------------------------------------------------------------------- */

typedef struct {
    int type;
    long v;
} Value;

typedef struct {
    int nparam;
    int param[MAXP];
    Term *handler;
    Value *env;
    int is_exit;
} Frame;

static Frame g_frames[MAXFRAMES];
static int g_nframes;
static Value g_envpool[MAXENV][MAXV];
static int g_envused;
static int g_nvars_run;

static void show_value(Value v, char *buf, size_t cap)
{
    if (v.type == TY_STR) {
        snprintf(buf, cap, "\"%s\"", g_strs[v.v]);
    } else if (v.type == TY_BOOL) {
        snprintf(buf, cap, "%s", v.v != 0 ? "true" : "false");
    } else {
        snprintf(buf, cap, "%ld", v.v);
    }
}

static Value *env_alloc(void)
{
    Value *e;
    if (g_envused >= MAXENV) { // GCOVR_EXCL_BR_LINE: the examples need a few dozen activations
        abort();               // GCOVR_EXCL_LINE: see above
    }
    e = g_envpool[g_envused];
    g_envused = g_envused + 1;
    return e;
}

static Value eval_simple(Simple s, Value *env)
{
    Value v;
    if (s.kind == S_VAR) {
        return env[s.val];
    }
    v.type = s.type;
    v.v = s.val;
    return v;
}

static void eval(Term *t, Value *env);

static void jump_to(Simple k, int nargs, const Simple *arg, Value *env)
{
    Value kv = eval_simple(k, env);
    Frame *fr = &g_frames[kv.v];
    Value *ne;
    int i;
    if (fr->is_exit != 0) {
        return;
    }
    ne = env_alloc();
    memcpy(ne, fr->env, (size_t)g_nvars_run * sizeof(Value));
    for (i = 0; i < nargs; i = i + 1) {
        ne[fr->param[i]] = eval_simple(arg[i], env);
    }
    fprintf(stderr, "  jump %s (", g_vars[k.val].name);
    for (i = 0; i < nargs; i = i + 1) {
        char buf[64];
        Value av = eval_simple(arg[i], env);
        show_value(av, buf, sizeof buf);
        fprintf(stderr, "%s%s", i == 0 ? "" : ", ", buf);
    }
    fprintf(stderr, ")\n");
    eval(fr->handler, ne);
}

static void eval(Term *t, Value *env)
{
    int i;
    if (t->kind == K_LET) {
        Value x = eval_simple(t->u.let.arg[0], env);
        Value y = eval_simple(t->u.let.arg[1], env);
        Value v;
        long r = 0;
        if (t->u.let.op == OP_ADD) {
            r = x.v + y.v;
        } else if (t->u.let.op == OP_SUB) {
            r = x.v - y.v;
        } else if (t->u.let.op == OP_MUL) {
            r = x.v * y.v;
        } else if (t->u.let.op == OP_LT) {
            r = x.v < y.v;
        } else {
            r = x.v == y.v;
        }
        v.type = (t->u.let.op == OP_LT || t->u.let.op == OP_EQ) ? TY_BOOL : TY_INT;
        v.v = r;
        env[t->u.let.var] = v;
        eval(t->u.let.body, env);
        return;
    }
    if (t->kind == K_LETCONT) {
        int idx = g_nframes;
        Frame *fr;
        Value cv;
        g_nframes = g_nframes + 1;
        fr = &g_frames[idx];
        fr->nparam = t->u.letcont.nparam;
        for (i = 0; i < t->u.letcont.nparam; i = i + 1) {
            fr->param[i] = t->u.letcont.param[i];
        }
        fr->handler = t->u.letcont.handler;
        fr->is_exit = 0;
        fr->env = env_alloc();
        memcpy(fr->env, env, (size_t)g_nvars_run * sizeof(Value));
        cv.type = TY_CONT;
        cv.v = idx;
        fr->env[t->u.letcont.cont] = cv;
        env[t->u.letcont.cont] = cv;
        eval(t->u.letcont.body, env);
        return;
    }
    if (t->kind == K_APPLY) {
        Value fv = eval_simple(t->u.app.callee, env);
        Fn *fn = &g_fns[fv.v];
        Value *ne;
        if (fn->builtin != 0) {
            Value av = eval_simple(t->u.app.arg[0], env);
            char buf[64];
            show_value(av, buf, sizeof buf);
            if (fn->builtin == 1) {
                printf("%ld\n", av.v);
            } else {
                printf("%s\n", g_strs[av.v]);
            }
            fprintf(stderr, "  call %s (%s)\n", fn->name, buf);
            jump_to(t->u.app.k, 0, NULL, env);
            return;
        }
        ne = env_alloc();
        for (i = 0; i < g_nvars_run; i = i + 1) {
            ne[i].type = TY_INT;
            ne[i].v = 0;
        }
        for (i = 0; i < fn->nparam; i = i + 1) {
            ne[fn->param[i]] = eval_simple(t->u.app.arg[i], env);
        }
        ne[fn->kret] = eval_simple(t->u.app.k, env);
        fprintf(stderr, "  call %s (", fn->name);
        for (i = 0; i < t->u.app.nargs; i = i + 1) {
            char buf[64];
            Value av = eval_simple(t->u.app.arg[i], env);
            show_value(av, buf, sizeof buf);
            fprintf(stderr, "%s%s", i == 0 ? "" : ", ", buf);
        }
        fprintf(stderr, ")\n");
        eval(fn->body, ne);
        return;
    }
    if (t->kind == K_CONT) {
        jump_to(t->u.cont.k, t->u.cont.nargs, t->u.cont.arg, env);
        return;
    }
    {
        Value sv = eval_simple(t->u.sw.scrut, env);
        char buf[64];
        char named[64];
        show_value(sv, buf, sizeof buf);
        show_simple(t->u.sw.scrut, named, sizeof named);
        for (i = 0; i < t->u.sw.ncase; i = i + 1) {
            if (t->u.sw.case_val[i] == sv.v) {
                fprintf(stderr, "  switch %s = %s, take arm\n", named, buf);
                eval(t->u.sw.case_body[i], env);
                return;
            }
        }
        fprintf(stderr, "  switch %s = %s, take default\n", named, buf);
        eval(t->u.sw.deflt, env);
    }
}

static void stage_run(void)
{
    int k_exit;
    Value *env;
    int i;
    fprintf(stderr, "== stage_run: interpret the simplified program\n");
    g_nframes = 0;
    g_envused = 0;
    g_nvars_run = g_nvars;
    k_exit = g_fns[g_entry].kret;
    g_frames[0].nparam = 1;
    g_frames[0].param[0] = k_exit;
    g_frames[0].handler = NULL;
    g_frames[0].env = NULL;
    g_frames[0].is_exit = 1;
    g_nframes = 1;
    env = env_alloc();
    for (i = 0; i < g_nvars_run; i = i + 1) {
        env[i].type = TY_INT;
        env[i].v = 0;
    }
    {
        Value exitv;
        exitv.type = TY_CONT;
        exitv.v = 0;
        env[k_exit] = exitv;
    }
    eval(g_fns[g_entry].body, env);
}

/* ---------------------------------------------------------------------------------------- */
/* The first stage and main                                                                 */
/* ---------------------------------------------------------------------------------------- */

static void stage_term(void)
{
    fprintf(stderr, "== stage_term: the program in CPS\n");
    print_program();
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }
    if (build_program(argv[1]) == 0) {
        fprintf(stderr, "unknown example: %s\n", argv[1]);
        return 2;
    }
    stage_term();
    stage_simplify();
    stage_run();
    return 0;
}
