// compiler-herbarium: distilled/racket
//
// Racket's macro expander, after Matthew Flatt, "Binding as Sets of Scopes"
// (POPL'16, extended version), and the expander in racket/racket under
// racket/src/expander.
//
// An identifier is a symbol together with a set of scopes. A binding is a
// mapping from a (symbol, scope set) pair to a variable, a macro or a core
// form, and a reference resolves to the binding whose scope set is the
// largest subset of the reference's own scope set. Two maximal subsets that
// neither contains are an ambiguous reference.
//
// Stage 1 builds the program as syntax objects. Stage 2 expands it: it
// resolves the head of every form, applies macros by flipping a fresh
// introduction scope on the use and on the result, and re-expands. Stage 3
// resolves every remaining identifier to a lexical binding. Stage 4 runs the
// core tree.

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    MAX_SCOPES = 64,
    MAX_SYMBOLS = 64,
    MAX_STX = 4096,
    MAX_STX_KIDS = 16384,
    MAX_EXPR = 4096,
    MAX_EXPR_KIDS = 16384,
    MAX_IDS = 2048,
    MAX_BINDINGS = 256,
    MAX_MACROS = 8,
    MAX_PARAMS = 4,
    MAX_TOP = 8,
    MAX_ARGS = 8
};

// ---------------------------------------------------------------------------
// Symbols
// ---------------------------------------------------------------------------

static const char *symbols[MAX_SYMBOLS];
static int nsymbols;

static int sym(const char *name)
{
    for (int i = 0; i < nsymbols; i++) {
        if (strcmp(symbols[i], name) == 0) {
            return i;
        }
    }
    symbols[nsymbols] = name;
    nsymbols = nsymbols + 1;
    return nsymbols - 1;
}

// ---------------------------------------------------------------------------
// Scope sets
// ---------------------------------------------------------------------------

// A scope is a small integer, so a scope set is one bit per scope. The module
// scope is 0 and each expansion allocates the next integer.
typedef unsigned long long ScopeSet;

static ScopeSet ss_empty(void)
{
    return 0;
}

static int ss_has(const ScopeSet *s, int sc)
{
    return (int)((*s >> sc) & 1);
}

static void ss_add(ScopeSet *s, int sc)
{
    *s = *s | (1ULL << sc);
}

static void ss_remove(ScopeSet *s, int sc)
{
    *s = *s & ~(1ULL << sc);
}

// a is a subset of b when every bit of a is also set in b.
static int ss_subset(const ScopeSet *a, const ScopeSet *b)
{
    return (*a & ~*b) == 0;
}

// Strict subset, written with a bitwise `and` on the two tests so that the
// answer is one value rather than a short-circuit.
static int ss_strict_subset(const ScopeSet *a, const ScopeSet *b)
{
    unsigned long long missing = *a & ~*b;

    return (missing == 0) & (*a != *b);
}

// Sorted ascending because the bits are visited in order.
static void ss_print(FILE *out, const ScopeSet *s)
{
    int first = 1;

    fputc('{', out);
    for (int sc = 0; sc < MAX_SCOPES; sc++) {
        if (ss_has(s, sc)) {
            if (!first) {
                fputc(',', out);
            }
            fprintf(out, "%d", sc);
            first = 0;
        }
    }
    fputc('}', out);
}

// ---------------------------------------------------------------------------
// Syntax objects
// ---------------------------------------------------------------------------

enum { S_IDENT, S_LIST, S_INT, S_STR };

typedef struct Stx Stx;

struct Stx {
    int kind;
    int name;   // S_IDENT or S_STR
    int num;    // S_INT
    ScopeSet sc; // S_IDENT
    Stx **kid;  // S_LIST
    int n;
};

static Stx stx_pool[MAX_STX];
static int nstx;
static Stx *stx_kids[MAX_STX_KIDS];
static int nstx_kids;

static Stx *stx_new(int kind)
{
    Stx *s = &stx_pool[nstx];
    nstx = nstx + 1;
    s->kind = kind;
    s->name = 0;
    s->num = 0;
    s->sc = ss_empty();
    s->kid = NULL;
    s->n = 0;
    return s;
}

static Stx *stx_ident(const char *name)
{
    Stx *s = stx_new(S_IDENT);
    s->name = sym(name);
    return s;
}

static Stx *stx_int(int value)
{
    Stx *s = stx_new(S_INT);
    s->num = value;
    return s;
}

static Stx *stx_str(const char *value)
{
    Stx *s = stx_new(S_STR);
    s->name = sym(value);
    return s;
}

static Stx *stx_list(int n)
{
    Stx *s = stx_new(S_LIST);
    s->kid = &stx_kids[nstx_kids];
    nstx_kids = nstx_kids + n;
    s->n = n;
    return s;
}

static Stx *stx_dup(const Stx *s)
{
    Stx *r = stx_new(s->kind);
    int i;

    r->name = s->name;
    r->num = s->num;
    r->sc = s->sc;
    if (s->kind == S_LIST) {
        r->kid = &stx_kids[nstx_kids];
        nstx_kids = nstx_kids + s->n;
        r->n = s->n;
        for (i = 0; i < s->n; i++) {
            r->kid[i] = stx_dup(s->kid[i]);
        }
    }
    return r;
}

