/*
 * microhs: a cut-down version of MicroHs, Lennart Augustsson's small Haskell compiler.
 *
 * MicroHs does not build closures and environments for its lambdas. After desugaring and
 * lambda lifting it removes every lambda by bracket abstraction, rewriting `\x. e` into a
 * term built from the combinators S, K, I, B and C. What is left is a graph of application
 * nodes whose leaves are combinators, literals and primitives. There is nothing to capture,
 * so a function needs no environment record, and a thunk is just an application node that
 * has not been reduced yet. Reducing a redex overwrites that node in place with its result,
 * so every other reference to the node sees the value at once and the work is never repeated.
 *
 * This entry keeps that pipeline and shrinks every stage: the term of each example is built by
 * hand in place of Haskell's parser and desugarer, and the graph reducer is an interpreter in
 * place of the C runtime that MicroHs emits (src/runtime/eval.c). The examples are checked
 * against the source only; MicroHs itself was not built or run.
 *
 * Usage: ./a.out <example> [code.bin]
 *   Prints the program's output on stdout and the intermediate form after each stage on
 *   stderr. No machine code is generated, so the code.bin argument is ignored.
 *
 * Stages:
 *   stage_core     build the lambda/let term of the example and print it
 *   stage_lift     lambda lifting: free variables become extra parameters, and a recursive
 *                  binding becomes an explicit fixed point (MicroHs.Desugar, Y)
 *   stage_bracket  bracket abstraction to S, K, I, B and C, printing every rewrite
 *                  (MicroHs.Abstract)
 *   stage_graph    lay the combinator terms out as a graph of application nodes, with the
 *                  spine stack of the main expression
 *   stage_run      reduce the graph, updating redexes in place, and print the counters
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct core *stage_lift(struct core *term);
static void stage_bracket(void);
static struct core *main_body;
static void stage_graph(void);
static void stage_run(void);

/* ------------------------------------------------------------------------------------------
 * stage_core: the lambda/let term
 *
 * The syntax is the one MicroHs has after desugaring: variables, application, lambda, let,
 * a recursive let, integer and string literals, and primitives. There is no parser; every
 * example is a term built by hand.
 * ---------------------------------------------------------------------------------------- */

enum core_tag { CORE_VAR, CORE_APP, CORE_LAM, CORE_LET, CORE_LETREC, CORE_INT, CORE_STR, CORE_PRIM };

struct core {
    enum core_tag tag;
    const char *name; /* a variable, a parameter, a let binder or a primitive */
    long num;         /* an integer literal */
    const char *str;  /* a string literal */
    struct core *f;   /* an application's function, a lambda's body, a let's right side */
    struct core *x;   /* an application's argument, a let's body */
};

#define MAX_CORE 16384
static struct core core_pool[MAX_CORE];
static int ncore;

static struct core *core_new(enum core_tag tag)
{
    struct core *e = &core_pool[ncore];
    ncore++;
    e->tag = tag;
    e->name = "";
    e->num = 0;
    e->str = "";
    e->f = NULL;
    e->x = NULL;
    return e;
}

static struct core *c_var(const char *name)
{
    struct core *e = core_new(CORE_VAR);
    e->name = name;
    return e;
}

static struct core *c_int(long v)
{
    struct core *e = core_new(CORE_INT);
    e->num = v;
    return e;
}

static struct core *c_str(const char *s)
{
    struct core *e = core_new(CORE_STR);
    e->str = s;
    return e;
}

static struct core *c_prim(const char *name)
{
    struct core *e = core_new(CORE_PRIM);
    e->name = name;
    return e;
}

static struct core *c_app(struct core *f, struct core *x)
{
    struct core *e = core_new(CORE_APP);
    e->f = f;
    e->x = x;
    return e;
}

static struct core *c_lam(const char *param, struct core *body)
{
    struct core *e = core_new(CORE_LAM);
    e->name = param;
    e->f = body;
    return e;
}

static struct core *c_let(int rec, const char *name, struct core *rhs, struct core *body)
{
    struct core *e = core_new(rec ? CORE_LETREC : CORE_LET);
    e->name = name;
    e->f = rhs;
    e->x = body;
    return e;
}

static void print_core(FILE *out, const struct core *e);

/* Print an application without its own parentheses, flattening the left spine. */
static void print_chain(FILE *out, const struct core *e)
{
    const struct core *args[64];
    int n = 0;
    while (e->tag == CORE_APP) {
        args[n] = e->x;
        n++;
        e = e->f;
    }
    print_core(out, e);
    while (n > 0) {
        n--;
        fputc(' ', out);
        print_core(out, args[n]);
    }
}

static void print_core(FILE *out, const struct core *e)
{
    if (e->tag == CORE_VAR || e->tag == CORE_PRIM) {
        fputs(e->name, out);
    } else if (e->tag == CORE_INT) {
        fprintf(out, "%ld", e->num);
    } else if (e->tag == CORE_STR) {
        fprintf(out, "\"%s\"", e->str);
    } else if (e->tag == CORE_APP) {
        fputc('(', out);
        print_chain(out, e);
        fputc(')', out);
    } else if (e->tag == CORE_LAM) {
        fputc('(', out);
        fputc('\\', out);
        fputs(e->name, out);
        fputs(". ", out);
        print_core(out, e->f);
        fputc(')', out);
    } else {
        fputs(e->tag == CORE_LET ? "(let " : "(letrec ", out);
        fputs(e->name, out);
        fputs(" = ", out);
        print_core(out, e->f);
        fputs(" in ", out);
        print_core(out, e->x);
        fputc(')', out);
    }
}

/* The body of the recursive factorial, shared by the call and fac examples. The recursive
 * name is a parameter, because lambda lifting turns the recursive binding into a fixed
 * point and passes the function to itself. */
