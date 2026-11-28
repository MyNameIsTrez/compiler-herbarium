// compiler-herbarium: distilled/match
//
// Compiling pattern matching to a decision tree, after Luc Maranget,
// "Compiling pattern matching to good decision trees" (ML'08), and the match
// compiler in OCaml's lambda/matching.ml.
//
// The entry builds a match by hand over a few algebraic datatypes. Stage 2
// runs Maranget's matrix decomposition on it and prints every step: the
// column chosen by the heuristic, the specialized matrix of every constructor
// or literal, the default matrix, or-pattern expansion, and the usefulness
// check that drops a clause which can never match. The result is a decision
// tree; the last stage walks it on the example's value.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    MAX_COLS = 16,
    MAX_ROWS = 32,
    MAX_CTORS = 4,
    MAX_ARGS = 2,
    MAX_PATH = 8,
    MAX_CASES = 32,
    MAX_BINDS = 16
};

// ---------------------------------------------------------------------------
// Types
// ---------------------------------------------------------------------------

typedef struct Type Type;

typedef struct Ctor {
    const char *name;
    int arity;
    const Type *arg[MAX_ARGS];
} Ctor;

struct Type {
    const char *name;
    int is_int;
    int nctors;
    Ctor ctor[MAX_CTORS];
};

static Type ty_int_v;
static Type ty_tag_v;
static Type ty_list_v;
static Type ty_option_v;
static Type ty_pair_v;

static const Type *T_INT;
static const Type *T_TAG;
static const Type *T_LIST;
static const Type *T_OPTION;
static const Type *T_PAIR;

// Constructor indices, in declaration order.
enum {
    C_A = 0,
    C_B = 1,
    C_C = 2,
    C_NIL = 0,
    C_CONS = 1,
    C_NONE = 0,
    C_SOME = 1,
    C_PAIR = 0
};

// ---------------------------------------------------------------------------
// Occurrences: a path from the subject value down to one column
// ---------------------------------------------------------------------------

typedef struct Occ {
    int n;
    int d[MAX_PATH];
} Occ;

static Occ occ_root(int i)
{
    Occ o;

    o.n = 1;
    o.d[0] = i;
    return o;
}

static Occ occ_child(Occ o, int k)
{
    o.d[o.n] = k;
    o.n = o.n + 1;
    return o;
}

// ---------------------------------------------------------------------------
// Patterns
// ---------------------------------------------------------------------------

typedef enum { PAT_WILD, PAT_VAR, PAT_CTOR, PAT_LIT, PAT_OR } PatKind;

typedef struct Pat Pat;

struct Pat {
    PatKind kind;
    const Type *ty;
    const char *var;
    int cidx;
    int nargs;
    Pat *arg[MAX_ARGS];
    Pat *lhs;
    Pat *rhs;
    int lit;
};

// One static arena holds every pattern, value and tree node.  It keeps the
// dumps free of allocation order and gives the sanitizers nothing to report.
static unsigned char arena[1 << 20];
static size_t arena_used;

static void *xalloc(size_t n)
{
    void *p;

    n = (n + 7) & ~(size_t)7;
    p = arena + arena_used;
    arena_used = arena_used + n;
    return p;
}

static Pat *pat_new(PatKind kind, const Type *ty)
{
    Pat *p;

    p = xalloc(sizeof(Pat));
    p->kind = kind;
    p->ty = ty;
    return p;
}

static Pat *pat_wild(const Type *ty)
{
    return pat_new(PAT_WILD, ty);
}

static Pat *pat_var(const Type *ty, const char *name)
{
    Pat *p;

    p = pat_new(PAT_VAR, ty);
    p->var = name;
    return p;
}

static Pat *pat_lit(const Type *ty, int lit)
{
    Pat *p;

    p = pat_new(PAT_LIT, ty);
    p->lit = lit;
    return p;
}

static Pat *pat_const(const Type *ty, int cidx)
{
    Pat *p;

    p = pat_new(PAT_CTOR, ty);
    p->cidx = cidx;
    return p;
}

static Pat *pat_c1(const Type *ty, int cidx, Pat *a)
{
    Pat *p;

    p = pat_new(PAT_CTOR, ty);
    p->cidx = cidx;
    p->nargs = 1;
    p->arg[0] = a;
    return p;
}

static Pat *pat_c2(const Type *ty, int cidx, Pat *a, Pat *b)
{
    Pat *p;

    p = pat_new(PAT_CTOR, ty);
    p->cidx = cidx;
    p->nargs = 2;
    p->arg[0] = a;
    p->arg[1] = b;
    return p;
}

static Pat *pat_or(Pat *a, Pat *b)
{
    Pat *p;

    p = pat_new(PAT_OR, a->ty);
    p->lhs = a;
    p->rhs = b;
    return p;
}

static int is_wild(const Pat *p)
{
    return p->kind == PAT_WILD || p->kind == PAT_VAR;
}

// ---------------------------------------------------------------------------
// Values
// ---------------------------------------------------------------------------

typedef enum { VAL_INT, VAL_CTOR } ValKind;

typedef struct Val Val;

struct Val {
    ValKind kind;
    const Type *ty;
    int lit;
    int cidx;
    int nargs;
    Val *arg[MAX_ARGS];
};

static Val *val_new(ValKind kind, const Type *ty)
{
    Val *v;

    v = xalloc(sizeof(Val));
    v->kind = kind;
    v->ty = ty;
    return v;
}

static Val *val_int(int lit)
{
    Val *v;

    v = val_new(VAL_INT, T_INT);
    v->lit = lit;
    return v;
}

static Val *val_const(const Type *ty, int cidx)
{
    Val *v;

    v = val_new(VAL_CTOR, ty);
    v->cidx = cidx;
    return v;
}

static Val *val_c1(const Type *ty, int cidx, Val *a)
{
    Val *v;

    v = val_new(VAL_CTOR, ty);
    v->cidx = cidx;
    v->nargs = 1;
    v->arg[0] = a;
    return v;
}

static Val *val_c2(const Type *ty, int cidx, Val *a, Val *b)
{
    Val *v;

    v = val_new(VAL_CTOR, ty);
    v->cidx = cidx;
    v->nargs = 2;
    v->arg[0] = a;
    v->arg[1] = b;
    return v;
}

// ---------------------------------------------------------------------------
// Guards, clauses and examples
// ---------------------------------------------------------------------------

typedef enum { GUARD_NONE, GUARD_LT, GUARD_GT } GuardOp;

typedef struct Guard {
    GuardOp op;
    const char *var;
    int lit;
} Guard;

typedef struct Clause {
    Pat *pat[MAX_COLS];
    Guard guard;
    const char *action;
} Clause;