static void stx_scope_all(Stx *s, int sc, int flip)
{
    int i;

    if (s->kind == S_IDENT) {
        if (flip) {
            if (ss_has(&s->sc, sc)) {
                ss_remove(&s->sc, sc);
            } else {
                ss_add(&s->sc, sc);
            }
        } else {
            ss_add(&s->sc, sc);
        }
    } else if (s->kind == S_LIST) {
        for (i = 0; i < s->n; i++) {
            stx_scope_all(s->kid[i], sc, flip);
        }
    }
}

static void stx_add_set(Stx *s, const ScopeSet *set)
{
    for (int sc = 0; sc < MAX_SCOPES; sc++) {
        if (ss_has(set, sc)) {
            stx_scope_all(s, sc, 0);
        }
    }
}

static void print_stx(FILE *out, const Stx *s)
{
    int i;

    if (s->kind == S_IDENT) {
        fputs(symbols[s->name], out);
        ss_print(out, &s->sc);
    } else if (s->kind == S_LIST) {
        fputc('(', out);
        for (i = 0; i < s->n; i++) {
            if (i > 0) {
                fputc(' ', out);
            }
            print_stx(out, s->kid[i]);
        }
        fputc(')', out);
    } else if (s->kind == S_INT) {
        fprintf(out, "%d", s->num);
    } else {
        fputc('"', out);
        fputs(symbols[s->name], out);
        fputc('"', out);
    }
}

static void print_stx_line(FILE *out, const Stx *s)
{
    print_stx(out, s);
    fputc('\n', out);
}

// ---------------------------------------------------------------------------
// Bindings
// ---------------------------------------------------------------------------

enum { BK_CORE, BK_PRIM, BK_VAR, BK_MACRO };
enum { C_LAMBDA, C_IF, C_LET, C_LETREC, C_BEGIN, C_DEFINE_SYNTAX };
enum { P_PRINT, P_ADD, P_SUB, P_MUL, P_LT };
enum { MODE_HYGIENIC, MODE_USE_SITE, MODE_PLAIN };

static const char *core_names[] = {
    "lambda", "if", "let", "letrec", "begin", "define-syntax"
};
static const char *prim_names[] = {
    "print", "+", "-", "*", "<"
};

typedef struct {
    int name;
    ScopeSet sc;
    int kind;
    int detail; // core form, primitive, macro index, or unused for a variable
} Binding;

typedef struct {
    int name;
    int mode;
    int nparams;
    int params[MAX_PARAMS];
    Stx *tmpl;
} Macro;

static Binding binding_pool[MAX_BINDINGS];
static int nbinding;
static Macro macro_pool[MAX_MACROS];
static int nmacro;
static int next_scope = 1;

static int new_scope(void)
{
    int sc = next_scope;
    next_scope = next_scope + 1;
    return sc;
}

// Every binder gets a fresh scope before it is registered, so two bindings of
// the same symbol never have the same scope set.
static int add_binding(int name, const ScopeSet *sc, int kind, int detail)
{
    Binding *b = &binding_pool[nbinding];

    b->name = name;
    b->sc = *sc;
    b->kind = kind;
    b->detail = detail;
    nbinding = nbinding + 1;
    return nbinding - 1;
}

static void print_binding(FILE *out, int index)
{
    const Binding *b = &binding_pool[index];

    fprintf(out, "#%d ", index + 1);
    if (b->kind == BK_CORE) {
        fprintf(out, "core form %s", core_names[b->detail]);
    } else if (b->kind == BK_PRIM) {
        fprintf(out, "primitive %s", prim_names[b->detail]);
    } else if (b->kind == BK_VAR) {
        fprintf(out, "variable %s", symbols[b->name]);
    } else {
        fprintf(out, "macro %s", symbols[b->name]);
    }
    fputc(' ', out);
    ss_print(out, &b->sc);
}

// The resolution rule: among the bindings for this symbol whose scope set is
// a subset of the reference's, the largest one wins. Two maximal subsets that
// neither contains the other are ambiguous. On failure this prints the path
// and jumps back to the stage that owns the setjmp.
static FILE *dump_out;
static jmp_buf reject_jmp;

static void reject(void)
{
    longjmp(reject_jmp, 1);
}

static int resolve_id(int name, const ScopeSet *sc)
{
    int cand[MAX_BINDINGS];
    int ncand = 0;
    int max1 = -1;
    int max2 = -1;
    int nmax = 0;

    for (int i = 0; i < nbinding; i++) {
        const Binding *b = &binding_pool[i];

        if (b->name == name && ss_subset(&b->sc, sc)) {
            cand[ncand] = i;
            ncand = ncand + 1;
        }
    }
    // A candidate is maximal when no other candidate's scope set is a strict
    // superset of it. Every reference has at least one maximal candidate, and
    // more than one means that no binding is the largest.
    for (int a = 0; a < ncand; a++) {
        int maximal = 1;

        for (int b = 0; b < ncand; b++) {
            const ScopeSet *x = &binding_pool[cand[a]].sc;
            const ScopeSet *y = &binding_pool[cand[b]].sc;

            if (a != b && ss_strict_subset(x, y)) {
                maximal = 0;
            }
        }
        if (maximal) {
            if (nmax == 0) {
                max1 = cand[a];
                max2 = cand[a];
            } else {
                max2 = cand[a];
            }
            nmax = nmax + 1;
        }
    }

    if (nmax == 0) {
        fprintf(dump_out, "  unbound identifier %s", symbols[name]);
        ss_print(dump_out, sc);
        fputc('\n', dump_out);
        reject();
    }
    if (nmax > 1) {
        fprintf(dump_out, "  ambiguous reference %s", symbols[name]);
        ss_print(dump_out, sc);
        fputs(": candidates ", dump_out);
        print_binding(dump_out, max1);
        fputs(" and ", dump_out);
        print_binding(dump_out, max2);
        fputc('\n', dump_out);
        reject();
    }
    fprintf(dump_out, "  resolve %s", symbols[name]);
    ss_print(dump_out, sc);
    fputs(" -> ", dump_out);
    print_binding(dump_out, max1);
    fputc('\n', dump_out);
    return max1;
}