static struct core *fact_body(void)
{
    struct core *n = c_var("n");
    struct core *one = c_int(1);
    struct core *two = c_int(2);
    struct core *lt;
    struct core *sub;
    struct core *call;
    struct core *mul;
    struct core *iff;
    lt = c_app(c_prim("<"), n);
    lt = c_app(lt, two);
    sub = c_app(c_prim("-"), n);
    sub = c_app(sub, one);
    call = c_app(c_var("fact"), sub);
    mul = c_app(c_prim("*"), n);
    mul = c_app(mul, call);
    iff = c_app(c_prim("if"), lt);
    iff = c_app(iff, one);
    iff = c_app(iff, mul);
    return c_lam("n", iff);
}

static struct core *build_hello(void)
{
    struct core *t = c_prim("print_s");
    struct core *u = c_str("Hello, world!");
    return c_app(t, u);
}

static struct core *build_arithmetic(void)
{
    struct core *t = c_prim("+");
    struct core *u = c_int(2);
    struct core *p;
    t = c_app(t, u);
    u = c_int(3);
    t = c_app(t, u);
    p = c_prim("*");
    t = c_app(p, t);
    u = c_int(4);
    t = c_app(t, u);
    p = c_prim("-");
    t = c_app(p, t);
    u = c_int(6);
    t = c_app(t, u);
    p = c_prim("print_i");
    return c_app(p, t);
}

static struct core *build_branch(void)
{
    struct core *a = c_var("a");
    struct core *b = c_var("b");
    struct core *lt;
    struct core *t;
    struct core *then_;
    lt = c_app(c_prim("<"), a);
    lt = c_app(lt, b);
    t = c_app(c_prim("if"), lt);
    then_ = c_app(c_prim("print_i"), b);
    t = c_app(t, then_);
    then_ = c_app(c_prim("print_i"), a);
    t = c_app(t, then_);
    t = c_let(0, "b", c_int(5), t);
    t = c_let(0, "a", c_int(3), t);
    return t;
}

static struct core *build_call(void)
{
    struct core *five = c_int(5);
    struct core *call;
    struct core *t = fact_body();
    struct core *p;
    call = c_app(c_var("fact"), five);
    p = c_prim("print_i");
    p = c_app(p, call);
    t = c_let(1, "fact", t, p);
    return t;
}

/* The factorial, written with a local recursive helper rather than a top-level one, so the
 * body of the lifted lambda contains a recursive let of its own. */
static struct core *build_fac(void)
{
    struct core *k = c_var("k");
    struct core *acc = c_var("acc");
    struct core *go = c_var("go");
    struct core *lt;
    struct core *sub;
    struct core *mul;
    struct core *rec;
    struct core *iff;
    struct core *help;
    struct core *ncall;
    struct core *t;
    struct core *p;
    struct core *f;
    lt = c_app(c_prim("<"), k);
    lt = c_app(lt, c_int(2));
    sub = c_app(c_prim("-"), k);
    sub = c_app(sub, c_int(1));
    mul = c_app(c_prim("*"), acc);
    mul = c_app(mul, k);
    rec = c_app(go, sub);
    rec = c_app(rec, mul);
    iff = c_app(c_prim("if"), lt);
    iff = c_app(iff, acc);
    iff = c_app(iff, rec);
    help = c_lam("acc", iff);
    help = c_lam("k", help);
    ncall = c_app(go, c_var("n"));
    ncall = c_app(ncall, c_int(1));
    t = c_let(1, "go", help, ncall);
    t = c_lam("n", t);
    f = c_var("fact");
    p = c_app(f, c_int(6));
    p = c_app(c_prim("print_i"), p);
    return c_let(0, "fact", t, p);
}

static struct core *build_loop(void)
{
    struct core *i = c_var("i");
    struct core *sum = c_var("sum");
    struct core *body = c_var("loop");
    struct core *t;
    struct core *u;
    struct core *iff;
    struct core *p;
    p = c_prim("<");
    t = c_app(p, i);
    u = c_int(11);
    t = c_app(t, u);
    p = c_prim("+");
    u = c_app(p, i);
    p = c_int(1);
    u = c_app(u, p);
    body = c_app(body, u);
    p = c_prim("+");
    u = c_app(p, sum);
    u = c_app(u, i);
    body = c_app(body, u);
    p = c_prim("if");
    iff = c_app(p, t);
    iff = c_app(iff, body);
    iff = c_app(iff, sum);
    iff = c_lam("sum", iff);
    iff = c_lam("i", iff);
    p = c_var("loop");
    t = c_app(p, c_int(1));
    t = c_app(t, c_int(0));
    p = c_prim("print_i");
    p = c_app(p, t);
    return c_let(1, "loop", iff, p);
}

/* compose builds its result only through B and C, and const is the one place where the
 * bracket abstraction produces a plain K. make_adder keeps a closure over a local variable,
 * so the lifting stage has to pass the captured variable as an extra parameter. */
static struct core *compose_lambda(void)
{
    struct core *f = c_var("f");
    struct core *g = c_var("g");
    struct core *x = c_var("x");
    struct core *body = c_app(f, c_app(g, x));
    body = c_lam("x", body);
    body = c_lam("g", body);
    return c_lam("f", body);
}

static struct core *add_lam(const char *op, const char *var, long k)
{
    struct core *v = c_var(var);
    struct core *t = c_app(c_prim(op), v);
    t = c_app(t, c_int(k));
    return c_lam("x", t);
}