typedef struct Example {
    const char *name;
    int ncols;
    const Type *types[MAX_COLS];
    Val *vals[MAX_COLS];
    int nclauses;
    Clause clauses[MAX_ROWS];
} Example;

// ---------------------------------------------------------------------------
// Matrices and decision trees
// ---------------------------------------------------------------------------

typedef struct MRow {
    Pat *pat[MAX_COLS];
    int npat;
    int clause;
} MRow;

typedef struct Col {
    Occ occ;
    const Type *ty;
} Col;

typedef enum { TR_FAIL, TR_ARM, TR_BIND, TR_GUARD, TR_SWITCH } TrKind;

typedef struct Tree Tree;

struct Tree {
    TrKind kind;
    int clause;
    const char *var;
    Occ occ;
    Guard guard;
    Tree *body;
    Tree *other;
    const Type *ty;
    int is_int;
    int ncases;
    int key[MAX_CASES];
    int have[MAX_CASES];
    Tree *child[MAX_CASES];
    Tree *def;
    int complete;
};

typedef enum { HEUR_PAPER, HEUR_LEFT } Heuristic;

typedef struct Ctx {
    Example *ex;
    FILE *out;
    int trace;
    int depth;
    Heuristic heuristic;
} Ctx;

static MRow g_root_rows[MAX_ROWS];
static int g_root_n;
static Col g_root_cols[MAX_COLS];
static int g_root_ncols;

// ---------------------------------------------------------------------------
// Types and printers
// ---------------------------------------------------------------------------

static void init_types(void)
{
    T_INT = &ty_int_v;
    ty_int_v.name = "int";
    ty_int_v.is_int = 1;
    ty_int_v.nctors = 0;

    T_TAG = &ty_tag_v;
    ty_tag_v.name = "tag";
    ty_tag_v.is_int = 0;
    ty_tag_v.nctors = 3;
    ty_tag_v.ctor[0].name = "A";
    ty_tag_v.ctor[0].arity = 0;
    ty_tag_v.ctor[1].name = "B";
    ty_tag_v.ctor[1].arity = 0;
    ty_tag_v.ctor[2].name = "C";
    ty_tag_v.ctor[2].arity = 0;

    T_LIST = &ty_list_v;
    ty_list_v.name = "list";
    ty_list_v.is_int = 0;
    ty_list_v.nctors = 2;
    ty_list_v.ctor[0].name = "Nil";
    ty_list_v.ctor[0].arity = 0;
    ty_list_v.ctor[1].name = "Cons";
    ty_list_v.ctor[1].arity = 2;
    ty_list_v.ctor[1].arg[0] = T_INT;
    ty_list_v.ctor[1].arg[1] = T_LIST;

    T_OPTION = &ty_option_v;
    ty_option_v.name = "option";
    ty_option_v.is_int = 0;
    ty_option_v.nctors = 2;
    ty_option_v.ctor[0].name = "None";
    ty_option_v.ctor[0].arity = 0;
    ty_option_v.ctor[1].name = "Some";
    ty_option_v.ctor[1].arity = 1;
    ty_option_v.ctor[1].arg[0] = T_INT;

    T_PAIR = &ty_pair_v;
    ty_pair_v.name = "pair";
    ty_pair_v.is_int = 0;
    ty_pair_v.nctors = 1;
    ty_pair_v.ctor[0].name = "Pair";
    ty_pair_v.ctor[0].arity = 2;
    ty_pair_v.ctor[0].arg[0] = T_TAG;
    ty_pair_v.ctor[0].arg[1] = T_INT;
}

static void ind(FILE *out, int depth)
{
    for (int i = 0; i < depth; i++) {
        fputs("  ", out);
    }
}

static void print_occ(FILE *out, Occ o)
{
    fputs("v", out);
    for (int i = 0; i < o.n; i++) {
        fprintf(out, ".%d", o.d[i]);
    }
}

static void print_type(FILE *out, const Type *ty)
{
    fputs(ty->name, out);
}

// The definition of a type, one level deep: argument types are named, not
// expanded, so that the recursive list type terminates.
static void print_typedef(FILE *out, const Type *ty)
{
    if (ty->is_int) {
        fputs("int: literal integers\n", out);
        return;
    }
    fputs(ty->name, out);
    for (int c = 0; c < ty->nctors; c++) {
        if (c == 0) {
            fputs(" = ", out);
        } else {
            fputs(" | ", out);
        }
        fputs(ty->ctor[c].name, out);
        if (ty->ctor[c].arity > 0) {
            fputs("(", out);
            for (int a = 0; a < ty->ctor[c].arity; a++) {
                if (a > 0) {
                    fputs(", ", out);
                }
                fputs(ty->ctor[c].arg[a]->name, out);
            }
            fputs(")", out);
        }
    }
    fputc('\n', out);
}

static void print_pat(FILE *out, const Pat *p, int show_vars)
{
    switch (p->kind) { // GCOVR_EXCL_BR_LINE: every pattern kind has a case
    case PAT_WILD:
        fputs("_", out);
        break;
    case PAT_VAR:
        if (show_vars) {
            fputs(p->var, out);
        } else {
            fputs("_", out);
        }
        break;
    case PAT_LIT:
        fprintf(out, "%d", p->lit);
        break;
    case PAT_CTOR:
        fputs(p->ty->ctor[p->cidx].name, out);
        if (p->nargs > 0) {
            fputs("(", out);
            for (int a = 0; a < p->nargs; a++) {
                if (a > 0) {
                    fputs(", ", out);
                }
                print_pat(out, p->arg[a], show_vars);
            }
            fputs(")", out);
        }
        break;
    case PAT_OR:
        fputs("(", out);
        print_pat(out, p->lhs, show_vars);
        fputs(" | ", out);
        print_pat(out, p->rhs, show_vars);
        fputs(")", out);
        break;
    }
}

static void print_val(FILE *out, const Val *v)
{
    if (v->kind == VAL_INT) {
        fprintf(out, "%d", v->lit);
        return;
    }
    fputs(v->ty->ctor[v->cidx].name, out);
    if (v->nargs > 0) {
        fputs("(", out);
        for (int a = 0; a < v->nargs; a++) {
            if (a > 0) {
                fputs(", ", out);
            }
            print_val(out, v->arg[a]);
        }
        fputs(")", out);
    }
}

static void print_guard(FILE *out, const Guard *g)
{
    fputs(g->var, out);
    if (g->op == GUARD_LT) {
        fputs(" < ", out);
    } else {
        fputs(" > ", out);
    }
    fprintf(out, "%d", g->lit);
}