// ---------------------------------------------------------------------------
// Core expressions
// ---------------------------------------------------------------------------

enum { EX_INT, EX_STR, EX_VAR, EX_APP, EX_IF, EX_LAMBDA, EX_LET, EX_LETREC, EX_BEGIN };

typedef struct {
    int name;
    ScopeSet sc;
    int binding; // index into binding_pool, -1 until the binder is registered
} Id;

typedef struct Expr Expr;

struct Expr {
    int kind;
    int num;    // EX_INT, EX_STR: the literal
    Id id;      // EX_VAR
    Expr **kid;
    int nkid;
    Id *bind;   // lambda parameters, let and letrec binders
    int nbind;
    int resolved; // EX_VAR: index into binding_pool, -1 before stage_resolve
};

static Expr expr_pool[MAX_EXPR];
static int nexpr;
static Expr *expr_kids[MAX_EXPR_KIDS];
static int nexpr_kids;
static Id id_pool[MAX_IDS];
static int nid;

static Expr *ex_new(int kind)
{
    Expr *e = &expr_pool[nexpr];

    nexpr = nexpr + 1;
    e->kind = kind;
    e->num = 0;
    e->id.name = 0;
    e->id.sc = ss_empty();
    e->kid = NULL;
    e->nkid = 0;
    e->bind = NULL;
    e->nbind = 0;
    e->resolved = -1;
    return e;
}

static Expr **ex_kids(Expr *e, int n)
{
    e->kid = &expr_kids[nexpr_kids];
    nexpr_kids = nexpr_kids + n;
    e->nkid = n;
    return e->kid;
}

static Id *ex_binders(Expr *e, int n)
{
    e->bind = &id_pool[nid];
    nid = nid + n;
    e->nbind = n;
    return e->bind;
}

// Binders always show their scope sets: those are what the introduction
// scope and the binding-form scopes did to them.
static void print_id(FILE *out, const Id *id)
{
    fputs(symbols[id->name], out);
    ss_print(out, &id->sc);
}

static void ind(FILE *out, int depth)
{
    for (int i = 0; i < depth; i++) {
        fputs("  ", out);
    }
}

static void print_expr(FILE *out, const Expr *e, int depth, int resolved)
{
    int i;

    if (e->kind == EX_INT) {
        fprintf(out, "%d", e->num);
    } else if (e->kind == EX_STR) {
        fputc('"', out);
        fputs(symbols[e->num], out);
        fputc('"', out);
    } else if (e->kind == EX_VAR) {
        fputs(symbols[e->id.name], out);
        if (resolved) {
            fprintf(out, "#%d", e->resolved + 1);
        } else {
            ss_print(out, &e->id.sc);
        }
    } else if (e->kind == EX_APP) {
        fputs("(apply\n", out);
        ind(out, depth + 1);
        print_expr(out, e->kid[0], depth + 1, resolved);
        for (i = 1; i < e->nkid; i++) {
            fputc('\n', out);
            ind(out, depth + 1);
            print_expr(out, e->kid[i], depth + 1, resolved);
        }
        fputc(')', out);
    } else if (e->kind == EX_IF) {
        fputs("(if\n", out);
        ind(out, depth + 1);
        print_expr(out, e->kid[0], depth + 1, resolved);
        fputc('\n', out);
        ind(out, depth + 1);
        print_expr(out, e->kid[1], depth + 1, resolved);
        fputc('\n', out);
        ind(out, depth + 1);
        print_expr(out, e->kid[2], depth + 1, resolved);
        fputc(')', out);
    } else if (e->kind == EX_LAMBDA) {
        fputs("(lambda (", out);
        for (i = 0; i < e->nbind; i++) {
            if (i > 0) {
                fputc(' ', out);
            }
            print_id(out, &e->bind[i]);
        }
        fputs(")\n", out);
        ind(out, depth + 1);
        print_expr(out, e->kid[0], depth + 1, resolved);
        fputc(')', out);
    } else if (e->kind == EX_LET || e->kind == EX_LETREC) {
        if (e->kind == EX_LET) {
            fputs("(let (", out);
        } else {
            fputs("(letrec (", out);
        }
        fputc('(', out);
        print_id(out, &e->bind[0]);
        fputc(' ', out);
        print_expr(out, e->kid[0], depth + 1, resolved);
        fputs("))\n", out);
        ind(out, depth + 1);
        print_expr(out, e->kid[1], depth + 1, resolved);
        fputc(')', out);
    } else {
        fputs("(begin", out);
        for (i = 0; i < e->nkid; i++) {
            fputc('\n', out);
            ind(out, depth + 1);
            print_expr(out, e->kid[i], depth + 1, resolved);
        }
        fputc(')', out);
    }
}

// ---------------------------------------------------------------------------
// The examples, as the S-expressions a reader would have produced
// ---------------------------------------------------------------------------