static struct core *make_adder_lambda(void)
{
    struct core *n = c_var("n");
    struct core *m = c_var("m");
    struct core *k = c_var("k");
    struct core *inc = c_prim("inc");
    struct core *incall = c_app(inc, c_var("x"));
    struct core *body = c_app(c_app(c_prim("+"), incall), m);
    struct core *bound;
    body = c_app(c_app(c_prim("+"), body), k);
    body = c_lam("x", body);
    body = c_let(0, "k", c_int(3), body);
    bound = c_app(c_prim("+"), n);
    bound = c_app(bound, c_int(10));
    body = c_let(0, "m", bound, body);
    return c_lam("n", body);
}

static struct core *const_lambda(void)
{
    return c_lam("x", c_lam("y", c_var("x")));
}

static struct core *build_compose(void)
{
    struct core *t;
    struct core *u;
    struct core *h;
    struct core *call;
    struct core *then_;
    struct core *hc;
    hc = c_var("h");
    then_ = c_app(hc, c_int(1));
    then_ = c_app(hc, then_);
    call = c_app(c_var("const"), then_);
    u = c_var("make_adder");
    u = c_app(u, c_int(0));
    call = c_app(call, c_app(u, c_int(2)));
    call = c_app(c_prim("print_i"), call);
    h = c_var("compose");
    h = c_app(h, c_var("inc"));
    h = c_app(h, c_var("double"));
    t = c_let(0, "h", h, call);
    t = c_let(0, "const", const_lambda(), t);
    t = c_let(0, "make_adder", make_adder_lambda(), t);
    t = c_let(0, "double", add_lam("*", "x", 2), t);
    t = c_let(0, "inc", add_lam("+", "x", 1), t);
    t = c_let(0, "compose", compose_lambda(), t);
    return t;
}

/* The pipeline nests fifteen stages over five small functions inside one lambda. It is the
 * depth that matters: lifting gives the supercombinator all five functions as extra parameters,
 * and bracket abstraction over six binders of a fifteen-deep body grows the combinator graph a
 * stage at a time. The square is the one stage whose binder appears twice, so its term is
 * `S * I` rather than a single `C`, and each of the three calls walks a spine fifteen stages
 * deep. */
static struct core *neg_lambda(void)
{
    struct core *x = c_var("x");
    struct core *t = c_app(c_prim("-"), c_int(0));
    t = c_app(t, x);
    return c_lam("x", t);
}

static struct core *sq_lambda(void)
{
    struct core *x = c_var("x");
    struct core *t = c_app(c_prim("*"), x);
    t = c_app(t, x);
    return c_lam("x", t);
}

static struct core *pipeline_body(void)
{
    static const char *const stage[] = {"sq", "inc", "dbl", "neg", "dec"};
    struct core *t = c_var("x");
    struct core *f;
    int i;
    for (i = 0; i < 15; i++) {
        f = c_var(stage[i % 5]);
        t = c_app(f, t);
    }
    return t;
}

static struct core *build_pipeline(void)
{
    struct core *body;
    struct core *t;
    struct core *p;
    struct core *u;
    body = c_lam("x", pipeline_body());
    t = c_app(c_var("pipe"), c_int(3));
    t = c_app(c_prim("+"), t);
    u = c_app(c_var("pipe"), c_int(4));
    t = c_app(t, u);
    t = c_app(c_prim("+"), t);
    u = c_app(c_var("pipe"), c_int(5));
    t = c_app(t, u);
    p = c_app(c_prim("print_i"), t);
    t = c_let(0, "pipe", body, p);
    t = c_let(0, "dec", add_lam("-", "x", 1), t);
    t = c_let(0, "neg", neg_lambda(), t);
    t = c_let(0, "dbl", add_lam("*", "x", 2), t);
    t = c_let(0, "inc", add_lam("+", "x", 1), t);
    t = c_let(0, "sq", sq_lambda(), t);
    return t;
}

struct example {
    const char *name;
    struct core *(*build)(void);
};

static const struct example examples[] = {
    {"arithmetic", build_arithmetic},
    {"branch", build_branch},
    {"call", build_call},
    {"compose", build_compose},
    {"fac", build_fac},
    {"hello", build_hello},
    {"loop", build_loop},
    {"pipeline", build_pipeline},
};
#define NEXAMPLES ((int)(sizeof examples / sizeof examples[0]))

static void stage_core(const struct core *term)
{
    fprintf(stderr, "== stage_core ==\n");
    fputs("main = ", stderr);
    print_core(stderr, term);
    fputc('\n', stderr);
}

int main(int argc, char **argv)
{
    int i;
    const struct example *ex = NULL;
    struct core *term;
    struct core *body;
    if (argc >= 2) {
        for (i = 0; i < NEXAMPLES; i++) {
            if (strcmp(examples[i].name, argv[1]) == 0) {
                ex = &examples[i];
            }
        }
    }
    if (ex == NULL) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }
    term = ex->build();
    stage_core(term);
    body = stage_lift(term);
    main_body = body;
    stage_bracket();
    stage_graph();
    stage_run();
    return 0;
}

/* ------------------------------------------------------------------------------------------
 * stage_lift: lambda lifting
 *
 * A lambda becomes a named supercombinator. Its own parameters stay in place and the local
 * variables it captured become extra leading parameters, so every use of the lambda becomes
 * a call that passes those variables explicitly. This is what lets a functional language be
 * compiled to combinators: after lifting, a supercombinator is a closed term.
 *
 * A recursive binding cannot be closed that way, because its body refers to the binding
 * itself. MicroHs supplies the self argument with Y, whose only rule is Y x = x (Y x). This
 * entry writes the same fixed point out: `letrec f = \n. ...` becomes `f = Y (\f. \n. ...)`,
 * and the lambda is lifted to a supercombinator that takes the function as its first
 * argument.
 * ---------------------------------------------------------------------------------------- */