static void print_matrix(FILE *out, const MRow *rows, int nrows, const Col *cols,
                         int ncols, int depth, int show_vars)
{
    ind(out, depth);
    fprintf(out, "matrix %d row%s x %d col%s", nrows, nrows == 1 ? "" : "s",
            ncols, ncols == 1 ? "" : "s");
    if (ncols > 0) {
        fputs(" (", out);
        for (int i = 0; i < ncols; i++) {
            if (i > 0) {
                fputs(", ", out);
            }
            print_occ(out, cols[i].occ);
            fputs(":", out);
            print_type(out, cols[i].ty);
        }
        fputs(")", out);
    }
    fputc('\n', out);
    for (int r = 0; r < nrows; r++) {
        ind(out, depth + 1);
        fputs("[", out);
        for (int c = 0; c < rows[r].npat; c++) {
            if (c > 0) {
                fputs(", ", out);
            }
            print_pat(out, rows[r].pat[c], show_vars);
        }
        fprintf(out, "] -> clause %d\n", rows[r].clause);
    }
}

// ---------------------------------------------------------------------------
// Matrix operations
// ---------------------------------------------------------------------------

static int pat_test(const Pat *p)
{
    return p->kind == PAT_CTOR || p->kind == PAT_LIT;
}

static int pat_key(const Pat *p)
{
    return p->kind == PAT_LIT ? p->lit : p->cidx;
}

static int pat_arity(const Pat *p)
{
    return p->kind == PAT_CTOR ? p->nargs : 0;
}

static int collect_heads(const MRow *rows, int nrows, int j, int *is_int, int *keys)
{
    int n = 0;
    int first = 1;

    *is_int = 0;
    for (int r = 0; r < nrows; r++) {
        const Pat *p = rows[r].pat[j];
        int dup = 0;

        if (!pat_test(p)) {
            continue;
        }
        if (first) {
            *is_int = p->kind == PAT_LIT;
            first = 0;
        }
        for (int k = 0; k < n; k++) {
            if (keys[k] == pat_key(p)) {
                dup = 1;
            }
        }
        if (!dup) {
            keys[n] = pat_key(p);
            n = n + 1;
        }
    }
    return n;
}

static int wild_count(const MRow *rows, int nrows, int j)
{
    int n = 0;

    for (int r = 0; r < nrows; r++) {
        if (is_wild(rows[r].pat[j])) {
            n = n + 1;
        }
    }
    return n;
}

static int choose_column(const Ctx *ctx, const MRow *rows, int nrows, const Col *cols,
                         int ncols)
{
    int best = 0;
    int best_score = 1 << 30;

    if (ctx->heuristic == HEUR_LEFT) {
        return 0;
    }
    for (int j = 0; j < ncols; j++) {
        int is_int;
        int keys[MAX_CASES];
        int heads = collect_heads(rows, nrows, j, &is_int, keys);
        int complete = !cols[j].ty->is_int && heads == cols[j].ty->nctors;
        int b = heads + (complete ? 0 : 1);
        int score = b * 1024 + wild_count(rows, nrows, j) * 32 + j;

        if (score < best_score) {
            best = j;
            best_score = score;
        }
    }
    return best;
}

// Specialize every row on the constructor or literal [key] of column [j].  The
// arguments of the head replace the column, in place, and each keeps the
// occurrence that leads to it.
static void specialize_rows(const MRow *rows, int nrows, const Type **types, int ncols,
                            int j, int is_int, int key, MRow *out, int *nout,
                            const Type **otypes, int *ontypes)
{
    int arity = is_int ? 0 : types[j]->ctor[key].arity;
    int n = 0;
    int m = 0;

    for (int r = 0; r < nrows; r++) {
        const Pat *h = rows[r].pat[j];
        Pat *np[MAX_COLS];

        m = 0;

        if (pat_test(h) && pat_key(h) != key) {
            continue;
        }
        for (int c = 0; c < j; c++) {
            np[m] = rows[r].pat[c];
            m = m + 1;
        }
        if (is_wild(h)) {
            for (int k = 0; k < arity; k++) {
                np[m] = pat_wild(types[j]->ctor[key].arg[k]);
                m = m + 1;
            }
        } else {
            for (int k = 0; k < arity; k++) {
                np[m] = h->arg[k];
                m = m + 1;
            }
        }
        for (int c = j + 1; c < ncols; c++) {
            np[m] = rows[r].pat[c];
            m = m + 1;
        }
        for (int k = 0; k < m; k++) {
            out[n].pat[k] = np[k];
        }
        out[n].npat = m;
        out[n].clause = rows[r].clause;
        n = n + 1;
    }

    m = 0;
    for (int c = 0; c < ncols; c++) {
        if (c == j) {
            if (!is_int) {
                for (int k = 0; k < arity; k++) {
                    otypes[m] = types[j]->ctor[key].arg[k];
                    m = m + 1;
                }
            }
        } else {
            otypes[m] = types[c];
            m = m + 1;
        }
    }
    *nout = n;
    *ontypes = m;
}

// Rows whose head is a wildcard pass the test and must still be tried.
static void default_rows(const MRow *rows, int nrows, const Type **types, int ncols, int j,
                         MRow *out, int *nout, const Type **otypes, int *ontypes)
{
    int n = 0;
    int m = 0;

    for (int r = 0; r < nrows; r++) {
        int k = 0;

        if (!is_wild(rows[r].pat[j])) {
            continue;
        }
        for (int c = 0; c < ncols; c++) {
            if (c != j) {
                out[n].pat[k] = rows[r].pat[c];
                k = k + 1;
            }
        }
        out[n].npat = k;
        out[n].clause = rows[r].clause;
        n = n + 1;
    }
    for (int c = 0; c < ncols; c++) {
        if (c != j) {
            otypes[m] = types[c];
            m = m + 1;
        }
    }
    *nout = n;
    *ontypes = m;
}