static Stx *L1(Stx *a)
{
    Stx *s = stx_list(1);
    s->kid[0] = a;
    return s;
}

static Stx *L2(Stx *a, Stx *b)
{
    Stx *s = stx_list(2);
    s->kid[0] = a;
    s->kid[1] = b;
    return s;
}

static Stx *L3(Stx *a, Stx *b, Stx *c)
{
    Stx *s = stx_list(3);
    s->kid[0] = a;
    s->kid[1] = b;
    s->kid[2] = c;
    return s;
}

static Stx *L4(Stx *a, Stx *b, Stx *c, Stx *d)
{
    Stx *s = stx_list(4);
    s->kid[0] = a;
    s->kid[1] = b;
    s->kid[2] = c;
    s->kid[3] = d;
    return s;
}

static Stx *fn1(const char *name, Stx *a)
{
    return L2(stx_ident(name), a);
}

static Stx *fn2(const char *name, Stx *a, Stx *b)
{
    return L3(stx_ident(name), a, b);
}

static Stx *let1(const char *name, Stx *rhs, Stx *body)
{
    Stx *bind = L2(stx_ident(name), rhs);
    Stx *binds = L1(bind);
    return L3(stx_ident("let"), binds, body);
}

static Stx *letrec1(const char *name, Stx *rhs, Stx *body)
{
    Stx *bind = L2(stx_ident(name), rhs);
    Stx *binds = L1(bind);
    return L3(stx_ident("letrec"), binds, body);
}

static Stx *lambda1(const char *name, Stx *body)
{
    return L3(stx_ident("lambda"), L1(stx_ident(name)), body);
}

static Stx *lambda2(const char *a, const char *b, Stx *body)
{
    return L3(stx_ident("lambda"), L2(stx_ident(a), stx_ident(b)), body);
}

static Stx *begin2(Stx *a, Stx *b)
{
    return L3(stx_ident("begin"), a, b);
}

static Stx *begin3(Stx *a, Stx *b, Stx *c)
{
    return L4(stx_ident("begin"), a, b, c);
}

static int mode_of_name(int name)
{
    if (name == sym("use-site")) {
        return MODE_USE_SITE;
    }
    if (name == sym("plain")) {
        return MODE_PLAIN;
    }
    return MODE_HYGIENIC;
}

// (define-syntax name (syntax-rule (mode p ...) template))
static Stx *macro_def(const char *name, const char *mode, int nparams,
                      const char *params[], Stx *tmpl)
{
    Stx *plist = stx_list(1 + nparams);
    Stx *rule = stx_list(3);
    Stx *def = stx_list(3);

    plist->kid[0] = stx_ident(mode);
    for (int i = 0; i < nparams; i++) {
        plist->kid[1 + i] = stx_ident(params[i]);
    }
    rule->kid[0] = stx_ident("syntax-rule");
    rule->kid[1] = plist;
    rule->kid[2] = tmpl;
    def->kid[0] = stx_ident("define-syntax");
    def->kid[1] = stx_ident(name);
    def->kid[2] = rule;
    return def;
}

typedef struct {
    const char *name;
    Stx *program; // a list of top-level forms
} Example;

static Example examples[16];
static int nexamples;

static void example_add(const char *name, Stx *program)
{
    examples[nexamples].name = name;
    examples[nexamples].program = program;
    nexamples = nexamples + 1;
}

static void init_examples(void)
{
    Stx *p;
    Stx *tmpl;
    const char *or_params[2];
    const char *if_params[2];
    const char *app_params[1];

    p = fn1("print", stx_str("Hello, world!"));
    example_add("hello", L1(p));

    p = fn1("print", fn2("-", fn2("*", fn2("+", stx_int(2), stx_int(3)), stx_int(4)), stx_int(6)));
    example_add("arithmetic", L1(p));

    p = let1("a", stx_int(3),
             let1("b", stx_int(5),
                  L4(stx_ident("if"),
                     fn2("<", stx_ident("a"), stx_ident("b")),
                     fn1("print", stx_ident("b")),
                     fn1("print", stx_ident("a")))));
    example_add("branch", L1(p));

    p = letrec1("fact",
                lambda1("n",
                        L4(stx_ident("if"),
                           fn2("<", stx_ident("n"), stx_int(2)),
                           stx_int(1),
                           fn2("*", stx_ident("n"),
                               fn1("fact", fn2("-", stx_ident("n"), stx_int(1)))))),
                fn1("print",
                    L2(lambda1("f", fn1("f", stx_int(5))), stx_ident("fact"))));
    example_add("call", L1(p));

    p = letrec1("sum",
                lambda2("i", "acc",
                        L4(stx_ident("if"),
                           fn2("<", stx_ident("i"), stx_int(11)),
                           fn2("sum", fn2("+", stx_ident("i"), stx_int(1)),
                               fn2("+", stx_ident("acc"), stx_ident("i"))),
                           stx_ident("acc"))),
                fn1("print", fn2("sum", stx_int(1), stx_int(0))));
    example_add("loop", L1(p));

    // A hygienic macro: my-or introduces its own `tmp`, so the use-site
    // `tmp` passed as the second argument still refers to the user's local.
    or_params[0] = "_a";
    or_params[1] = "_b";
    tmpl = let1("tmp", stx_ident("_a"),
                L4(stx_ident("if"), stx_ident("tmp"), stx_ident("tmp"),
                   stx_ident("_b")));
    p = L2(macro_def("my-or", "hygienic", 2, or_params, tmpl),
           let1("tmp", stx_int(7),
                begin2(fn1("print", fn2("my-or", stx_int(0), stx_ident("tmp"))),
                       fn1("print", stx_ident("tmp")))));
    example_add("hygiene", p);

    // my-if is hygienic, so a body that mentions `it` refers to the
    // user's binding (100). ana-if puts the use-site scopes on the `it` it
    // introduces, so that binding captures the body's `it` (5).
    if_params[0] = "_c";
    if_params[1] = "_t";
    p = stx_list(3);
    tmpl = L4(stx_ident("if"), stx_ident("_c"), stx_ident("_t"), stx_int(0));
    p->kid[0] = macro_def("my-if", "hygienic", 2, if_params, tmpl);
    tmpl = let1("it", stx_ident("_c"),
                L4(stx_ident("if"), stx_ident("it"), stx_ident("_t"),
                   stx_int(0)));
    p->kid[1] = macro_def("ana-if", "use-site", 2, if_params, tmpl);
    p->kid[2] = let1("it", stx_int(100),
                     begin3(fn1("print", fn2("my-if", stx_int(5), stx_ident("it"))),
                            fn1("print", fn2("ana-if", stx_int(5), stx_ident("it"))),
                            fn1("print", stx_ident("it"))));
    example_add("anaphoric", p);

    // A plain, old-style macro: no introduction scope at all, so its `tmp`
    // binder and the use site's `tmp` are both candidates for the `tmp` the
    // template puts in the body, and neither scope set contains the other.
    app_params[0] = "_f";
    tmpl = let1("tmp", stx_ident("_f"), stx_ident("_f"));
    p = L2(macro_def("plain-app", "plain", 1, app_params, tmpl),
           let1("tmp", stx_int(9), fn1("plain-app", stx_ident("tmp"))));
    example_add("ambiguous", p);

    p = fn1("print", stx_ident("free"));
    example_add("unbound", L1(p));
}