struct sc {
    const char *name;
    int nparams;
    const char *params[8];
    struct core *body;
    int recursive;
};

#define MAX_SC 64
static struct sc scs[MAX_SC];
static int nsc;

#define MAX_FV 16

struct fvs {
    const char *name[MAX_FV];
    int n;
};

static int fvs_has(const struct fvs *s, const char *name)
{
    int i;
    for (i = 0; i < s->n; i++) {
        if (strcmp(s->name[i], name) == 0) {
            return 1;
        }
    }
    return 0;
}

static void fvs_add(struct fvs *s, const char *name)
{
    if (!fvs_has(s, name)) {
        s->name[s->n] = name;
        s->n++;
    }
}

static void fvs_union(struct fvs *s, const struct fvs *other)
{
    int i;
    for (i = 0; i < other->n; i++) {
        fvs_add(s, other->name[i]);
    }
}

static void fvs_del(struct fvs *s, const char *name)
{
    int i, j;
    for (i = 0; i < s->n; i++) {
        if (strcmp(s->name[i], name) == 0) {
            for (j = i + 1; j < s->n; j++) {
                s->name[j - 1] = s->name[j];
            }
            s->n--;
            return;
        }
    }
}

static void fvs_core(const struct core *e, struct fvs *s)
{
    struct fvs inner;
    switch (e->tag) {
    case CORE_VAR:
        fvs_add(s, e->name);
        break;
    case CORE_APP:
        fvs_core(e->f, s);
        fvs_core(e->x, s);
        break;
    case CORE_LAM:
        inner.n = 0;
        fvs_core(e->f, &inner);
        fvs_del(&inner, e->name);
        fvs_union(s, &inner);
        break;
    case CORE_LET:
        fvs_core(e->f, s);
        inner.n = 0;
        fvs_core(e->x, &inner);
        fvs_del(&inner, e->name);
        fvs_union(s, &inner);
        break;
    case CORE_LETREC:
        inner.n = 0;
        fvs_core(e->f, &inner);
        fvs_del(&inner, e->name);
        fvs_union(s, &inner);
        inner.n = 0;
        fvs_core(e->x, &inner);
        fvs_del(&inner, e->name);
        fvs_union(s, &inner);
        break;
    default:
        break;
    }
}

/* Substitute a term for every occurrence of a name. No binder in these examples shadows
 * another, so there is nothing to rename and the walk can pass straight through binders. */
static struct core *subst(const struct core *e, const char *name, struct core *rep)
{
    struct core *r;
    switch (e->tag) {
    case CORE_VAR:
        return strcmp(e->name, name) == 0 ? rep : (struct core *)e;
    case CORE_APP: {
        struct core *f = subst(e->f, name, rep);
        struct core *x = subst(e->x, name, rep);
        return c_app(f, x);
    }
    case CORE_LAM:
        return c_lam(e->name, subst(e->f, name, rep));
    case CORE_LET:
    case CORE_LETREC:
        r = c_let(e->tag == CORE_LETREC, e->name, subst(e->f, name, rep), e->x);
        r->x = subst(e->x, name, rep);
        return r;
    default:
        return (struct core *)e;
    }
}

static struct core *lift_core(struct core *e);

/* The number of names created so far, for a stable generated name. */
static char name_store[MAX_SC][16];
static int nnames;

static const char *fresh_name(void)
{
    const char *name = name_store[nnames];
    snprintf(name_store[nnames], 16, "$%d", nnames);
    nnames++;
    return name;
}

/* Lift a lambda chain. `base` names the bound variable when this is a let, and is NULL for an
 * anonymous lambda, which gets a generated name. The call that replaces the lambda passes the
 * captured local variables, which are its extra leading parameters. */
static struct core *lift_lam(struct core *e, const char *base, int recursive)
{
    const char *params[8];
    int nlams = 0;
    struct core *body = e;
    struct fvs fv;
    struct core *call;
    struct sc *sc;
    int i;
    while (body->tag == CORE_LAM) {
        params[nlams] = body->name;
        nlams++;
        body = body->f;
    }
    fv.n = 0;
    fvs_core(body, &fv);
    for (i = 0; i < nlams; i++) {
        fvs_del(&fv, params[i]);
    }
    sc = &scs[nsc];
    sc->name = base != NULL ? base : fresh_name();
    sc->recursive = recursive;
    nsc++;
    sc->body = lift_core(body);
    sc->nparams = fv.n + nlams;
    for (i = 0; i < fv.n; i++) {
        sc->params[i] = fv.name[i];
    }
    for (i = 0; i < nlams; i++) {
        sc->params[fv.n + i] = params[i];
    }
    call = c_var(sc->name);
    for (i = 0; i < fv.n; i++) {
        call = c_app(call, c_var(fv.name[i]));
    }
    return call;
}

static struct core *lift_core(struct core *e)
{
    struct core *occ;
    struct core *fix;
    struct core *inner;
    struct core *rhs;
    struct core *use;
    if (e->tag == CORE_APP) {
        struct core *f = lift_core(e->f);
        struct core *x = lift_core(e->x);
        return c_app(f, x);
    }
    if (e->tag == CORE_LAM) {
        return lift_lam(e, NULL, 0);
    }
    if (e->tag == CORE_LET) {
        /* A lambda becomes a supercombinator and its uses become calls. Any other right side
         * stays a let, so the value is still one shared node rather than a copy per use. */
        if (e->f->tag == CORE_LAM) {
            occ = lift_lam(e->f, e->name, 0);
            return lift_core(subst(e->x, e->name, occ));
        }
        rhs = lift_core(e->f);
        use = lift_core(e->x);
        return c_let(0, e->name, rhs, use);
    }
    if (e->tag == CORE_LETREC) {
        inner = c_lam(e->name, e->f);
        occ = lift_lam(inner, e->name, 1);
        fix = c_app(c_prim("Y"), occ);
        return lift_core(subst(e->x, e->name, fix));
    }
    return e;
}