// Maranget's usefulness algorithm, specialized to the leading column.  A row q
// is useful in a matrix P when some value matches q and no row of P.
static int useful(const MRow *rows, int nrows, const Type **types, int ntypes,
                  const Pat **q, int nq)
{
    MRow sub[MAX_ROWS];
    const Type *subtypes[MAX_COLS];
    int nsub = 0;
    int nst = 0;
    int is_int;
    int keys[MAX_CASES];
    int heads;
    int any;
    int complete;

    if (nq == 0) {
        return nrows == 0;
    }

    if (pat_test(q[0])) {
        Pat *rest[MAX_COLS];
        int m = 0;

        for (int k = 0; k < pat_arity(q[0]); k++) {
            rest[m] = q[0]->arg[k];
            m = m + 1;
        }
        for (int k = 1; k < nq; k++) {
            rest[m] = (Pat *)q[k];
            m = m + 1;
        }
        specialize_rows(rows, nrows, types, ntypes, 0, q[0]->kind == PAT_LIT, pat_key(q[0]),
                        sub, &nsub, subtypes, &nst);
        return useful(sub, nsub, subtypes, nst, (const Pat **)rest, m);
    }

    heads = collect_heads(rows, nrows, 0, &is_int, keys);
    any = 0;
    for (int k = 0; k < heads; k++) {
        Pat *rest[MAX_COLS];
        int m = 0;

        if (!is_int) {
            for (int a = 0; a < types[0]->ctor[keys[k]].arity; a++) {
                rest[m] = pat_wild(types[0]->ctor[keys[k]].arg[a]);
                m = m + 1;
            }
        }
        for (int c = 1; c < nq; c++) {
            rest[m] = (Pat *)q[c];
            m = m + 1;
        }
        specialize_rows(rows, nrows, types, ntypes, 0, is_int, keys[k], sub, &nsub, subtypes,
                        &nst);
        any = any || useful(sub, nsub, subtypes, nst, (const Pat **)rest, m);
    }

    // An integer signature is never complete, so the default matrix always
    // matters there.  For a constructor type it matters only while some
    // constructor is missing from the column.
    complete = !types[0]->is_int && heads == types[0]->nctors;
    if (!complete) {
        Pat *rest[MAX_COLS];

        for (int c = 1; c < nq; c++) {
            rest[c - 1] = (Pat *)q[c];
        }
        default_rows(rows, nrows, types, ntypes, 0, sub, &nsub, subtypes, &nst);
        any = any || useful(sub, nsub, subtypes, nst, (const Pat **)rest, nq - 1);
    }
    return any;
}

// ---------------------------------------------------------------------------
// Decision tree constructors
// ---------------------------------------------------------------------------

static Tree *tree_new(TrKind kind)
{
    Tree *t;

    t = xalloc(sizeof(Tree));
    t->kind = kind;
    return t;
}

static Tree *tree_fail(void)
{
    return tree_new(TR_FAIL);
}

static Tree *tree_arm(int clause)
{
    Tree *t;

    t = tree_new(TR_ARM);
    t->clause = clause;
    return t;
}

static Tree *tree_bind(const char *var, Occ occ, Tree *body)
{
    Tree *t;

    t = tree_new(TR_BIND);
    t->var = var;
    t->occ = occ;
    t->body = body;
    return t;
}

static Tree *tree_guard(Guard g, Tree *body, Tree *other)
{
    Tree *t;

    t = tree_new(TR_GUARD);
    t->guard = g;
    t->body = body;
    t->other = other;
    return t;
}

static int collect_binds(const Pat *p, Occ base, const char **names, Occ *occs, int n)
{
    switch (p->kind) {
    case PAT_VAR:
        names[n] = p->var;
        occs[n] = base;
        return n + 1;
    case PAT_CTOR:
        for (int a = 0; a < p->nargs; a++) {
            n = collect_binds(p->arg[a], occ_child(base, a), names, occs, n);
        }
        return n;
    case PAT_OR:
        // An or-pattern binds the same variables on both sides, so one side
        // is enough.
        return collect_binds(p->lhs, base, names, occs, n);
    default:
        return n;
    }
}

static Tree *wrap_binds(const Example *ex, const Clause *cl, Tree *body)
{
    const char *names[MAX_BINDS];
    Occ occs[MAX_BINDS];
    int n = 0;

    for (int c = 0; c < ex->ncols; c++) {
        n = collect_binds(cl->pat[c], occ_root(c), names, occs, n);
    }
    for (int k = n - 1; k >= 0; k--) {
        body = tree_bind(names[k], occs[k], body);
    }
    return body;
}

// ---------------------------------------------------------------------------
// Stage 2: matrix decomposition
// ---------------------------------------------------------------------------

static void print_head(FILE *out, const Type *ty, int is_int, int key)
{
    if (is_int) {
        fprintf(out, "%d", key);
    } else {
        fputs(ty->ctor[key].name, out);
    }
}

static Tree *build_tree(Ctx *ctx, const MRow *rows, int nrows, const Col *cols, int ncols);

static Tree *build_leaf(Ctx *ctx, const MRow *rows, int nrows, const Col *cols)
{
    const Clause *cl;
    Tree *tail;

    cl = &ctx->ex->clauses[rows[0].clause];
    if (cl->guard.op == GUARD_NONE) {
        if (ctx->trace) {
            ind(ctx->out, ctx->depth);
            fprintf(ctx->out, "leaf: clause %d\n", rows[0].clause);
        }
        return wrap_binds(ctx->ex, cl, tree_arm(rows[0].clause));
    }

    // The first row matches but its guard may fail, and then the clauses that
    // follow in this matrix still have to be tried.  Build that continuation
    // first, then put the guard in front of the arm.
    if (ctx->trace) {
        ind(ctx->out, ctx->depth);
        fprintf(ctx->out, "leaf: clause %d is guarded, else continue with the rest\n",
                rows[0].clause);
    }
    tail = build_tree(ctx, rows + 1, nrows - 1, cols, 0);
    return wrap_binds(ctx->ex, cl, tree_guard(cl->guard, tree_arm(rows[0].clause), tail));
}