static Example *find_example(const char *name)
{
    for (int i = 0; i < nexamples; i++) {
        if (strcmp(examples[i].name, name) == 0) {
            return &examples[i];
        }
    }
    return NULL;
}

// ---------------------------------------------------------------------------
// Stage 2: expand
// ---------------------------------------------------------------------------

static Expr *core_program;

static void init_bindings(void)
{
    ScopeSet module;

    module = ss_empty();
    ss_add(&module, 0);
    for (int i = 0; i < (int)(sizeof(core_names) / sizeof(core_names[0])); i++) {
        add_binding(sym(core_names[i]), &module, BK_CORE, i);
    }
    for (int i = 0; i < (int)(sizeof(prim_names) / sizeof(prim_names[0])); i++) {
        add_binding(sym(prim_names[i]), &module, BK_PRIM, i);
    }
}

static void print_binding_table(FILE *out, const char *title)
{
    fprintf(out, "%s\n", title);
    for (int i = 0; i < nbinding; i++) {
        fputs("  ", out);
        print_binding(out, i);
        fputc('\n', out);
    }
}

static Stx *scoped_dup(const Stx *s, int sc)
{
    Stx *r = stx_dup(s);
    stx_scope_all(r, sc, 0);
    return r;
}

static void log_id(FILE *out, const char *what, const Id *id)
{
    fprintf(out, "%s%s", what, symbols[id->name]);
    ss_print(out, &id->sc);
}

static int id_from_stx(Id *id, const Stx *s)
{
    id->name = s->name;
    id->sc = s->sc;
    id->binding = -1;
    return 0;
}

// Instantiation substitutes each pattern variable with the argument syntax
// it was bound to. Everything else comes from the template, with the scopes
// the template had at the macro's definition site.
static Stx *instantiate(const Macro *m, const Stx *tmpl, Stx **args)
{
    int i;

    if (tmpl->kind == S_IDENT) {
        for (i = 0; i < m->nparams; i++) {
            if (tmpl->name == m->params[i]) {
                return stx_dup(args[i + 1]);
            }
        }
        return stx_dup(tmpl);
    }
    if (tmpl->kind == S_LIST) {
        Stx *r = stx_list(tmpl->n);
        for (i = 0; i < tmpl->n; i++) {
            r->kid[i] = instantiate(m, tmpl->kid[i], args);
        }
        return r;
    }
    return stx_dup(tmpl);
}

static void register_macro(const Stx *form, int depth)
{
    const Stx *name = form->kid[1];
    const Stx *rule = form->kid[2];
    const Stx *plist = rule->kid[1];
    Macro *m = &macro_pool[nmacro];
    int b;

    m->name = name->name;
    m->mode = mode_of_name(plist->kid[0]->name);
    m->nparams = plist->n - 1;
    for (int i = 0; i < m->nparams; i++) {
        m->params[i] = plist->kid[i + 1]->name;
    }
    m->tmpl = stx_dup(rule->kid[2]);
    // Template identifiers carry the scopes of the definition site, the way
    // a quoted syntax object does, so they keep resolving there after the
    // introduction scope is flipped on them.
    stx_add_set(m->tmpl, &name->sc);
    nmacro = nmacro + 1;
    b = add_binding(name->name, &name->sc, BK_MACRO, nmacro - 1);
    ind(dump_out, depth);
    fprintf(dump_out, "define-syntax %s", symbols[name->name]);
    ss_print(dump_out, &name->sc);
    fputs(": binds ", dump_out);
    print_binding(dump_out, b);
    fputc('\n', dump_out);
}