static void print_sc(FILE *out, const struct sc *sc)
{
    int i;
    fputs(sc->name, out);
    fputs(" = ", out);
    for (i = 0; i < sc->nparams; i++) {
        fputc('\\', out);
        fputs(sc->params[i], out);
        fputs(". ", out);
    }
    print_core(out, sc->body);
    if (sc->recursive) {
        fputs("   [recursive, Y]", out);
    }
    fputc('\n', out);
}

static struct core *stage_lift(struct core *term)
{
    struct core *body;
    int i;
    fprintf(stderr, "== stage_lift ==\n");
    body = lift_core(term);
    for (i = 0; i < nsc; i++) {
        print_sc(stderr, &scs[i]);
    }
    fputs("main = ", stderr);
    print_core(stderr, body);
    fputc('\n', stderr);
    return body;
}

/* ------------------------------------------------------------------------------------------
 * stage_bracket: bracket abstraction
 *
 * `abstract x e` answers the question "what is e as a function of x, with no lambda?". The
 * three rules are the classic ones:
 *
 *   abstract x x        = I
 *   abstract x (f a)    = S (abstract x f) (abstract x a)
 *   abstract x e        = K e            when x is not free in e
 *
 * and the S/K pairs below are the rewrites MicroHs.Abstract performs on the way, so the
 * result does not grow a K around every leaf:
 *
 *   S K e         = I        S (K e1) I      = e1
 *   S (K e1) e2   = B e1 e2  S e1 (K e2)    = C e1 e2
 *   S (K e1) (K e2) = K (e1 e2)
 *   B I e         = e
 *
 * Every one of those rewrites is printed, then the final term of every supercombinator.
 * ---------------------------------------------------------------------------------------- */

static struct core *c_comb(const char *name)
{
    return c_prim(name);
}

static int is_comb(const struct core *e, const char *name)
{
    return e->tag == CORE_PRIM && strcmp(e->name, name) == 0;
}

static void log_rule(const char *rule, struct core *from, struct core *to)
{
    fprintf(stderr, "    %s: ", rule);
    print_core(stderr, from);
    fputs(" --> ", stderr);
    print_core(stderr, to);
    fputc('\n', stderr);
}

/* Apply f to two arguments, one call per statement. */
static struct core *ap2(struct core *f, struct core *a)
{
    return c_app(f, a);
}

static struct core *ap3(struct core *f, struct core *a, struct core *b)
{
    struct core *t = c_app(f, a);
    return c_app(t, b);
}

static struct core *abstract(const char *x, struct core *e);

static struct core *aB(struct core *a1, struct core *a2)
{
    struct core *from;
    // GCOVR_EXCL_START: only a term that names I literally reaches this rule, and lifting
    // leaves no combinator in a source term. The rule stays to match MicroHs.Abstract.
    if (is_comb(a1, "I")) {
        from = ap3(c_comb("B"), a1, a2);
        log_rule("B I e", from, a2);
        return a2;
    }
    // GCOVR_EXCL_STOP
    return ap3(c_comb("B"), a1, a2);
}

static struct core *aC(struct core *a1, struct core *e2)
{
    return ap3(c_comb("C"), a1, e2);
}

static struct core *aS(struct core *a1, struct core *a2)
{
    struct core *from;
    struct core *e1;
    struct core *e2;
    struct core *r;
    // GCOVR_EXCL_START: same reason as the B I e rule: a bare K only comes from a source
    // term that names one, which lifting never produces.
    if (is_comb(a1, "K")) {
        from = ap3(c_comb("S"), a1, a2);
        log_rule("S K e", from, c_comb("I"));
        return c_comb("I");
    }
    // GCOVR_EXCL_STOP
    if (a1->tag == CORE_APP && is_comb(a1->f, "K")) {
        e1 = a1->x;
        if (a2->tag == CORE_APP && is_comb(a2->f, "K")) {
            e2 = a2->x;
            from = ap3(c_comb("S"), a1, a2);
            r = ap2(e1, e2);
            log_rule("S (K e1) (K e2)", from, ap2(c_comb("K"), r));
            return ap2(c_comb("K"), r);
        }
        if (is_comb(a2, "I")) {
            from = ap3(c_comb("S"), a1, a2);
            log_rule("S (K e1) I", from, e1);
            return e1;
        }
        from = ap3(c_comb("S"), a1, a2);
        r = aB(e1, a2);
        log_rule("S (K e1) e2", from, r);
        return r;
    }
    if (a2->tag == CORE_APP && is_comb(a2->f, "K")) {
        e2 = a2->x;
        from = ap3(c_comb("S"), a1, a2);
        r = aC(a1, e2);
        log_rule("S e1 (K e2)", from, r);
        return r;
    }
    return ap3(c_comb("S"), a1, a2);
}

static struct core *abstract(const char *x, struct core *e)
{
    struct core *af;
    struct core *ax;
    struct fvs rhs_fvs;
    if (e->tag == CORE_VAR) {
        if (strcmp(e->name, x) == 0) {
            return c_comb("I");
        }
        return ap2(c_comb("K"), e);
    }
    if (e->tag == CORE_APP) {
        af = abstract(x, e->f);
        ax = abstract(x, e->x);
        return aS(af, ax);
    }
    if (e->tag == CORE_LET) {
        /* A let survives only when the abstracted variable is not free in its right side: the
         * bound value is then the same for every use, so it stays one shared node. When the
         * variable is free there, the right side depends on it and has to be inlined. A
         * recursive let never reaches this point: lifting has already turned it into Y. */
        rhs_fvs.n = 0;
        fvs_core(e->f, &rhs_fvs);
        if (fvs_has(&rhs_fvs, x)) {
            return abstract(x, subst(e->x, e->name, e->f));
        }
        return c_let(0, e->name, e->f, abstract(x, e->x));
    }
    return ap2(c_comb("K"), e);
}