static Tree *build_tree(Ctx *ctx, const MRow *rows, int nrows, const Col *cols, int ncols)
{
    const Type *types[MAX_COLS];
    const Type *subtypes[MAX_COLS];
    MRow sub[MAX_ROWS];
    Col subcols[MAX_COLS];
    int nsub = 0;
    int nst = 0;
    int keys[MAX_CASES];
    int is_int = 0;
    int heads;
    int j;
    Tree *t;

    if (ctx->trace) {
        print_matrix(ctx->out, rows, nrows, cols, ncols, ctx->depth, 0);
    }
    if (nrows == 0) {
        if (ctx->trace) {
            ind(ctx->out, ctx->depth);
            fputs("empty matrix: failure leaf\n", ctx->out);
        }
        return tree_fail();
    }
    if (ncols == 0) {
        return build_leaf(ctx, rows, nrows, cols);
    }

    for (int c = 0; c < ncols; c++) {
        types[c] = cols[c].ty;
    }
    j = choose_column(ctx, rows, nrows, cols, ncols);
    heads = collect_heads(rows, nrows, j, &is_int, keys);

    if (heads == 0) {
        if (ctx->trace) {
            ind(ctx->out, ctx->depth);
            fputs("column ", ctx->out);
            print_occ(ctx->out, cols[j].occ);
            fputs(" has no constructor or literal: drop it\n", ctx->out);
        }
        default_rows(rows, nrows, types, ncols, j, sub, &nsub, subtypes, &nst);
        nst = 0;
        for (int c = 0; c < ncols; c++) {
            if (c != j) {
                subcols[nst] = cols[c];
                nst = nst + 1;
            }
        }
        return build_tree(ctx, sub, nsub, subcols, nst);
    }

    for (int a = 1; a < heads; a++) {
        int key = keys[a];
        int b = a - 1;

        while (b >= 0 && keys[b] > key) {
            keys[b + 1] = keys[b];
            b = b - 1;
        }
        keys[b + 1] = key;
    }

    t = tree_new(TR_SWITCH);
    t->occ = cols[j].occ;
    t->ty = cols[j].ty;
    t->is_int = is_int;
    t->ncases = heads;
    if (ctx->trace) {
        ind(ctx->out, ctx->depth);
        fputs("choose column ", ctx->out);
        print_occ(ctx->out, cols[j].occ);
        fprintf(ctx->out, " (%s): %d head%s, switch on ", cols[j].ty->name, heads,
                heads == 1 ? "" : "s");
        print_occ(ctx->out, cols[j].occ);
        fputc('\n', ctx->out);
    }

    for (int k = 0; k < heads; k++) {
        int m = 0;

        t->key[k] = keys[k];
        specialize_rows(rows, nrows, types, ncols, j, is_int, keys[k], sub, &nsub, subtypes,
                        &nst);
        m = 0;
        for (int c = 0; c < ncols; c++) {
            if (c == j) {
                if (!is_int) {
                    for (int a = 0; a < cols[j].ty->ctor[keys[k]].arity; a++) {
                        subcols[m].occ = occ_child(cols[j].occ, a);
                        subcols[m].ty = cols[j].ty->ctor[keys[k]].arg[a];
                        m = m + 1;
                    }
                }
            } else {
                subcols[m] = cols[c];
                m = m + 1;
            }
        }
        if (ctx->trace) {
            ind(ctx->out, ctx->depth);
            fputs("case ", ctx->out);
            print_head(ctx->out, cols[j].ty, is_int, keys[k]);
            fputs(":\n", ctx->out);
        }
        ctx->depth = ctx->depth + 1;
        t->child[k] = build_tree(ctx, sub, nsub, subcols, m);
        ctx->depth = ctx->depth - 1;
    }

    t->complete = !cols[j].ty->is_int && heads == cols[j].ty->nctors;
    if (!t->complete) {
        default_rows(rows, nrows, types, ncols, j, sub, &nsub, subtypes, &nst);
        nst = 0;
        for (int c = 0; c < ncols; c++) {
            if (c != j) {
                subcols[nst] = cols[c];
                nst = nst + 1;
            }
        }
        if (ctx->trace) {
            ind(ctx->out, ctx->depth);
            fputs("default:\n", ctx->out);
        }
        ctx->depth = ctx->depth + 1;
        t->def = build_tree(ctx, sub, nsub, subcols, nst);
        ctx->depth = ctx->depth - 1;
    }
    return t;
}

static Tree *g_tree;

static void stage_matrix(Example *ex, FILE *out)
{
    Ctx ctx;

    fprintf(out, "== stage 2: matrix ==\n");
    ctx.ex = ex;
    ctx.out = out;
    ctx.trace = 1;
    ctx.depth = 0;
    ctx.heuristic = HEUR_PAPER;
    g_tree = build_tree(&ctx, g_root_rows, g_root_n, g_root_cols, g_root_ncols);
}

// ---------------------------------------------------------------------------
// Stage 3: the tree
// ---------------------------------------------------------------------------

static void print_tree(FILE *out, const Example *ex, const Tree *t, int depth)
{
    switch (t->kind) { // GCOVR_EXCL_BR_LINE: every tree node kind has a case
    case TR_FAIL:
        ind(out, depth);
        fputs("fail\n", out);
        break;
    case TR_ARM:
        ind(out, depth);
        fprintf(out, "arm clause %d: \"%s\"\n", t->clause, ex->clauses[t->clause].action);
        break;
    case TR_BIND:
        ind(out, depth);
        fprintf(out, "bind %s = ", t->var);
        print_occ(out, t->occ);
        fputc('\n', out);
        print_tree(out, ex, t->body, depth + 1);
        break;
    case TR_GUARD:
        ind(out, depth);
        fputs("guard ", out);
        print_guard(out, &t->guard);
        fputs(":\n", out);
        ind(out, depth + 1);
        fputs("true:\n", out);
        print_tree(out, ex, t->body, depth + 2);
        ind(out, depth + 1);
        fputs("false:\n", out);
        print_tree(out, ex, t->other, depth + 2);
        break;
    case TR_SWITCH:
        ind(out, depth);
        fputs("switch ", out);
        print_occ(out, t->occ);
        fprintf(out, " : %s", t->ty->name);
        if (t->complete) {
            fputs(" (complete signature)", out);
        }
        fputc('\n', out);
        for (int k = 0; k < t->ncases; k++) {
            ind(out, depth + 1);
            fputs("case ", out);
            print_head(out, t->ty, t->is_int, t->key[k]);
            fputs(":\n", out);
            print_tree(out, ex, t->child[k], depth + 2);
        }
        if (!t->complete) {
            ind(out, depth + 1);
            fputs("default:\n", out);
            print_tree(out, ex, t->def, depth + 2);
        }
        break;
    }
}

static int tree_nodes(const Tree *t)
{
    int n = 1;

    switch (t->kind) {
    case TR_BIND:
        n = n + tree_nodes(t->body);
        break;
    case TR_GUARD:
        n = n + tree_nodes(t->body);
        n = n + tree_nodes(t->other);
        break;
    case TR_SWITCH:
        for (int k = 0; k < t->ncases; k++) {
            n = n + tree_nodes(t->child[k]);
        }
        if (t->def != NULL) {
            n = n + tree_nodes(t->def);
        }
        break;
    default:
        break;
    }
    return n;
}

static int tree_switches(const Tree *t)
{
    int n = t->kind == TR_SWITCH ? 1 : 0;

    switch (t->kind) {
    case TR_BIND:
        n = n + tree_switches(t->body);
        break;
    case TR_GUARD:
        n = n + tree_switches(t->body);
        n = n + tree_switches(t->other);
        break;
    case TR_SWITCH:
        for (int k = 0; k < t->ncases; k++) {
            n = n + tree_switches(t->child[k]);
        }
        if (t->def != NULL) {
            n = n + tree_switches(t->def);
        }
        break;
    default:
        break;
    }
    return n;
}