static Expr *expand_expr(Stx *s, int depth);

// Racket's rule for a hygienic macro: create an introduction scope, flip it
// on the use, instantiate the template, then flip it on the result. Arguments
// therefore lose the scope they never had, and identifiers that come from the
// template gain the scope that marks them as macro-introduced.
//
// The deliberately unhygienic variant runs the template in the lexical
// context of the use site instead: introduced identifiers copy the scopes of
// the use form's head, which is what a `datum->syntax` transformer does. That
// makes a binder it introduces able to capture a use-site identifier.
static Expr *expand_macro(Stx *form, int bindex, int depth)
{
    Macro *m = &macro_pool[binding_pool[bindex].detail];
    Stx *work;
    Stx *body;
    int intro = -1;

    ind(dump_out, depth);
    fprintf(dump_out, "apply macro %s", symbols[m->name]);
    ss_print(dump_out, &form->kid[0]->sc);
    fputs(": ", dump_out);
    if (m->mode == MODE_HYGIENIC) {
        fputs("hygienic\n", dump_out);
    } else if (m->mode == MODE_USE_SITE) {
        fputs("introduced identifiers take the use-site context\n", dump_out);
    } else {
        fputs("plain, definition-site scopes only\n", dump_out);
    }

    work = stx_dup(form);
    if (m->mode == MODE_HYGIENIC) {
        intro = new_scope();
        stx_scope_all(work, intro, 1);
        ind(dump_out, depth + 1);
        fprintf(dump_out, "introduction scope %d flipped on the use\n", intro);
    }
    ind(dump_out, depth + 1);
    fputs("use: ", dump_out);
    print_stx_line(dump_out, work);

    body = instantiate(m, m->tmpl, work->kid);
    ind(dump_out, depth + 1);
    fputs("instantiated: ", dump_out);
    print_stx_line(dump_out, body);

    if (m->mode == MODE_USE_SITE) {
        stx_add_set(body, &form->kid[0]->sc);
        ind(dump_out, depth + 1);
        fputs("use-site context ", dump_out);
        ss_print(dump_out, &form->kid[0]->sc);
        fputs(" copied to the introduced identifiers: ", dump_out);
        print_stx_line(dump_out, body);
    }

    if (m->mode == MODE_HYGIENIC) {
        stx_scope_all(body, intro, 1);
        ind(dump_out, depth + 1);
        fprintf(dump_out,
                "introduction scope %d flipped on the result: ", intro);
        print_stx_line(dump_out, body);
    }
    ind(dump_out, depth + 1);
    fputs("re-expand\n", dump_out);
    return expand_expr(body, depth + 2);
}

// During expansion an identifier that is not in head position is just carried
// into the core tree. It is resolved against the finished binding table in
// stage_resolve, which is where unbound and ambiguous references are
// reported.
static Expr *expand_ident(Stx *s)
{
    Expr *e = ex_new(EX_VAR);

    e->id.name = s->name;
    e->id.sc = s->sc;
    return e;
}

static int head_binding(const Stx *s)
{
    const Stx *head = s->kid[0];

    if (head->kind != S_IDENT) {
        return -1;
    }
    return resolve_id(head->name, &head->sc);
}

static Expr *expand_lambda(Stx *s, int depth)
{
    const Stx *params = s->kid[1];
    int sc = new_scope();
    Expr *e = ex_new(EX_LAMBDA);
    Id *ids = ex_binders(e, params->n);
    Expr **kids = ex_kids(e, 1);

    ind(dump_out, depth);
    fprintf(dump_out, "lambda scope %d added to parameters and body\n", sc);
    for (int i = 0; i < params->n; i++) {
        Stx *p = scoped_dup(params->kid[i], sc);
        int b;

        id_from_stx(&ids[i], p);
        b = add_binding(p->name, &p->sc, BK_VAR, 0);
        ids[i].binding = b;
        ind(dump_out, depth + 1);
        log_id(dump_out, "bind ", &ids[i]);
        fputs(" as ", dump_out);
        print_binding(dump_out, b);
        fputc('\n', dump_out);
    }
    kids[0] = expand_expr(scoped_dup(s->kid[2], sc), depth + 1);
    return e;
}

static Expr *expand_if(Stx *s, int depth)
{
    Expr *e = ex_new(EX_IF);
    Expr **kids = ex_kids(e, 3);

    kids[0] = expand_expr(s->kid[1], depth + 1);
    kids[1] = expand_expr(s->kid[2], depth + 1);
    kids[2] = expand_expr(s->kid[3], depth + 1);
    return e;
}