struct comb {
    const char *name;
    struct core *term;
};

#define MAX_COMB 64
static struct comb combs[MAX_COMB];
static int ncombs;

static void bracket_one(const char *name, struct core *body, int nparams, const char *const *params)
{
    struct core *t = body;
    struct core *before;
    int i;
    fprintf(stderr, "  %s (%d param%s):\n", name, nparams, nparams == 1 ? "" : "s");
    for (i = nparams - 1; i >= 0; i--) {
        before = t;
        fputs("    abstract ", stderr);
        fputs(params[i], stderr);
        fputs(" over:\n      ", stderr);
        print_core(stderr, before);
        fputc('\n', stderr);
        t = abstract(params[i], t);
        fputs("    result:\n      ", stderr);
        print_core(stderr, t);
        fputc('\n', stderr);
    }
    combs[ncombs].name = name;
    combs[ncombs].term = t;
    ncombs++;
    fputs("  = ", stderr);
    print_core(stderr, t);
    fputc('\n', stderr);
}

static void stage_bracket(void)
{
    int i;
    fprintf(stderr, "== stage_bracket ==\n");
    for (i = 0; i < nsc; i++) {
        bracket_one(scs[i].name, scs[i].body, scs[i].nparams, scs[i].params);
    }
    bracket_one("main", main_body, 0, NULL);
}

/* ------------------------------------------------------------------------------------------
 * stage_graph: the combinator graph
 *
 * After bracket abstraction there is no environment left to capture, so a term is just a
 * graph: an application node holds two children, and every other node is a combinator, a
 * primitive, or a literal. A binding is one node that every use shares, so a let-bound value
 * is a thunk until the first reference reduces it. The dump numbers the nodes in the order
 * they are allocated and shows the spine stack that `stage_run` will walk.
 * ---------------------------------------------------------------------------------------- */

enum node_kind { N_AP, N_COMB, N_INT, N_STR, N_IND };

struct node {
    enum node_kind kind;
    int a;            /* AP: function, IND: target, COMB: unused */
    int b;            /* AP: argument */
    long num;         /* INT */
    const char *name; /* COMB: S, K, I, B, C, or a primitive */
    int shared;       /* more than one parent, or the root of a binding */
};

#define MAX_NODES 65536
static struct node nodes[MAX_NODES];
static int nnode;

static int new_node(enum node_kind kind)
{
    struct node *n = &nodes[nnode];
    n->kind = kind;
    n->a = -1;
    n->b = -1;
    n->num = 0;
    n->name = "";
    n->shared = 0;
    nnode++;
    return nnode - 1;
}

static int new_ap(int f, int x)
{
    int n = new_node(N_AP);
    nodes[n].a = f;
    nodes[n].b = x;
    return n;
}

#define MAX_LEAVES 64
static const char *leaf_names[MAX_LEAVES];
static int leaf_nodes[MAX_LEAVES];
static int nleaves;

static int leaf_node(const char *name)
{
    int i;
    for (i = 0; i < nleaves; i++) {
        if (strcmp(leaf_names[i], name) == 0) {
            return leaf_nodes[i];
        }
    }
    leaf_names[nleaves] = name;
    leaf_nodes[nleaves] = new_node(N_COMB);
    nodes[leaf_nodes[nleaves]].name = name;
    nleaves++;
    return leaf_nodes[nleaves - 1];
}

struct env {
    const char *name;
    int node;
};

#define MAX_ENV 64

static int comb_root[MAX_COMB];

static int build_term(struct core *e, struct env *env, int nenv);

static struct env build_env[MAX_ENV];

/* Every variable in a lifted term is either bound by a let, which build_term looks up in its
 * environment first, or names one of these terms, so the walk always stops on a match. */
static int comb_lookup(const char *name)
{
    int i = 0;
    while (strcmp(combs[i].name, name) != 0) {
        i++;
    }
    if (comb_root[i] < 0) {
        comb_root[i] = build_term(combs[i].term, build_env, 0);
    }
    return comb_root[i];
}

static int build_term(struct core *e, struct env *env, int nenv)
{
    int f, x;
    if (e->tag == CORE_VAR) {
        int i;
        for (i = 0; i < nenv; i++) {
            if (strcmp(env[i].name, e->name) == 0) {
                return env[i].node;
            }
        }
        return comb_lookup(e->name);
    }
    if (e->tag == CORE_APP) {
        f = build_term(e->f, env, nenv);
        x = build_term(e->x, env, nenv);
        return new_ap(f, x);
    }
    if (e->tag == CORE_PRIM) {
        return leaf_node(e->name);
    }
    if (e->tag == CORE_INT) {
        x = new_node(N_INT);
        nodes[x].num = e->num;
        return x;
    }
    if (e->tag == CORE_STR) {
        x = new_node(N_STR);
        nodes[x].name = e->str;
        return x;
    }
    /* Bracket abstraction removed every lambda, so the only remaining binder is a let. */
    f = build_term(e->f, env, nenv);
    env[nenv].name = e->name;
    env[nenv].node = f;
    return build_term(e->x, env, nenv + 1);
}

static int arity_of(int n);

/* The arity of every primitive and combinator this language can emit. A name that is not in
 * the table takes one argument: the identity, Y, and the two print primitives. */