static void stage_tree(Example *ex, FILE *out)
{
    Ctx left;
    Tree *lt;

    fprintf(out, "== stage 3: tree ==\n");
    print_tree(out, ex, g_tree, 0);
    {
        int switches = tree_switches(g_tree);
        int nodes = tree_nodes(g_tree);

        fprintf(out, "heuristic (branching, then wildcards, then leftmost): %d switches, %d nodes\n",
                switches, nodes);
    }

    left.ex = ex;
    left.out = out;
    left.trace = 0;
    left.depth = 0;
    left.heuristic = HEUR_LEFT;
    lt = build_tree(&left, g_root_rows, g_root_n, g_root_cols, g_root_ncols);
    {
        int switches = tree_switches(lt);
        int nodes = tree_nodes(lt);

        fprintf(out, "leftmost column: %d switches, %d nodes\n", switches, nodes);
    }
}

// ---------------------------------------------------------------------------
// Stage 4: run the tree
// ---------------------------------------------------------------------------

static int g_nbind;
static const char *g_bname[MAX_BINDS];
static Val *g_bval[MAX_BINDS];

static Val *val_at(Val **roots, Occ o)
{
    Val *v = roots[o.d[0]];

    for (int i = 1; i < o.n; i++) {
        v = v->arg[o.d[i]];
    }
    return v;
}

static Val *bind_value(const char *name)
{
    int i = g_nbind - 1;
    Val *v = NULL;

    while (v == NULL) {
        if (strcmp(g_bname[i], name) == 0) {
            v = g_bval[i];
        } else {
            i = i - 1;
        }
    }
    return v;
}

static void run_tree(const Example *ex, const Tree *t, Val **roots, FILE *prog, FILE *out,
                     int depth)
{
    Val *v;
    int key;

    switch (t->kind) { // GCOVR_EXCL_BR_LINE: every tree node kind has a case
    case TR_FAIL:
        ind(out, depth);
        fputs("no clause matches: failure leaf\n", out);
        return;
    case TR_ARM:
        ind(out, depth);
        fprintf(out, "arm clause %d: \"%s\"\n", t->clause, ex->clauses[t->clause].action);
        fprintf(prog, "%s\n", ex->clauses[t->clause].action);
        return;
    case TR_BIND:
        v = val_at(roots, t->occ);
        ind(out, depth);
        fprintf(out, "bind %s = ", t->var);
        print_occ(out, t->occ);
        fputs(" = ", out);
        print_val(out, v);
        fputc('\n', out);
        g_bname[g_nbind] = t->var;
        g_bval[g_nbind] = v;
        g_nbind = g_nbind + 1;
        run_tree(ex, t->body, roots, prog, out, depth + 1);
        g_nbind = g_nbind - 1;
        return;
    case TR_GUARD:
        v = bind_value(t->guard.var);
        ind(out, depth);
        fputs("guard ", out);
        print_guard(out, &t->guard);
        if (t->guard.op == GUARD_LT ? v->lit < t->guard.lit : v->lit > t->guard.lit) {
            fputs(": true\n", out);
            run_tree(ex, t->body, roots, prog, out, depth + 1);
        } else {
            fputs(": false\n", out);
            run_tree(ex, t->other, roots, prog, out, depth + 1);
        }
        return;
    case TR_SWITCH:
        v = val_at(roots, t->occ);
        key = t->is_int ? v->lit : v->cidx;
        ind(out, depth);
        fputs("switch ", out);
        print_occ(out, t->occ);
        fputs(" = ", out);
        print_val(out, v);
        for (int k = 0; k < t->ncases; k++) {
            if (t->key[k] == key) {
                fputs(": case ", out);
                print_head(out, t->ty, t->is_int, t->key[k]);
                fputc('\n', out);
                run_tree(ex, t->child[k], roots, prog, out, depth + 1);
                return;
            }
        }
        if (t->def != NULL) { // GCOVR_EXCL_BR_LINE: a complete switch matches every value of its type
            fputs(": default\n", out);
            run_tree(ex, t->def, roots, prog, out, depth + 1);
            return;
        }
        // GCOVR_EXCL_START: a complete switch matches every value of its type
        fputs(": no case and no default\n", out);
        // GCOVR_EXCL_STOP
    }
}

static void stage_run(Example *ex, FILE *out)
{
    Val *roots[MAX_COLS];

    fprintf(out, "== stage 4: run ==\n");
    for (int c = 0; c < ex->ncols; c++) {
        roots[c] = ex->vals[c];
        fputs("subject ", out);
        print_occ(out, occ_root(c));
        fputs(" : ", out);
        fputs(ex->types[c]->name, out);
        fputs(" = ", out);
        print_val(out, roots[c]);
        fputc('\n', out);
    }
    g_nbind = 0;
    run_tree(ex, g_tree, roots, stdout, out, 0);
}

// ---------------------------------------------------------------------------
// Or-pattern expansion
// ---------------------------------------------------------------------------

static int expand_pat(const Pat *p, Pat *out[MAX_CASES]);

static int expand_ctor(const Pat *p, int arg, Pat **cur, Pat *out[MAX_CASES])
{
    Pat *variants[MAX_CASES];
    int n;
    int total = 0;

    if (arg == p->nargs) {
        out[total] = pat_const(p->ty, p->cidx);
        for (int a = 0; a < p->nargs; a++) {
            out[total]->nargs = p->nargs;
            out[total]->arg[a] = cur[a];
        }
        return 1;
    }
    n = expand_pat(p->arg[arg], variants);
    for (int k = 0; k < n; k++) {
        Pat *save = cur[arg];

        cur[arg] = variants[k];
        total = total + expand_ctor(p, arg + 1, cur, out + total);
        cur[arg] = save;
    }
    return total;
}

// One or-pattern stands for the union of its branches, so it expands into one
// pattern per branch; a constructor around one expands into the product.
static int expand_pat(const Pat *p, Pat *out[MAX_CASES])
{
    if (p->kind == PAT_OR) {
        int n = expand_pat(p->lhs, out);

        return n + expand_pat(p->rhs, out + n);
    }
    if (p->kind == PAT_CTOR && p->nargs > 0) {
        Pat *cur[MAX_ARGS] = {NULL, NULL};

        return expand_ctor(p, 0, cur, out);
    }
    out[0] = (Pat *)p;
    return 1;
}

// The product of the expansions of every column.
static int expand_row(const Pat **pat, int ncols, Pat *out[MAX_COLS][MAX_CASES],
                      int *count)
{
    int total = 1;

    for (int c = 0; c < ncols; c++) {
        count[c] = expand_pat(pat[c], out[c]);
        total = total * count[c];
    }
    return total;
}

// ---------------------------------------------------------------------------
// Stage 1: patterns
// ---------------------------------------------------------------------------

static void print_clause(FILE *out, const Example *ex, int ci)
{
    const Clause *cl = &ex->clauses[ci];

    fprintf(out, "  #%d [", ci);
    for (int c = 0; c < ex->ncols; c++) {
        if (c > 0) {
            fputs(", ", out);
        }
        print_pat(out, cl->pat[c], 1);
    }
    fputs("]", out);
    if (cl->guard.op != GUARD_NONE) {
        fputs(" when ", out);
        print_guard(out, &cl->guard);
    }
    fprintf(out, " -> \"%s\"\n", cl->action);
}