static Expr *expand_let(Stx *s, int depth, int rec)
{
    const Stx *bind = s->kid[1]->kid[0];
    int sc = new_scope();
    Stx *binder = scoped_dup(bind->kid[0], sc);
    Stx *rhs;
    Stx *body;
    Expr *e = ex_new(rec ? EX_LETREC : EX_LET);
    Id *ids = ex_binders(e, 1);
    Expr **kids = ex_kids(e, 2);
    int b;

    ind(dump_out, depth);
    if (rec) {
        fputs("letrec scope ", dump_out);
    } else {
        fputs("let scope ", dump_out);
    }
    fprintf(dump_out, "%d added to the binder", sc);
    if (rec) {
        fputs(", the right-hand side", dump_out);
    }
    fputs(" and the body\n", dump_out);

    b = add_binding(binder->name, &binder->sc, BK_VAR, 0);
    id_from_stx(&ids[0], binder);
    ids[0].binding = b;
    ind(dump_out, depth + 1);
    log_id(dump_out, "bind ", &ids[0]);
    fputs(" as ", dump_out);
    print_binding(dump_out, b);
    fputc('\n', dump_out);

    // A letrec binder is in scope in its own right-hand side, so the new
    // scope goes on the right-hand side too. A plain let leaves the
    // right-hand side alone.
    if (rec) {
        rhs = scoped_dup(bind->kid[1], sc);
    } else {
        rhs = stx_dup(bind->kid[1]);
    }
    body = scoped_dup(s->kid[2], sc);
    kids[0] = expand_expr(rhs, depth + 1);
    kids[1] = expand_expr(body, depth + 1);
    return e;
}

static Expr *expand_begin(Stx *s, int depth)
{
    Expr *e = ex_new(EX_BEGIN);
    Expr **kids = ex_kids(e, s->n - 1);

    for (int i = 1; i < s->n; i++) {
        kids[i - 1] = expand_expr(s->kid[i], depth + 1);
    }
    return e;
}

static Expr *expand_definition(Stx *s, int depth)
{
    register_macro(s, depth + 1);
    return NULL;
}

static Expr *expand_app(Stx *s, int depth)
{
    Expr *e = ex_new(EX_APP);
    Expr **kids = ex_kids(e, s->n);

    for (int i = 0; i < s->n; i++) {
        kids[i] = expand_expr(s->kid[i], depth + 1);
    }
    return e;
}

static Expr *expand_core(Stx *s, int bindex, int depth)
{
    int detail = binding_pool[bindex].detail;

    if (detail == C_LAMBDA) {
        return expand_lambda(s, depth);
    }
    if (detail == C_IF) {
        return expand_if(s, depth);
    }
    if (detail == C_LET) {
        return expand_let(s, depth, 0);
    }
    if (detail == C_LETREC) {
        return expand_let(s, depth, 1);
    }
    if (detail == C_BEGIN) {
        return expand_begin(s, depth);
    }
    return expand_definition(s, depth);
}

static Expr *expand_list(Stx *s, int depth)
{
    int b = head_binding(s);

    if (b >= 0) {
        if (binding_pool[b].kind == BK_MACRO) {
            return expand_macro(s, b, depth);
        }
        if (binding_pool[b].kind == BK_CORE) {
            return expand_core(s, b, depth);
        }
    }
    return expand_app(s, depth);
}

static Expr *expand_expr(Stx *s, int depth)
{
    if (s->kind == S_INT) {
        Expr *e = ex_new(EX_INT);
        e->num = s->num;
        return e;
    }
    if (s->kind == S_STR) {
        Expr *e = ex_new(EX_STR);
        e->num = s->name;
        return e;
    }
    if (s->kind == S_IDENT) {
        return expand_ident(s);
    }
    return expand_list(s, depth);
}

static Expr *expand_program(Stx *program, int depth)
{
    Expr *e = ex_new(EX_BEGIN);
    Expr *parts[MAX_TOP];
    int count = 0;

    for (int i = 0; i < program->n; i++) {
        Expr *part = expand_expr(program->kid[i], depth);
        if (part != NULL) {
            parts[count] = part;
            count = count + 1;
        }
    }
    Expr **kids = ex_kids(e, count);
    for (int i = 0; i < count; i++) {
        kids[i] = parts[i];
    }
    return e;
}
// ---------------------------------------------------------------------------
// Stage 3: resolve
// ---------------------------------------------------------------------------

// Expansion has to resolve heads to know whether a form is a macro or a core
// form, but an identifier in an expression position is only carried along.
// Once the table is final, every one of those is resolved here, and this is
// where an unbound or ambiguous reference is reported.
static void resolve_tree(Expr *e)
{
    int i;

    if (e->kind == EX_VAR) {
        e->resolved = resolve_id(e->id.name, &e->id.sc);
        return;
    }
    if (e->kind == EX_INT || e->kind == EX_STR) {
        return;
    }
    for (i = 0; i < e->nkid; i++) {
        resolve_tree(e->kid[i]);
    }
}

// ---------------------------------------------------------------------------
// Stage 4: run
// ---------------------------------------------------------------------------

enum { VAL_INT, VAL_STR, VAL_CLOSURE, VAL_PRIM };
enum { MAX_CELLS = 4096 };

typedef struct Cell Cell;

typedef struct {
    int kind;
    int num;          // VAL_INT, or the primitive for VAL_PRIM
    const char *text; // VAL_STR
    const Expr *lam;  // VAL_CLOSURE
    Cell *env;        // VAL_CLOSURE
} Value;

struct Cell {
    int binding;
    Value val;
    Cell *next;
};

static Cell cell_pool[MAX_CELLS];
static int ncells;
static char run_out[4096];
static int run_len;

static Value value_int(int n)
{
    Value v;

    v.kind = VAL_INT;
    v.num = n;
    v.text = NULL;
    v.lam = NULL;
    v.env = NULL;
    return v;
}

static Cell *push_cell(Cell *next, int binding, Value val)
{
    Cell *c = &cell_pool[ncells];

    ncells = ncells + 1;
    c->binding = binding;
    c->val = val;
    c->next = next;
    return c;
}