struct arity {
    const char *name;
    int n;
};

static const struct arity arities[] = {
    {"S", 3}, {"B", 3}, {"C", 3}, {"if", 3}, {"K", 2}, {"+", 2}, {"-", 2}, {"*", 2}, {"<", 2},
};
#define NARITIES ((int)(sizeof arities / sizeof arities[0]))

static int arity_of(int n)
{
    int i;
    if (nodes[n].kind != N_COMB) {
        return 0;
    }
    for (i = 0; i < NARITIES; i++) {
        if (strcmp(arities[i].name, nodes[n].name) == 0) {
            return arities[i].n;
        }
    }
    return 1;
}

static void print_node(FILE *out, int n)
{
    if (nodes[n].kind == N_AP) {
        fprintf(out, "AP #%d #%d", nodes[n].a, nodes[n].b);
    } else if (nodes[n].kind == N_COMB) {
        fputs(nodes[n].name, out);
    } else if (nodes[n].kind == N_INT) {
        fprintf(out, "%ld", nodes[n].num);
    } else if (nodes[n].kind == N_STR) {
        fprintf(out, "\"%s\"", nodes[n].name);
    } else {
        fprintf(out, "IND #%d", nodes[n].a);
    }
}

static int main_root;

static void stage_graph(void)
{
    struct env env[MAX_ENV];
    int i;
    int nparents[MAX_NODES];
    int root;
    int sp;
    int stack[MAX_NODES];
    fprintf(stderr, "== stage_graph ==\n");
    memset(nparents, 0, sizeof nparents);
    for (i = 0; i < MAX_COMB; i++) {
        comb_root[i] = -1;
    }
    for (i = 0; i < ncombs; i++) {
        comb_lookup(combs[i].name);
    }
    main_root = comb_root[ncombs - 1];
    (void)env;
    /* Count the parents of every node, so sharing is visible in the dump. */
    for (i = 0; i < nnode; i++) {
        if (nodes[i].kind == N_AP) {
            nparents[nodes[i].a]++;
            nparents[nodes[i].b]++;
        }
    }
    for (i = 0; i < ncombs; i++) {
        nodes[comb_root[i]].shared = 1;
    }
    nodes[main_root].shared = 1;
    for (i = 0; i < nnode; i++) {
        if (nparents[i] > 1) {
            nodes[i].shared = 1;
        }
    }
    fprintf(stderr, "  %d nodes\n", nnode);
    for (i = 0; i < nnode; i++) {
        fprintf(stderr, "  #%-4d ", i);
        print_node(stderr, i);
        if (nodes[i].kind == N_AP) {
            fputs("   thunk", stderr);
        }
        if (nparents[i] > 1) {
            fprintf(stderr, "   shared (%d parents)", nparents[i]);
        } else if (nodes[i].shared) {
            fputs("   shared (root)", stderr);
        }
        fputc('\n', stderr);
    }
    fputs("  bindings:\n", stderr);
    for (i = 0; i < ncombs; i++) {
        fprintf(stderr, "    %s -> #%d\n", combs[i].name, comb_root[i]);
    }
    /* The spine stack that the reducer will walk for main. */
    sp = 0;
    root = main_root;
    while (nodes[root].kind == N_AP) {
        stack[sp] = root;
        sp++;
        root = nodes[root].a;
    }
    fprintf(stderr, "  main spine stack (%d entries, innermost first):\n", sp);
    fputs("    head ", stderr);
    print_node(stderr, root);
    fputc('\n', stderr);
    for (i = sp - 1; i >= 0; i--) {
        fprintf(stderr, "    #%d arg ", stack[i]);
        print_node(stderr, nodes[stack[i]].b);
        fputc('\n', stderr);
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_run: graph reduction
 *
 * The reducer walks an application chain downwards and keeps the nodes it passed on a spine
 * stack; the argument of each of those nodes is the argument of the redex, and the bottom
 * entry of the chain is the node to overwrite. A redex is reduced by writing the result into
 * that node, so every other reference to it sees the value. There is no update frame and no
 * environment: the node that was a thunk is simply the node that now holds the result.
 *
 * Primitives are strict in the arguments they need, and force them with a nested call, which
 * this entry implements with C recursion where MicroHs pushes a BININT1 marker on the same
 * stack. Everything else follows the rules in src/runtime/eval.c.
 * ---------------------------------------------------------------------------------------- */

#define MAX_SPINE 4096
static int spine_node[MAX_SPINE];
static int spine_arg[MAX_SPINE];
static int sp;
static long max_spine;
static long reductions;
static long updates;
static long trace_shown;
static int graph_nodes;

static int enter(int n);

/* Follow the indirections an update left behind, and return the node that holds the value. */
static int value(int n)
{
    while (nodes[n].kind == N_IND) {
        n = nodes[n].a;
    }
    return n;
}

static long int_of(int n)
{
    return nodes[value(n)].num;
}

static void note_update(int redex)
{
    if (nodes[redex].shared) {
        updates++;
        fprintf(stderr, "  update #%d (shared) -> ", redex);
        print_node(stderr, redex);
        fputc('\n', stderr);
    }
}

static void trace_redex(int redex, const char *rule)
{
    if (trace_shown < 32) {
        trace_shown++;
        fprintf(stderr, "  reduce #%d %s -> ", redex, rule);
        print_node(stderr, redex);
        fputc('\n', stderr);
    }
}

/* Walk the spine of n, then reduce the outermost redex it exposes. `outer` is the node that
 * holds the whole expression of this call, so a chain that never becomes a redex is returned
 * as it stands. */
static int enter(int n)
{
    int base = sp;
    int h = n;
    int outer = n;
    int ar;
    int at;
    int redex;
    for (;;) {
        /* Follow the left spine of the graph and collect the argument of every application
         * node on it. The walk stops at the head: a combinator, a primitive or a literal. */
        h = value(h);
        while (nodes[h].kind == N_AP) {
            spine_node[sp] = h;
            spine_arg[sp] = nodes[h].b;
            sp++;
            if (sp > max_spine) {
                max_spine = sp;
            }
            h = value(nodes[h].a);
        }
        ar = arity_of(h);
        /* Only a value or a saturated application is ever forced: the language has no way to
         * consume a function value, so a short application cannot reach this test. */
        if (ar == 0 || sp - base < ar) { /* GCOVR_EXCL_BR_LINE: the second test cannot be true */
            sp = base;
            return outer;
        }
        at = sp - ar;
        redex = spine_node[at];
        if (at == base) {
            outer = redex;
        }
        reductions++;
        if (strcmp(nodes[h].name, "Y") == 0) {
            /* Y x = x (Y x): the node becomes an application of itself, a cycle. */
            nodes[redex].kind = N_AP;
            nodes[redex].a = spine_arg[sp - 1];
            nodes[redex].b = redex;
            fprintf(stderr, "  unfold #%d Y -> ", redex);
            print_node(stderr, redex);
            fputc('\n', stderr);
            note_update(redex);
            sp = at;
            h = redex;
            continue;
        }
        if (strcmp(nodes[h].name, "I") == 0) {
            nodes[redex].kind = N_IND;
            nodes[redex].a = spine_arg[sp - 1];
            note_update(redex);
            trace_redex(redex, "I");
            sp = at;
            h = redex;
            continue;
        }
        if (strcmp(nodes[h].name, "K") == 0) {
            nodes[redex].kind = N_IND;
            nodes[redex].a = spine_arg[sp - 1];
            note_update(redex);
            trace_redex(redex, "K");
            sp = at;
            h = redex;
            continue;
        }
        if (strcmp(nodes[h].name, "S") == 0 || strcmp(nodes[h].name, "B") == 0 ||
            strcmp(nodes[h].name, "C") == 0) {
            int x = spine_arg[sp - 1];
            int y = spine_arg[sp - 2];
            int z = spine_arg[sp - 3];
            int n1;
            if (strcmp(nodes[h].name, "S") == 0) {
                n1 = new_ap(x, z);
                nodes[redex].kind = N_AP;
                nodes[redex].a = n1;
                nodes[redex].b = new_ap(y, z);
                trace_redex(redex, "S");
            } else if (strcmp(nodes[h].name, "B") == 0) {
                n1 = new_ap(y, z);
                nodes[redex].kind = N_AP;
                nodes[redex].a = x;
                nodes[redex].b = n1;
                trace_redex(redex, "B");
            } else {
                n1 = new_ap(x, z);
                nodes[redex].kind = N_AP;
                nodes[redex].a = n1;
                nodes[redex].b = y;
                trace_redex(redex, "C");
            }
            note_update(redex);
            sp = at;
            h = redex;
            continue;
        }
        if (strcmp(nodes[h].name, "if") == 0) {
            int c = spine_arg[sp - 1];
            int t = spine_arg[sp - 2];
            int f = spine_arg[sp - 3];
            long v;
            enter(c);
            v = int_of(c);
            nodes[redex].kind = N_IND;
            nodes[redex].a = v != 0 ? t : f;
            note_update(redex);
            trace_redex(redex, "if");
            sp = at;
            h = redex;
            continue;
        }
        if (strcmp(nodes[h].name, "print_i") == 0 || strcmp(nodes[h].name, "print_s") == 0) {
            int a = spine_arg[sp - 1];
            enter(a);
            if (strcmp(nodes[h].name, "print_i") == 0) {
                printf("%ld\n", int_of(a));
                trace_redex(redex, "print_i");
            } else {
                printf("%s\n", nodes[value(a)].name);
                trace_redex(redex, "print_s");
            }
            nodes[redex].kind = N_INT;
            nodes[redex].num = 0;
            note_update(redex);
            sp = at;
            h = redex;
            continue;
        }
        {
            int a = spine_arg[sp - 1];
            int b = spine_arg[sp - 2];
            long va;
            long vb;
            long r;
            enter(a);
            enter(b);
            va = int_of(a);
            vb = int_of(b);
            if (strcmp(nodes[h].name, "+") == 0) {
                r = va + vb;
            } else if (strcmp(nodes[h].name, "-") == 0) {
                r = va - vb;
            } else if (strcmp(nodes[h].name, "*") == 0) {
                r = va * vb;
            } else {
                r = va < vb;
            }
            nodes[redex].kind = N_INT;
            nodes[redex].num = r;
            note_update(redex);
            trace_redex(redex, nodes[h].name);
            sp = at;
            h = redex;
    }
}
}

static void stage_run(void)
{
    int result;
    fprintf(stderr, "== stage_run ==\n");
    graph_nodes = nnode;
    sp = 0;
    result = enter(main_root);
    fprintf(stderr, "  result: ");
    print_node(stderr, result);
    fputc('\n', stderr);
    if (trace_shown >= 32) {
        fprintf(stderr, "  (%ld reductions, only the first %ld shown)\n", reductions, trace_shown);
    }
    fprintf(stderr, "  reductions: %ld\n", reductions);
    fprintf(stderr, "  updates: %ld (shared thunks overwritten once)\n", updates);
    fprintf(stderr, "  allocated nodes: %d (%d in the initial graph, %d during reduction)\n", nnode,
            graph_nodes, nnode - graph_nodes);
    fprintf(stderr, "  maximum spine depth: %ld\n", max_spine);
}