static void stage_patterns(Example *ex, FILE *out)
{
    Pat *alts[MAX_COLS][MAX_CASES];
    int counts[MAX_COLS];
    int idx[MAX_COLS];
    MRow prev[MAX_ROWS];
    int nprev = 0;

    fprintf(out, "== stage 1: patterns ==\n");
    fprintf(out, "types:\n");
    for (int t = 0; t < 5; t++) {
        const Type *ty = t == 0 ? T_INT : t == 1 ? T_TAG : t == 2 ? T_LIST : t == 3 ? T_OPTION : T_PAIR;

        ind(out, 1);
        print_typedef(out, ty);
    }
    fprintf(out, "subject:\n");
    for (int c = 0; c < ex->ncols; c++) {
        fputs("  ", out);
        print_occ(out, occ_root(c));
        fputs(" : ", out);
        fputs(ex->types[c]->name, out);
        fputs(" = ", out);
        print_val(out, ex->vals[c]);
        fputc('\n', out);
    }
    fprintf(out, "clauses:\n");
    for (int ci = 0; ci < ex->nclauses; ci++) {
        print_clause(out, ex, ci);
    }

    fprintf(out, "expand or-patterns and check usefulness:\n");
    g_root_n = 0;
    for (int ci = 0; ci < ex->nclauses; ci++) {
        int total = expand_row((const Pat **)ex->clauses[ci].pat, ex->ncols, alts, counts);

        for (int c = 0; c < ex->ncols; c++) {
            idx[c] = 0;
        }
        for (int r = 0; r < total; r++) {
            Pat *row[MAX_COLS];
            MRow mr;
            int u;

            for (int c = 0; c < ex->ncols; c++) {
                row[c] = alts[c][idx[c]];
                mr.pat[c] = row[c];
            }
            mr.npat = ex->ncols;
            mr.clause = ci;
            u = useful(prev, nprev, (const Type **)ex->types, ex->ncols,
                       (const Pat **)row, ex->ncols);
            fputs("  [", out);
            for (int c = 0; c < ex->ncols; c++) {
                if (c > 0) {
                    fputs(", ", out);
                }
                print_pat(out, row[c], 0);
            }
            fprintf(out, "] -> clause %d: %s\n", ci, u ? "useful" : "redundant, dropped");
            if (u) {
                g_root_rows[g_root_n] = mr;
                g_root_n = g_root_n + 1;
            }
            if (u && ex->clauses[ci].guard.op == GUARD_NONE) {
                prev[nprev] = mr;
                nprev = nprev + 1;
            }
            for (int c = ex->ncols - 1; c >= 0; c--) {
                idx[c] = idx[c] + 1;
                if (idx[c] < counts[c]) {
                    break;
                }
                idx[c] = 0;
            }
        }
    }

    for (int c = 0; c < ex->ncols; c++) {
        g_root_cols[c].occ = occ_root(c);
        g_root_cols[c].ty = ex->types[c];
    }
    g_root_ncols = ex->ncols;

    fprintf(out, "matrix after the redundancy check:\n");
    print_matrix(out, g_root_rows, g_root_n, g_root_cols, g_root_ncols, 1, 0);
    {
        Pat *all[MAX_COLS];
        int reachable;

        for (int c = 0; c < ex->ncols; c++) {
            all[c] = pat_wild(ex->types[c]);
        }
        reachable = useful(g_root_rows, g_root_n, (const Type **)ex->types, ex->ncols,
                           (const Pat **)all, ex->ncols);
        if (reachable) {
            fprintf(out, "the match is not exhaustive: the failure leaf is reachable\n");
        } else {
            fprintf(out, "the match is exhaustive: the failure leaf is unreachable\n");
        }
    }
}

// ---------------------------------------------------------------------------
// Examples
// ---------------------------------------------------------------------------

static Example examples[8];
static int nexamples;

static Guard guard_none(void)
{
    Guard g = {GUARD_NONE, "", 0};

    return g;
}

static Guard guard_lt(const char *var, int lit)
{
    Guard g = {GUARD_LT, var, lit};

    return g;
}

static Guard guard_gt(const char *var, int lit)
{
    Guard g = {GUARD_GT, var, lit};

    return g;
}

static Clause *clause_add(Example *ex, Guard g, const char *action)
{
    Clause *c = &ex->clauses[ex->nclauses];

    ex->nclauses = ex->nclauses + 1;
    c->guard = g;
    c->action = action;
    return c;
}

static Pat *p_none(void)
{
    return pat_const(T_OPTION, C_NONE);
}

static Pat *p_nil(void)
{
    return pat_const(T_LIST, C_NIL);
}

static Val *v_nil(void)
{
    return val_const(T_LIST, C_NIL);
}

static Val *v_some(int k)
{
    Val *n = val_int(k);

    return val_c1(T_OPTION, C_SOME, n);
}

static Val *v_pair(int tag, int k)
{
    Val *t = val_const(T_TAG, tag);
    Val *n = val_int(k);

    return val_c2(T_PAIR, C_PAIR, t, n);
}

static Val *v_cons(int k, Val *tl)
{
    Val *n = val_int(k);

    return val_c2(T_LIST, C_CONS, n, tl);
}