static Value lookup(Cell *env, int binding)
{
    Cell *c = env;

    while (c->binding != binding) {
        c = c->next;
    }
    return c->val;
}

static void emit(const char *text)
{
    size_t n = strlen(text);

    memcpy(run_out + run_len, text, n);
    run_len = run_len + (int)n;
}

static Value print_value(Value v)
{
    char buf[64];

    if (v.kind == VAL_STR) {
        emit(v.text);
    } else {
        snprintf(buf, sizeof buf, "%d", v.num);
        emit(buf);
    }
    emit("\n");
    return value_int(0);
}

static Value apply_prim(int prim, Value *args)
{
    if (prim == P_PRINT) {
        return print_value(args[0]);
    }
    if (prim == P_ADD) {
        return value_int(args[0].num + args[1].num);
    }
    if (prim == P_SUB) {
        return value_int(args[0].num - args[1].num);
    }
    if (prim == P_MUL) {
        return value_int(args[0].num * args[1].num);
    }
    return value_int(args[0].num < args[1].num);
}

static Value eval(const Expr *e, Cell *env);

static Value apply_closure(Value fn, Value *args)
{
    Cell *env = fn.env;

    for (int i = fn.lam->nbind - 1; i >= 0; i--) {
        env = push_cell(env, fn.lam->bind[i].binding, args[i]);
    }
    return eval(fn.lam->kid[0], env);
}

static Value eval(const Expr *e, Cell *env)
{
    Value v;
    Value args[MAX_ARGS];
    Cell *c;
    int i;

    if (e->kind == EX_INT) {
        return value_int(e->num);
    }
    if (e->kind == EX_STR) {
        v = value_int(1);
        v.kind = VAL_STR;
        v.text = symbols[e->num];
        return v;
    }
    if (e->kind == EX_VAR) {
        // A primitive has no cell: its binding names a built-in. Every other
        // variable was resolved to a binder, so it has one.
        if (binding_pool[e->resolved].kind == BK_PRIM) {
            v = value_int(binding_pool[e->resolved].detail);
            v.kind = VAL_PRIM;
            return v;
        }
        return lookup(env, e->resolved);
    }
    if (e->kind == EX_APP) {
        v = eval(e->kid[0], env);
        for (i = 1; i < e->nkid; i++) {
            args[i - 1] = eval(e->kid[i], env);
        }
        if (v.kind == VAL_PRIM) {
            return apply_prim(v.num, args);
        }
        return apply_closure(v, args);
    }
    if (e->kind == EX_IF) {
        v = eval(e->kid[0], env);
        if (v.num != 0) {
            return eval(e->kid[1], env);
        }
        return eval(e->kid[2], env);
    }
    if (e->kind == EX_LAMBDA) {
        v = value_int(0);
        v.kind = VAL_CLOSURE;
        v.lam = e;
        v.env = env;
        return v;
    }
    if (e->kind == EX_LET) {
        v = eval(e->kid[0], env);
        c = push_cell(env, e->bind[0].binding, v);
        return eval(e->kid[1], c);
    }
    if (e->kind == EX_LETREC) {
        c = push_cell(env, e->bind[0].binding, value_int(0));
        v = eval(e->kid[0], c);
        c->val = v;
        return eval(e->kid[1], c);
    }
    // begin
    v = value_int(0);
    for (i = 0; i < e->nkid; i++) {
        v = eval(e->kid[i], env);
    }
    return v;
}

// ---------------------------------------------------------------------------
// The four stages
// ---------------------------------------------------------------------------

// The reader would attach the module scope to everything it reads from the
// module body. The examples are already syntax, so this is where that scope
// is added.
static void stage_syntax(Stx *program)
{
    stx_scope_all(program, 0, 0);
    fputs("== stage_syntax ==\n", dump_out);
    fputs("module scope 0 on every identifier\nprogram: ", dump_out);
    print_stx_line(dump_out, program);
}

static void stage_expand(Stx *program)
{
    init_bindings();
    fputs("== stage_expand ==\n", dump_out);
    print_binding_table(dump_out, "initial binding table:");
    fputs("expansion:\n", dump_out);
    core_program = expand_program(program, 1);
    fputs("core tree, references unresolved:\n", dump_out);
    print_expr(dump_out, core_program, 0, 0);
    fputc('\n', dump_out);
}

static void stage_resolve(void)
{
    fputs("== stage_resolve ==\nresolution:\n", dump_out);
    resolve_tree(core_program);
    fputs("core tree, references resolved:\n", dump_out);
    print_expr(dump_out, core_program, 0, 1);
    fputc('\n', dump_out);
}

static void stage_run(void)
{
    fputs("== stage_run ==\n", dump_out);
    (void)eval(core_program, NULL);
    fputs("output:\n", dump_out);
    fwrite(run_out, 1, (size_t)run_len, dump_out);
}

int main(int argc, char **argv)
{
    Example *ex;

    dump_out = stderr;
    init_examples();
    if (argc < 2) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }
    ex = find_example(argv[1]);
    if (ex == NULL) {
        fprintf(stderr, "unknown example: %s\n", argv[1]);
        return 2;
    }
    if (setjmp(reject_jmp) != 0) {
        fputs("== rejected ==\n", dump_out);
        return 0;
    }
    stage_syntax(ex->program);
    stage_expand(ex->program);
    stage_resolve();
    stage_run();
    fwrite(run_out, 1, (size_t)run_len, stdout);
    return 0;
}