static void init_examples(void)
{
    Example *e;
    Clause *c;
    Pat *a;
    Pat *b;
    Pat *ptl;
    Val *tl;

    e = &examples[nexamples];
    nexamples = nexamples + 1;
    e->name = "hello";
    e->ncols = 1;
    e->types[0] = T_OPTION;
    e->vals[0] = v_some(0);
    a = pat_lit(T_INT, 0);
    c = clause_add(e, guard_none(), "Hello, world!");
    c->pat[0] = pat_c1(T_OPTION, C_SOME, a);
    a = pat_wild(T_INT);
    c = clause_add(e, guard_none(), "some other value");
    c->pat[0] = pat_c1(T_OPTION, C_SOME, a);
    c = clause_add(e, guard_none(), "no value");
    c->pat[0] = p_none();

    e = &examples[nexamples];
    nexamples = nexamples + 1;
    e->name = "arithmetic";
    e->ncols = 1;
    e->types[0] = T_PAIR;
    e->vals[0] = v_pair(C_A, 14);
    a = pat_const(T_TAG, C_A);
    b = pat_wild(T_INT);
    c = clause_add(e, guard_none(), "14");
    c->pat[0] = pat_c2(T_PAIR, C_PAIR, a, b);
    a = pat_const(T_TAG, C_B);
    b = pat_wild(T_INT);
    c = clause_add(e, guard_none(), "0");
    c->pat[0] = pat_c2(T_PAIR, C_PAIR, a, b);
    a = pat_const(T_TAG, C_C);
    b = pat_wild(T_INT);
    c = clause_add(e, guard_none(), "0");
    c->pat[0] = pat_c2(T_PAIR, C_PAIR, a, b);

    e = &examples[nexamples];
    nexamples = nexamples + 1;
    e->name = "branch";
    e->ncols = 1;
    e->types[0] = T_OPTION;
    e->vals[0] = v_some(5);
    a = pat_var(T_INT, "n");
    c = clause_add(e, guard_lt("n", 3), "3");
    c->pat[0] = pat_c1(T_OPTION, C_SOME, a);
    a = pat_var(T_INT, "n");
    c = clause_add(e, guard_none(), "5");
    c->pat[0] = pat_c1(T_OPTION, C_SOME, a);
    c = clause_add(e, guard_none(), "0");
    c->pat[0] = p_none();

    e = &examples[nexamples];
    nexamples = nexamples + 1;
    e->name = "call";
    e->ncols = 1;
    e->types[0] = T_OPTION;
    e->vals[0] = v_some(120);
    a = pat_var(T_INT, "n");
    c = clause_add(e, guard_gt("n", 100), "120");
    c->pat[0] = pat_c1(T_OPTION, C_SOME, a);
    a = pat_var(T_INT, "n");
    c = clause_add(e, guard_none(), "0");
    c->pat[0] = pat_c1(T_OPTION, C_SOME, a);
    c = clause_add(e, guard_none(), "0");
    c->pat[0] = p_none();

    e = &examples[nexamples];
    nexamples = nexamples + 1;
    e->name = "loop";
    e->ncols = 1;
    e->types[0] = T_LIST;
    tl = v_cons(5, v_nil());
    e->vals[0] = v_cons(5, tl);
    a = pat_var(T_INT, "x");
    b = pat_var(T_INT, "y");
    ptl = pat_wild(T_LIST);
    b = pat_c2(T_LIST, C_CONS, b, ptl);
    c = clause_add(e, guard_gt("x", 10), "big");
    c->pat[0] = pat_c2(T_LIST, C_CONS, a, b);
    a = pat_lit(T_INT, 5);
    ptl = pat_lit(T_INT, 5);
    b = p_nil();
    ptl = pat_c2(T_LIST, C_CONS, ptl, b);
    c = clause_add(e, guard_none(), "55");
    c->pat[0] = pat_c2(T_LIST, C_CONS, a, ptl);
    a = pat_wild(T_INT);
    b = pat_wild(T_LIST);
    c = clause_add(e, guard_none(), "0");
    c->pat[0] = pat_c2(T_LIST, C_CONS, a, b);
    c = clause_add(e, guard_none(), "0");
    c->pat[0] = p_nil();

    e = &examples[nexamples];
    nexamples = nexamples + 1;
    e->name = "columns";
    e->ncols = 2;
    e->types[0] = T_TAG;
    e->types[1] = T_LIST;
    e->vals[0] = val_const(T_TAG, C_B);
    tl = v_cons(0, v_nil());
    e->vals[1] = tl;
    a = pat_wild(T_TAG);
    b = p_nil();
    c = clause_add(e, guard_none(), "empty");
    c->pat[0] = a;
    c->pat[1] = b;
    a = pat_const(T_TAG, C_A);
    b = pat_wild(T_LIST);
    ptl = pat_lit(T_INT, 0);
    b = pat_c2(T_LIST, C_CONS, ptl, b);
    c = clause_add(e, guard_none(), "a-zero");
    c->pat[0] = a;
    c->pat[1] = b;
    a = pat_const(T_TAG, C_B);
    b = pat_wild(T_LIST);
    ptl = pat_lit(T_INT, 0);
    b = pat_c2(T_LIST, C_CONS, ptl, b);
    c = clause_add(e, guard_none(), "b-zero");
    c->pat[0] = a;
    c->pat[1] = b;
    a = pat_const(T_TAG, C_C);
    b = pat_wild(T_LIST);
    ptl = pat_wild(T_INT);
    b = pat_c2(T_LIST, C_CONS, ptl, b);
    c = clause_add(e, guard_none(), "c-other");
    c->pat[0] = a;
    c->pat[1] = b;
    a = pat_wild(T_TAG);
    b = pat_wild(T_LIST);
    ptl = pat_wild(T_INT);
    b = pat_c2(T_LIST, C_CONS, ptl, b);
    c = clause_add(e, guard_none(), "other");
    c->pat[0] = a;
    c->pat[1] = b;

    e = &examples[nexamples];
    nexamples = nexamples + 1;
    e->name = "orpat";
    e->ncols = 1;
    e->types[0] = T_LIST;
    tl = v_cons(0, v_nil());
    e->vals[0] = tl;
    c = clause_add(e, guard_none(), "empty");
    c->pat[0] = p_nil();
    a = pat_lit(T_INT, 0);
    b = pat_var(T_LIST, "rest");
    a = pat_c2(T_LIST, C_CONS, a, b);
    b = pat_lit(T_INT, 1);
    ptl = pat_var(T_LIST, "rest");
    b = pat_c2(T_LIST, C_CONS, b, ptl);
    c = clause_add(e, guard_none(), "zero or one");
    c->pat[0] = pat_or(a, b);
    a = pat_lit(T_INT, 0);
    b = pat_wild(T_LIST);
    a = pat_c2(T_LIST, C_CONS, a, b);
    b = pat_lit(T_INT, 1);
    ptl = pat_wild(T_LIST);
    b = pat_c2(T_LIST, C_CONS, b, ptl);
    c = clause_add(e, guard_none(), "small");
    c->pat[0] = pat_or(a, b);
    a = pat_wild(T_INT);
    b = pat_wild(T_LIST);
    c = clause_add(e, guard_none(), "nonempty");
    c->pat[0] = pat_c2(T_LIST, C_CONS, a, b);

    e = &examples[nexamples];
    nexamples = nexamples + 1;
    e->name = "nomatch";
    e->ncols = 1;
    e->types[0] = T_OPTION;
    e->vals[0] = v_some(7);
    a = pat_lit(T_INT, 0);
    c = clause_add(e, guard_none(), "zero");
    c->pat[0] = pat_c1(T_OPTION, C_SOME, a);
    c = clause_add(e, guard_none(), "none");
    c->pat[0] = p_none();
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

int main(int argc, char **argv)
{
    Example *ex;

    init_types();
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
    stage_patterns(ex, stderr);
    stage_matrix(ex, stderr);
    stage_tree(ex, stderr);
    stage_run(ex, stderr);
    return 0;
}
