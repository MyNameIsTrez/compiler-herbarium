/*
 * kanren: a cut-down miniKanren.  A logic program is a set of relations, each a C
 * function that builds a goal.  A goal is run against a substitution state and
 * returns a lazy stream of states: mzero, a suspension, or a state and the rest of
 * the stream.  Disjunction is mplus, conjunction is bind, and the delays in mplus
 * and bind interleave the branches so a recursive relation that never terminates
 * cannot starve its sibling.  Unification walks the substitution and extends it
 * with a new binding; there is no trail, because every state keeps its own
 * substitution, and there is no cut.
 *
 * The design is miniKanren's: unify and walk from microKanren, the goals and the
 * stream operators from mk.scm.  The relations and the queries are built in C
 * because this repository leaves out parsers.
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------------------------------
 * Pools
 * ---------------------------------------------------------------------------------------- */

#define MAX_TERMS   (1 << 17)
#define MAX_GOALS   (1 << 14)
#define MAX_STREAMS (1 << 18)
#define MAX_SUBSTS  (1 << 18)
#define MAX_STATES  (1 << 16)

typedef struct Term Term;
typedef struct Goal Goal;
typedef struct Stream Stream;
typedef struct Subst Subst;
typedef struct State State;

struct Term {
    int kind;
    long num;
    const char *name;
    Term *car;
    Term *cdr;
};

enum { TK_VAR, TK_INT, TK_ATOM, TK_PAIR };

static Term terms[MAX_TERMS];
static int terms_used;
static long var_count;

typedef Goal *(*RelFn)(Term *, Term *, Term *);

struct Goal {
    int kind;
    Term *u;
    Term *v;
    Goal *a;
    Goal *b;
    RelFn fn;
    const char *name;
    Term *x;
    Term *y;
    Term *z;
};

enum { GK_UNIFY, GK_DISJ, GK_CONJ, GK_DELAY };

static Goal goals[MAX_GOALS];
static int goals_used;

struct Subst {
    int id;
    int var;
    Term *val;
    Subst *next;
};

static Subst substs[MAX_SUBSTS];
static int substs_used;
static int subst_ids;

struct State {
    int id;
    Subst *subst;
};

static State states[MAX_STATES];
static int states_used;
static int state_ids;

enum { SK_EMPTY, SK_CONS, SK_SUSP };
enum { SP_MPLUS, SP_BIND, SP_CALL };

struct Stream {
    int kind;
    int id;
    State *state;
    Stream *rest;
    int op;
    Stream *first;
    Stream *susp;
    Goal *goal;
};

static Stream streams[MAX_STREAMS];
static int streams_used;
static int stream_ids;
static Stream empty_stream = { SK_EMPTY, 0, NULL, NULL, 0, NULL, NULL, NULL };

/* Counters, reported by stage_run and reset for the main run only by a snapshot. */
static long c_unify, c_walk, c_bind, c_made, c_forced, c_answers;

/* ------------------------------------------------------------------------------------------
 * The trace of the stream as it is forced.  Bounded: a big query would otherwise
 * print thousands of events.
 * ---------------------------------------------------------------------------------------- */

#define TRACE_MAX 96
#define TRACE_LEN 200

static char trace_text[TRACE_MAX][TRACE_LEN];
static int trace_n;
static int trace_capped;

static void tracef(const char *fmt, ...)
{
    va_list ap;

    if (trace_n == TRACE_MAX) {
        trace_capped = 1;
        return;
    }
    va_start(ap, fmt);
    (void)vsnprintf(trace_text[trace_n], TRACE_LEN, fmt, ap);
    va_end(ap);
    trace_n++;
}

/* ------------------------------------------------------------------------------------------
 * Terms
 * ---------------------------------------------------------------------------------------- */

static void *pool_take(void *pool, int *used, int cap, size_t size, const char *what)
{
    void *p;

    if (*used == cap) { /* GCOVR_EXCL_BR_LINE: the fixed examples never fill a pool */
        fprintf(stderr, "kanren: %s pool exhausted\n", what); /* GCOVR_EXCL_LINE */
        exit(1);                                              /* GCOVR_EXCL_LINE */
    }
    p = (char *)pool + (size_t)*used * size;
    (*used)++;
    return p;
}

static Term *new_term(void)
{
    Term *t = pool_take(terms, &terms_used, MAX_TERMS, sizeof terms[0], "term");

    t->kind = TK_ATOM;
    t->num = 0;
    t->name = "";
    t->car = NULL;
    t->cdr = NULL;
    return t;
}

static Term *mkvar(void)
{
    Term *t = new_term();

    t->kind = TK_VAR;
    t->num = var_count++;
    return t;
}

static Term *mkint(long n)
{
    Term *t = new_term();

    t->kind = TK_INT;
    t->num = n;
    return t;
}

static Term *mkatom(const char *name)
{
    Term *t = new_term();

    t->kind = TK_ATOM;
    t->name = name;
    return t;
}

static Term *mkpair(Term *car, Term *cdr)
{
    Term *t = new_term();

    t->kind = TK_PAIR;
    t->car = car;
    t->cdr = cdr;
    return t;
}

static Term *ATOM_NIL, *ATOM_ZERO, *ATOM_S;
static Term *ATOM_ADD, *ATOM_SUB, *ATOM_MUL;

static void init_atoms(void)
{
    ATOM_NIL = mkatom("()");
    ATOM_ZERO = mkatom("0");
    ATOM_S = mkatom("s");
    ATOM_ADD = mkatom("add");
    ATOM_SUB = mkatom("sub");
    ATOM_MUL = mkatom("mul");
}

/* A Peano numeral n is (s (s ... 0)): a two-element list at every level. */
static Term *nat(long n)
{
    Term *t = ATOM_ZERO;
    long i;

    for (i = 0; i < n; i++) {
        Term *rest = mkpair(t, ATOM_NIL);

        t = mkpair(ATOM_S, rest);
    }
    return t;
}

static int is_nil(Term *t)
{
    return t->kind == TK_ATOM && strcmp(t->name, "()") == 0;
}

/* A ground Peano numeral is printed in decimal in the answers; the dumps show the
 * term.  The walk accepts only the canonical shape (s (s ... 0)). */
static int numeral_value(Term *t, long *out)
{
    long n = 0;

    while (t->kind == TK_PAIR) {
        if (t->car->kind != TK_ATOM)
            return 0;
        if (strcmp(t->car->name, "s") != 0)
            return 0;
        if (t->cdr->kind != TK_PAIR)
            return 0;
        if (!is_nil(t->cdr->cdr))
            return 0;
        n++;
        t = t->cdr->car;
    }
    if (t->kind != TK_ATOM)
        return 0;
    if (strcmp(t->name, "0") != 0)
        return 0;
    *out = n;
    return 1;
}

/* ------------------------------------------------------------------------------------------
 * Formatting: terms, substitutions and states go into bounded buffers so a trace
 * line never holds an address and is the same under gcc and clang.
 * ---------------------------------------------------------------------------------------- */

static void put_str(char **p, char *end, const char *s)
{
    while (*s != '\0' && *p + 1 < end) { /* GCOVR_EXCL_BR_LINE: no trace line fills its buffer */
        **p = *s;
        (*p)++;
        s++;
    }
    **p = '\0';
}

static void put_long(char **p, char *end, long n)
{
    char tmp[24];

    (void)snprintf(tmp, sizeof tmp, "%ld", n);
    put_str(p, end, tmp);
}

static void fmt_term(char **p, char *end, Term *t, int depth);

static void fmt_list(char **p, char *end, Term *t, int depth)
{
    put_str(p, end, "(");
    for (;;) {
        fmt_term(p, end, t->car, depth - 1);
        t = t->cdr;
        if (t->kind != TK_PAIR)
            break;
        put_str(p, end, " ");
    }
    if (!is_nil(t)) {
        put_str(p, end, " . ");
        fmt_term(p, end, t, depth - 1);
    }
    put_str(p, end, ")");
}

static void fmt_term(char **p, char *end, Term *t, int depth)
{
    if (depth <= 0) {
        put_str(p, end, "...");
        return;
    }
    if (t->kind == TK_VAR) {
        put_str(p, end, "v");
        put_long(p, end, t->num);
    } else if (t->kind == TK_INT) {
        put_long(p, end, t->num);
    } else if (t->kind == TK_ATOM) {
        put_str(p, end, t->name);
    } else {
        fmt_list(p, end, t, depth);
    }
}

static void fmt_subst(char **p, char *end, Subst *s)
{
    int total = 0;
    int shown = 0;
    Subst *b;

    for (b = s; b != NULL; b = b->next)
        total++;
    put_str(p, end, "S");
    put_long(p, end, s == NULL ? 0 : s->id);
    put_str(p, end, " {");
    for (b = s; b != NULL && shown < 2; b = b->next) {
        if (shown != 0)
            put_str(p, end, ", ");
        put_str(p, end, "v");
        put_long(p, end, b->var);
        put_str(p, end, "=");
        fmt_term(p, end, b->val, 2);
        shown++;
    }
    if (total > shown) {
        put_str(p, end, ", +");
        put_long(p, end, total - shown);
    }
    put_str(p, end, "}");
}

static void fmt_state(char **p, char *end, State *s)
{
    put_str(p, end, "c");
    put_long(p, end, s->id);
    put_str(p, end, "/");
    fmt_subst(p, end, s->subst);
}

/* ------------------------------------------------------------------------------------------
 * Substitutions and unification.  A binding is prepended, so a state's substitution
 * is persistent: a failed branch simply drops its pointer.  No trail, no undo.
 * ---------------------------------------------------------------------------------------- */

static Subst *find_binding(Subst *s, long var)
{
    while (s != NULL && s->var != var)
        s = s->next;
    return s;
}

static Term *walk(Subst *s, Term *t)
{
    while (t->kind == TK_VAR) {
        Subst *b = find_binding(s, t->num);

        if (b == NULL)
            break;
        t = b->val;
        c_walk++;
    }
    return t;
}

static Subst *ext_s(Subst *s, long var, Term *val)
{
    Subst *b = pool_take(substs, &substs_used, MAX_SUBSTS, sizeof substs[0], "substitution");

    b->id = ++subst_ids;
    b->var = (int)var;
    b->val = val;
    b->next = s;
    c_bind++;
    return b;
}

typedef struct {
    Subst *s;
    int ok;
} URes;

static URes unify(Subst *s, Term *u, Term *v)
{
    URes r;

    c_unify++;
    u = walk(s, u);
    v = walk(s, v);
    if (u->kind == TK_VAR && v->kind == TK_VAR && u->num == v->num) {
        r.s = s;
        r.ok = 1;
        return r;
    }
    if (u->kind == TK_VAR) {
        r.s = ext_s(s, u->num, v);
        r.ok = 1;
        return r;
    }
    if (v->kind == TK_VAR) {
        r.s = ext_s(s, v->num, u);
        r.ok = 1;
        return r;
    }
    if (u->kind == TK_PAIR && v->kind == TK_PAIR) {
        URes head = unify(s, u->car, v->car);

        if (!head.ok)
            return head;
        return unify(head.s, u->cdr, v->cdr);
    }
    if (u->kind == TK_INT && v->kind == TK_INT && u->num == v->num) {
        r.s = s;
        r.ok = 1;
        return r;
    }
    if (u->kind == TK_ATOM && v->kind == TK_ATOM && strcmp(u->name, v->name) == 0) {
        r.s = s;
        r.ok = 1;
        return r;
    }
    r.s = s;
    r.ok = 0;
    return r;
}

/* ------------------------------------------------------------------------------------------
 * Goals
 * ---------------------------------------------------------------------------------------- */

static Goal *new_goal(int kind)
{
    Goal *g = pool_take(goals, &goals_used, MAX_GOALS, sizeof goals[0], "goal");

    g->kind = kind;
    g->u = NULL;
    g->v = NULL;
    g->a = NULL;
    g->b = NULL;
    g->fn = NULL;
    g->name = "";
    g->x = NULL;
    g->y = NULL;
    g->z = NULL;
    return g;
}

static Goal *g_unify(Term *u, Term *v)
{
    Goal *g = new_goal(GK_UNIFY);

    g->u = u;
    g->v = v;
    return g;
}

static Goal *g_disj(Goal *a, Goal *b)
{
    Goal *g = new_goal(GK_DISJ);

    g->a = a;
    g->b = b;
    return g;
}

static Goal *g_conj(Goal *a, Goal *b)
{
    Goal *g = new_goal(GK_CONJ);

    g->a = a;
    g->b = b;
    return g;
}

/* A delayed relation call.  The body is built only when the suspension is forced, so
 * a recursive relation allocates its fresh variables once per level. */
static Goal *g_delay(const char *name, RelFn fn, Term *x, Term *y, Term *z)
{
    Goal *g = new_goal(GK_DELAY);

    g->fn = fn;
    g->name = name;
    g->x = x;
    g->y = y;
    g->z = z;
    return g;
}

static const char *goal_name(Goal *g)
{
    if (g->kind == GK_UNIFY)
        return "unify";
    if (g->kind == GK_DISJ)
        return "disj";
    if (g->kind == GK_CONJ)
        return "conj";
    return g->name;
}

/* ------------------------------------------------------------------------------------------
 * Streams: mzero, unit, mplus, bind.  Each suspension carries what to compute when it
 * is forced, never a host pointer that could differ between runs.
 * ---------------------------------------------------------------------------------------- */

static Stream *stream_cons(State *state, Stream *rest)
{
    Stream *s = pool_take(streams, &streams_used, MAX_STREAMS, sizeof streams[0], "stream");

    s->kind = SK_CONS;
    s->id = ++stream_ids;
    s->state = state;
    s->rest = rest;
    s->op = 0;
    s->first = NULL;
    s->susp = NULL;
    s->goal = NULL;
    return s;
}

static Stream *stream_susp(int op, Stream *first, Stream *susp, Goal *goal)
{
    Stream *s = pool_take(streams, &streams_used, MAX_STREAMS, sizeof streams[0], "stream");

    s->kind = SK_SUSP;
    s->id = ++stream_ids;
    s->state = NULL;
    s->rest = NULL;
    s->op = op;
    s->first = first;
    s->susp = susp;
    s->goal = goal;
    c_made++;
    return s;
}

static Stream *force(Stream *s);
static Stream *bind_stream(Stream *s, Goal *g);
static Stream *apply_goal(Goal *g, State *s);

static Stream *mplus(Stream *a, Stream *b)
{
    Stream *r;

    if (a->kind == SK_EMPTY) {
        tracef("mplus empty -> #%d", b->id);
        return b;
    }
    if (a->kind == SK_SUSP) {
        r = stream_susp(SP_MPLUS, b, a, NULL);
        tracef("mplus #%d #%d: #%d suspends, #%d goes first -> #%d",
               a->id, b->id, a->id, b->id, r->id);
        return r;
    }
    {
        Stream *tail = mplus(a->rest, b);

        r = stream_cons(a->state, tail);
        tracef("mplus #%d #%d -> cons #%d", a->id, b->id, r->id);
        return r;
    }
}

static Stream *bind_stream(Stream *s, Goal *g)
{
    Stream *r;

    if (s->kind == SK_EMPTY) {
        tracef("bind empty on %s -> empty", goal_name(g));
        return s;
    }
    if (s->kind == SK_SUSP) {
        r = stream_susp(SP_BIND, NULL, s, g);
        tracef("bind #%d on %s suspends -> #%d", s->id, goal_name(g), r->id);
        return r;
    }
    {
        Stream *head = apply_goal(g, s->state);
        Stream *tail = stream_susp(SP_BIND, NULL, s->rest, g);
        Stream *both = mplus(head, tail);

        r = both;
        tracef("bind #%d on %s -> #%d", s->id, goal_name(g), r->id);
        return r;
    }
}

static Stream *force(Stream *s)
{
    while (s->kind == SK_SUSP) {
        Stream *next;

        c_forced++;
        if (s->op == SP_MPLUS) {
            Stream *inner = force(s->susp);

            tracef("force #%d (swap): #%d then #%d", s->id, s->first->id, inner->id);
            next = mplus(s->first, inner);
        } else if (s->op == SP_BIND) {
            Stream *inner = force(s->susp);

            tracef("force #%d (bind %s)", s->id, goal_name(s->goal));
            next = bind_stream(inner, s->goal);
        } else {
            Goal *body = s->goal->fn(s->goal->x, s->goal->y, s->goal->z);

            tracef("force #%d (call %s)", s->id, s->goal->name);
            next = apply_goal(body, s->state);
        }
        s = next;
    }
    return s;
}

static Stream *apply_goal(Goal *g, State *s)
{
    char u[TRACE_LEN];
    char v[TRACE_LEN];
    char *p;
    char *q;

    if (g->kind == GK_UNIFY) {
        URes r = unify(s->subst, g->u, g->v);

        p = u;
        q = u + sizeof u;
        fmt_term(&p, q, g->u, 6);
        p = v;
        q = v + sizeof v;
        fmt_term(&p, q, g->v, 6);
        if (!r.ok) {
            tracef("unify %s %s -> fail", u, v);
            return &empty_stream;
        }
        {
            State *ns = pool_take(states, &states_used, MAX_STATES, sizeof states[0], "state");

            ns->id = ++state_ids;
            ns->subst = r.s;
            tracef("unify %s %s -> c%d", u, v, ns->id);
            return stream_cons(ns, &empty_stream);
        }
    }
    if (g->kind == GK_DISJ) {
        Stream *left = apply_goal(g->a, s);
        Stream *right = apply_goal(g->b, s);

        return mplus(left, right);
    }
    if (g->kind == GK_CONJ) {
        Stream *left = apply_goal(g->a, s);

        return bind_stream(left, g->b);
    }
    {
        Stream *r = stream_susp(SP_CALL, NULL, NULL, g);

        r->state = s;
        tracef("call %s suspends -> #%d", g->name, r->id);
        return r;
    }
}

/* ------------------------------------------------------------------------------------------
 * The relations of the program.  Every relation has three parameter slots so one
 * function type serves all of them; a relation that needs fewer ignores the rest.
 * ---------------------------------------------------------------------------------------- */

static Goal *r_greeting(Term *x, Term *unused1, Term *unused2)
{
    (void)unused1;
    (void)unused2;
    return g_unify(x, mkatom("Hello, world!"));
}

static Goal *r_conso(Term *h, Term *t, Term *out)
{
    Term *pair = mkpair(h, t);

    return g_unify(out, pair);
}

static Goal *r_appendo(Term *l, Term *s, Term *out)
{
    Term *a;
    Term *d;
    Term *res;
    Goal *nil_l;
    Goal *nil_out;
    Goal *clause1;
    Goal *clause2;

    a = mkvar();
    d = mkvar();
    res = mkvar();
    nil_l = g_unify(l, ATOM_NIL);
    nil_out = g_unify(s, out);
    clause1 = g_conj(nil_l, nil_out);
    {
        Goal *g1 = r_conso(a, d, l);
        Goal *g2 = r_conso(a, res, out);
        Goal *g3 = g_delay("appendo", r_appendo, d, s, res);

        clause2 = g_conj(g1, g_conj(g2, g3));
    }
    return g_disj(clause1, clause2);
}

static Goal *r_membero(Term *x, Term *l, Term *unused)
{
    Term *tail;
    Goal *clause1;
    Goal *clause2;

    (void)unused;
    tail = mkvar();
    clause1 = g_unify(l, mkpair(x, tail));
    {
        Term *d = mkvar();
        Goal *g1 = g_unify(l, mkpair(mkvar(), d));
        Goal *g2 = g_delay("membero", r_membero, x, d, NULL);

        clause2 = g_conj(g1, g2);
    }
    return g_disj(clause1, clause2);
}

static Goal *r_addo(Term *a, Term *b, Term *c)
{
    Term *a1;
    Term *c1;
    Goal *clause1;
    Goal *clause2;

    a1 = mkvar();
    c1 = mkvar();
    clause1 = g_conj(g_unify(a, ATOM_ZERO), g_unify(b, c));
    {
        Goal *g1 = g_unify(a, mkpair(ATOM_S, mkpair(a1, ATOM_NIL)));
        Goal *g2 = g_unify(c, mkpair(ATOM_S, mkpair(c1, ATOM_NIL)));
        Goal *g3 = g_delay("addo", r_addo, a1, b, c1);

        clause2 = g_conj(g1, g_conj(g2, g3));
    }
    return g_disj(clause1, clause2);
}

static Goal *r_mulo(Term *a, Term *b, Term *c)
{
    Term *a1;
    Term *p;
    Goal *clause1;
    Goal *clause2;

    a1 = mkvar();
    p = mkvar();
    clause1 = g_conj(g_unify(a, ATOM_ZERO), g_unify(c, ATOM_ZERO));
    {
        Goal *g1 = g_unify(a, mkpair(ATOM_S, mkpair(a1, ATOM_NIL)));
        Goal *g2 = g_delay("mulo", r_mulo, a1, b, p);
        Goal *g3 = g_delay("addo", r_addo, b, p, c);

        clause2 = g_conj(g1, g_conj(g2, g3));
    }
    return g_disj(clause1, clause2);
}

static Goal *r_subo(Term *a, Term *b, Term *c)
{
    Term *a1;
    Term *b1;
    Goal *clause1;
    Goal *clause2;

    a1 = mkvar();
    b1 = mkvar();
    clause1 = g_conj(g_unify(b, ATOM_ZERO), g_unify(a, c));
    {
        Goal *g1 = g_unify(a, mkpair(ATOM_S, mkpair(a1, ATOM_NIL)));
        Goal *g2 = g_unify(b, mkpair(ATOM_S, mkpair(b1, ATOM_NIL)));
        Goal *g3 = g_delay("subo", r_subo, a1, b1, c);

        clause2 = g_conj(g1, g_conj(g2, g3));
    }
    return g_disj(clause1, clause2);
}

static Goal *r_lto(Term *a, Term *b, Term *unused)
{
    Term *a1;
    Term *b1;
    Term *w;
    Goal *clause1;
    Goal *clause2;

    (void)unused;
    a1 = mkvar();
    b1 = mkvar();
    w = mkvar();
    clause1 = g_conj(g_unify(a, ATOM_ZERO),
                     g_unify(b, mkpair(ATOM_S, mkpair(w, ATOM_NIL))));
    {
        Goal *g1 = g_unify(a, mkpair(ATOM_S, mkpair(a1, ATOM_NIL)));
        Goal *g2 = g_unify(b, mkpair(ATOM_S, mkpair(b1, ATOM_NIL)));
        Goal *g3 = g_delay("lto", r_lto, a1, b1, NULL);

        clause2 = g_conj(g1, g_conj(g2, g3));
    }
    return g_disj(clause1, clause2);
}

static Goal *r_facto(Term *n, Term *f, Term *unused)
{
    Term *n1;
    Term *f1;
    Term *sn;
    Goal *clause1;
    Goal *clause2;

    (void)unused;
    n1 = mkvar();
    f1 = mkvar();
    sn = mkpair(ATOM_S, mkpair(n1, ATOM_NIL));
    clause1 = g_conj(g_unify(n, ATOM_ZERO), g_unify(f, nat(1)));
    {
        Goal *g1 = g_unify(n, sn);
        Goal *g2 = g_delay("facto", r_facto, n1, f1, NULL);
        Goal *g3 = g_delay("mulo", r_mulo, sn, f1, f);

        clause2 = g_conj(g1, g_conj(g2, g3));
    }
    return g_disj(clause1, clause2);
}

static Goal *r_sumto(Term *n, Term *t, Term *unused)
{
    Term *n1;
    Term *t1;
    Term *sn;
    Goal *clause1;
    Goal *clause2;

    (void)unused;
    n1 = mkvar();
    t1 = mkvar();
    sn = mkpair(ATOM_S, mkpair(n1, ATOM_NIL));
    clause1 = g_conj(g_unify(n, ATOM_ZERO), g_unify(t, ATOM_ZERO));
    {
        Goal *g1 = g_unify(n, sn);
        Goal *g2 = g_delay("sumto", r_sumto, n1, t1, NULL);
        Goal *g3 = g_delay("addo", r_addo, t1, sn, t);

        clause2 = g_conj(g1, g_conj(g2, g3));
    }
    return g_disj(clause1, clause2);
}

static Goal *r_numeral(Term *n, Term *unused1, Term *unused2)
{
    Term *m;
    Goal *clause1;
    Goal *clause2;

    (void)unused1;
    (void)unused2;
    m = mkvar();
    clause1 = g_unify(n, ATOM_ZERO);
    {
        Goal *g1 = g_unify(n, mkpair(ATOM_S, mkpair(m, ATOM_NIL)));
        Goal *g2 = g_delay("numeralo", r_numeral, m, NULL, NULL);

        clause2 = g_conj(g1, g2);
    }
    return g_disj(clause1, clause2);
}

static Goal *r_evalo(Term *e, Term *v, Term *unused)
{
    Term *x;
    Term *y;
    Term *a;
    Term *b;
    Goal *clause1;
    Goal *clause2;
    Goal *clause3;
    Goal *clause4;
    Goal *rest;

    (void)unused;
    x = mkvar();
    y = mkvar();
    a = mkvar();
    b = mkvar();
    clause1 = g_conj(g_delay("numeralo", r_numeral, e, NULL, NULL), g_unify(v, e));
    {
        Goal *g1 = g_unify(e, mkpair(ATOM_ADD, mkpair(x, mkpair(y, ATOM_NIL))));
        Goal *g2 = g_delay("evalo", r_evalo, x, a, NULL);
        Goal *g3 = g_delay("evalo", r_evalo, y, b, NULL);
        Goal *g4 = g_delay("addo", r_addo, a, b, v);

        clause2 = g_conj(g1, g_conj(g2, g_conj(g3, g4)));
    }
    {
        Goal *g1 = g_unify(e, mkpair(ATOM_SUB, mkpair(x, mkpair(y, ATOM_NIL))));
        Goal *g2 = g_delay("evalo", r_evalo, x, a, NULL);
        Goal *g3 = g_delay("evalo", r_evalo, y, b, NULL);
        Goal *g4 = g_delay("subo", r_subo, a, b, v);

        clause3 = g_conj(g1, g_conj(g2, g_conj(g3, g4)));
    }
    {
        Goal *g1 = g_unify(e, mkpair(ATOM_MUL, mkpair(x, mkpair(y, ATOM_NIL))));
        Goal *g2 = g_delay("evalo", r_evalo, x, a, NULL);
        Goal *g3 = g_delay("evalo", r_evalo, y, b, NULL);
        Goal *g4 = g_delay("mulo", r_mulo, a, b, v);

        clause4 = g_conj(g1, g_conj(g2, g_conj(g3, g4)));
    }
    rest = g_disj(clause3, clause4);
    rest = g_disj(clause2, rest);
    return g_disj(clause1, rest);
}

static Goal *r_fives(Term *x, Term *unused1, Term *unused2)
{
    Goal *fact;
    Goal *rec;

    (void)unused1;
    (void)unused2;
    fact = g_unify(x, mkint(5));
    rec = g_delay("fives", r_fives, x, NULL, NULL);
    return g_disj(fact, rec);
}

static Goal *r_ones(Term *x, Term *unused1, Term *unused2)
{
    Goal *fact;
    Goal *rec;

    (void)unused1;
    (void)unused2;
    fact = g_unify(x, mkint(1));
    rec = g_delay("ones", r_ones, x, NULL, NULL);
    return g_disj(fact, rec);
}

/* Clause 1 binds both halves and then fails on x = c; clause 2 succeeds.  Because the
 * substitution is persistent, clause 2 starts from the state clause 1 started from. */
static Goal *r_pair(Term *q, Term *unused1, Term *unused2)
{
    Term *x;
    Term *y;
    Goal *clause1;
    Goal *clause2;

    (void)unused1;
    (void)unused2;
    x = mkvar();
    y = mkvar();
    {
        Term *p = mkpair(x, y);
        Goal *g1 = g_unify(q, p);
        Goal *g2 = g_unify(x, mkatom("a"));
        Goal *g3 = g_unify(y, mkatom("b"));
        Goal *g4 = g_unify(x, mkatom("c"));

        clause1 = g_conj(g1, g_conj(g2, g_conj(g3, g4)));
    }
    {
        Term *p = mkpair(x, y);
        Goal *g1 = g_unify(q, p);
        Goal *g2 = g_unify(x, mkatom("a"));
        Goal *g3 = g_unify(y, mkatom("b"));

        clause2 = g_conj(g1, g_conj(g2, g3));
    }
    return g_disj(clause1, clause2);
}

static Goal *r_dotted(Term *q, Term *unused1, Term *unused2)
{
    Term *x;

    (void)unused1;
    (void)unused2;
    x = mkvar();
    return g_unify(q, mkpair(ATOM_S, x));
}

static Goal *r_nested(Term *q, Term *unused1, Term *unused2)
{
    Term *a;
    Term *b;

    (void)unused1;
    (void)unused2;
    a = mkatom("a");
    b = mkatom("b");
    return g_unify(q, mkpair(mkpair(a, mkpair(b, ATOM_NIL)), mkatom("c")));
}

static Goal *r_extra(Term *q, Term *unused1, Term *unused2)
{
    (void)unused1;
    (void)unused2;
    return g_unify(q, mkpair(ATOM_S, mkpair(mkatom("a"), mkpair(mkatom("b"), ATOM_NIL))));
}

static Goal *r_self(Term *q, Term *unused1, Term *unused2)
{
    (void)unused1;
    (void)unused2;
    return g_unify(q, q);
}

static Goal *r_two(Term *q, Term *unused1, Term *unused2)
{
    Term *x;
    Term *y;

    (void)unused1;
    (void)unused2;
    x = mkvar();
    y = mkvar();
    return g_unify(q, mkpair(x, y));
}

static Goal *r_successor(Term *q, Term *unused1, Term *unused2)
{
    Term *x;

    (void)unused1;
    (void)unused2;
    x = mkvar();
    return g_unify(q, mkpair(ATOM_S, mkpair(x, ATOM_NIL)));
}

static Goal *r_share(Term *q, Term *unused1, Term *unused2)
{
    Term *x;
    Term *y;

    (void)unused1;
    (void)unused2;
    x = mkvar();
    y = mkvar();
    return g_conj(g_unify(q, mkpair(x, y)), g_unify(x, y));
}

/* ------------------------------------------------------------------------------------------
 * The program's relations, printed by stage_relations.  The text is the documentation
 * of the C functions above, not a parsed source language.
 * ---------------------------------------------------------------------------------------- */

struct RelDesc {
    const char *head;
    const char *clauses[4];
    int nclauses;
};

static const struct RelDesc program[] = {
    { "greeting/1", { "greeting(X) :- X = \"Hello, world!\"" }, 1 },
    { "conso/3", { "conso(H, T, Out) :- Out = (H . T)" }, 1 },
    { "appendo/3", { "appendo(L, S, Out) :- L = (), Out = S",
                     "appendo(L, S, Out) :- L = (A . D), Out = (A . Res), appendo(D, S, Res)" }, 2 },
    { "membero/2", { "membero(X, L) :- L = (X . T)",
                     "membero(X, L) :- L = (H . D), membero(X, D)" }, 2 },
    { "addo/3", { "addo(A, B, C) :- A = 0, B = C",
                  "addo(A, B, C) :- A = (s A1), C = (s C1), addo(A1, B, C1)" }, 2 },
    { "mulo/3", { "mulo(A, B, C) :- A = 0, C = 0",
                  "mulo(A, B, C) :- A = (s A1), mulo(A1, B, P), addo(B, P, C)" }, 2 },
    { "subo/3", { "subo(A, B, C) :- B = 0, A = C",
                  "subo(A, B, C) :- A = (s A1), B = (s B1), subo(A1, B1, C)" }, 2 },
    { "lto/2", { "lto(A, B) :- A = 0, B = (s W)",
                 "lto(A, B) :- A = (s A1), B = (s B1), lto(A1, B1)" }, 2 },
    { "facto/2", { "facto(N, F) :- N = 0, F = 1",
                   "facto(N, F) :- N = (s N1), facto(N1, F1), mulo((s N1), F1, F)" }, 2 },
    { "sumto/2", { "sumto(N, T) :- N = 0, T = 0",
                   "sumto(N, T) :- N = (s N1), sumto(N1, T1), addo(T1, (s N1), T)" }, 2 },
    { "numeralo/1", { "numeralo(N) :- N = 0", "numeralo(N) :- N = (s M), numeralo(M)" }, 2 },
    { "evalo/2", { "evalo(E, V) :- numeralo(E), V = E",
                   "evalo(E, V) :- E = (add X Y), evalo(X, A), evalo(Y, B), addo(A, B, V)",
                   "evalo(E, V) :- E = (sub X Y), evalo(X, A), evalo(Y, B), subo(A, B, V)",
                   "evalo(E, V) :- E = (mul X Y), evalo(X, A), evalo(Y, B), mulo(A, B, V)" }, 4 },
    { "ones/1", { "ones(X) :- X = 1", "ones(X) :- ones(X)" }, 2 },
    { "fives/1", { "fives(X) :- X = 5", "fives(X) :- fives(X)" }, 2 },
    { "pair/1", { "pair(Q) :- Q = (X . Y), X = a, Y = b, X = c",
                  "pair(Q) :- Q = (X . Y), X = a, Y = b" }, 2 },
    { "share/1", { "share(Q) :- Q = (X . Y), X = Y" }, 1 },
    { "self/1", { "self(Q) :- Q = Q" }, 1 },
    { "dotted/1", { "dotted(Q) :- Q = (s . X)" }, 1 },
    { "nested/1", { "nested(Q) :- Q = ((a b) . c)" }, 1 },
    { "extra/1", { "extra(Q) :- Q = (s a b)" }, 1 },
    { "successor/1", { "successor(Q) :- Q = (s X)" }, 1 },
    { "two/1", { "two(Q) :- Q = (X . Y)" }, 1 },
};

/* ------------------------------------------------------------------------------------------
 * Queries
 * ---------------------------------------------------------------------------------------- */

#define MAX_QUERIES 12
#define MAX_ANSWERS 8

typedef struct {
    Goal *goal;
    Term *answer;
    int max;
    const char *text;
    int nanswers;
    State *states[MAX_ANSWERS];
    Term *reified[MAX_ANSWERS];
} Query;

static Query queries[MAX_QUERIES];
static int nqueries;

static Query *add_query(Goal *goal, Term *answer, int max, const char *text)
{
    Query *q = &queries[nqueries];

    nqueries++;
    q->goal = goal;
    q->answer = answer;
    q->max = max;
    q->text = text;
    q->nanswers = 0;
    return q;
}

static Term *expr2(Term *head, Term *a, Term *b)
{
    return mkpair(head, mkpair(a, mkpair(b, ATOM_NIL)));
}

static void build_hello(void)
{
    Term *q = mkvar();
    Goal *g = r_greeting(q, NULL, NULL);

    (void)add_query(g, q, 4, "greeting(Q)");
}

static void build_arithmetic(void)
{
    Term *q;
    Term *two;
    Term *three;
    Term *four;
    Term *six;
    Term *sum;
    Term *prod;
    Term *expr;
    Goal *g;

    q = mkvar();
    two = nat(2);
    three = nat(3);
    four = nat(4);
    six = nat(6);
    sum = expr2(ATOM_ADD, two, three);
    prod = expr2(ATOM_MUL, sum, four);
    expr = expr2(ATOM_SUB, prod, six);
    g = r_evalo(expr, q, NULL);
    (void)add_query(g, q, 4, "evalo((sub (mul (add 2 3) 4) 6), Q)");
}

static void build_branch(void)
{
    Term *q;
    Term *list;
    Term *three;
    Term *five;
    Goal *member;
    Goal *less;
    Goal *both;

    q = mkvar();
    three = nat(3);
    five = nat(5);
    list = mkpair(three, mkpair(five, ATOM_NIL));
    member = r_membero(q, list, NULL);
    less = r_lto(three, q, NULL);
    both = g_conj(member, less);
    (void)add_query(both, q, 4, "membero(Q, (3 5)), lto(3, Q)");
}

static void build_call(void)
{
    Term *q = mkvar();
    Term *five = nat(5);
    Goal *g = r_facto(five, q, NULL);

    (void)add_query(g, q, 4, "facto(5, Q)");
}

static void build_loop(void)
{
    Term *q = mkvar();
    Term *ten = nat(10);
    Goal *g = r_sumto(ten, q, NULL);

    (void)add_query(g, q, 4, "sumto(10, Q)");
}

static void build_interleave(void)
{
    Term *q = mkvar();
    Goal *ones;
    Goal *fives;
    Goal *both;

    ones = r_ones(q, NULL, NULL);
    fives = r_fives(q, NULL, NULL);
    both = g_disj(ones, fives);
    (void)add_query(both, q, 4, "ones(Q) ; fives(Q)");
}

static void build_search(void)
{
    static const char *letters[] = { "a", "b", "c", "d", "e", "f", "g" };
    Term *q;
    Term *r;
    Term *items;
    Term *nums;
    Term *answer;
    Goal *g;
    long i;

    /* Every split of a seven element list is an alternative, so the stream holds
     * a nested chain of appendo delays and yields eight answers. */
    items = ATOM_NIL;
    for (i = 6; i >= 0; i--)
        items = mkpair(mkatom(letters[i]), items);
    q = mkvar();
    r = mkvar();
    g = r_appendo(q, r, items);
    answer = mkpair(q, mkpair(r, ATOM_NIL));
    (void)add_query(g, answer, 8, "appendo(Q, R, (a b c d e f g))");

    /* membero has to fail on every member up to 32 before lto accepts one, so the
     * search drops a long substitution at each failed alternative. */
    nums = ATOM_NIL;
    for (i = 40; i >= 1; i--)
        nums = mkpair(nat(i), nums);
    q = mkvar();
    {
        Term *limit = nat(32);
        Goal *member = r_membero(q, nums, NULL);
        Goal *less = r_lto(limit, q, NULL);

        g = g_conj(member, less);
    }
    (void)add_query(g, q, 8, "membero(Q, (1 2 3 ... 40)), lto(32, Q)");
}

static void build_unify(void)
{
    Term *q;
    Term *letters;
    Term *given;
    Term *nil;
    Goal *g;

    q = mkvar();
    g = r_pair(q, NULL, NULL);
    (void)add_query(g, q, 4, "pair(Q)");

    q = mkvar();
    {
        Term *a = mkatom("a");
        Term *b = mkatom("b");
        Term *c = mkatom("c");
        Term *dd = mkatom("d");
        Term *ee = mkatom("e");
        Term *rest;

        nil = ATOM_NIL;
        rest = mkpair(dd, mkpair(ee, nil));
        letters = mkpair(a, mkpair(b, mkpair(c, rest)));
        given = rest;
        g = r_appendo(q, given, letters);
        (void)add_query(g, q, 4, "appendo(Q, (d e), (a b c d e))");
    }

    q = mkvar();
    g = r_share(q, NULL, NULL);
    (void)add_query(g, q, 4, "share(Q)");

    q = mkvar();
    g = r_successor(q, NULL, NULL);
    (void)add_query(g, q, 4, "successor(Q)");

    q = mkvar();
    g = r_two(q, NULL, NULL);
    (void)add_query(g, q, 4, "two(Q)");

    q = mkvar();
    g = r_self(q, NULL, NULL);
    (void)add_query(g, q, 4, "self(Q)");

    q = mkvar();
    g = r_dotted(q, NULL, NULL);
    (void)add_query(g, q, 4, "dotted(Q)");

    q = mkvar();
    g = r_nested(q, NULL, NULL);
    (void)add_query(g, q, 4, "nested(Q)");

    q = mkvar();
    g = r_extra(q, NULL, NULL);
    (void)add_query(g, q, 4, "extra(Q)");
}

/* ------------------------------------------------------------------------------------------
 * Stage 1: the program
 * ---------------------------------------------------------------------------------------- */

static int stage_relations(const char *example)
{
    size_t i;
    size_t j;

    if (strcmp(example, "hello") == 0)
        build_hello();
    else if (strcmp(example, "arithmetic") == 0)
        build_arithmetic();
    else if (strcmp(example, "branch") == 0)
        build_branch();
    else if (strcmp(example, "call") == 0)
        build_call();
    else if (strcmp(example, "loop") == 0)
        build_loop();
    else if (strcmp(example, "interleave") == 0)
        build_interleave();
    else if (strcmp(example, "search") == 0)
        build_search();
    else if (strcmp(example, "unify") == 0)
        build_unify();
    else
        return 0;

    fprintf(stderr, "== stage_relations: the program ==\n");
    for (i = 0; i < sizeof program / sizeof program[0]; i++) {
        const struct RelDesc *r = &program[i];

        fprintf(stderr, "relation %s\n", r->head);
        for (j = 0; j < (size_t)r->nclauses; j++)
            fprintf(stderr, "  clause %d: %s\n", (int)j + 1, r->clauses[j]);
    }
    fprintf(stderr, "queries for %s:\n", example);
    for (i = 0; i < (size_t)nqueries; i++)
        fprintf(stderr, "  query %d: %s [up to %d answers]\n", (int)i + 1, queries[i].text,
                queries[i].max);
    fprintf(stderr, "initial state: the empty substitution S0 and mzero\n");
    return 1;
}

/* ------------------------------------------------------------------------------------------
 * Stage 2: unification, the walk, and a failure
 * ---------------------------------------------------------------------------------------- */

static void print_subst_full(Subst *s)
{
    char buf[TRACE_LEN];
    char *p = buf;
    char *end = buf + sizeof buf;
    Subst *b;

    if (s == NULL) {
        fprintf(stderr, "  S0 {} (empty)\n");
        return;
    }
    fmt_subst(&p, end, s);
    fprintf(stderr, "  %s\n", buf);
    for (b = s; b != NULL; b = b->next) {
        fprintf(stderr, "    binding: v%d = ", b->var);
        p = buf;
        end = buf + sizeof buf;
        fmt_term(&p, end, b->val, 6);
        fprintf(stderr, "%s\n", buf);
    }
}

static void stage_unify(void)
{
    Term *a = mkatom("a");
    Term *b = mkatom("b");
    Term *c = mkatom("c");
    Term *list;
    Term *tail;
    Term *x;
    Term *y;
    URes r;
    Term *w;
    char buf[TRACE_LEN];
    char *p;
    char *end;

    fprintf(stderr, "== stage_unify: walk, binding, failure ==\n");
    fprintf(stderr, "the empty substitution:\n");
    print_subst_full(NULL);

    /* (a b c) as three cons cells. */
    list = mkpair(a, mkpair(b, mkpair(c, ATOM_NIL)));
    x = mkvar();
    fprintf(stderr, "unify v%ld with (a b c):\n", x->num);
    r = unify(NULL, x, list);
    print_subst_full(r.s);
    w = walk(r.s, x);
    p = buf;
    end = buf + sizeof buf;
    fmt_term(&p, end, w, 6);
    fprintf(stderr, "  walk v%ld in S%d gives %s\n", x->num, r.s->id, buf);

    y = mkvar();
    tail = mkpair(a, y);
    fprintf(stderr, "unify (a . v%ld) with (a . b):\n", y->num);
    r = unify(r.s, tail, mkpair(a, b));
    print_subst_full(r.s);
    fprintf(stderr, "unify v%ld with c in S%d:\n", y->num, r.s->id);
    {
        URes failed = unify(r.s, y, c);

        (void)failed;
        fprintf(stderr, "  result: failed; the substitution is still S%d\n", r.s->id);
    }
    fprintf(stderr, "unify 5 with 5:\n");
    r = unify(r.s, mkint(5), mkint(5));
    fprintf(stderr, "  result: succeeded; no binding is added, the substitution is S%d\n",
            r.s->id);
    fprintf(stderr, "unify 5 with 6:\n");
    r = unify(r.s, mkint(5), mkint(6));
    fprintf(stderr, "  result: failed; the substitution is still S%d\n", r.s->id);
    fprintf(stderr, "unify 5 with the atom a:\n");
    r = unify(r.s, mkint(5), a);
    fprintf(stderr, "  result: failed; the substitution is still S%d\n", r.s->id);
}

/* ------------------------------------------------------------------------------------------
 * Stage 3: run the queries and print the forced stream
 * ---------------------------------------------------------------------------------------- */

static State *run_query(Query *q)
{
    State *start = pool_take(states, &states_used, MAX_STATES, sizeof states[0], "state");
    Stream *s;

    start->id = ++state_ids;
    start->subst = NULL;
    s = apply_goal(q->goal, start);
    while (q->nanswers < q->max) {
        Stream *front = force(s);

        if (front->kind == SK_EMPTY)
            break;
        q->states[q->nanswers] = front->state;
        q->nanswers++;
        c_answers++;
        {
            char buf[TRACE_LEN];
            char *p = buf;
            char *end = buf + sizeof buf;

            fmt_state(&p, end, front->state);
            tracef("yield %s from #%d", buf, front->id);
        }
        s = front->rest;
    }
    return start;
}

static void run_all_queries(void)
{
    int i;

    for (i = 0; i < nqueries; i++)
        (void)run_query(&queries[i]);
}

static void stage_stream(void)
{
    int i;

    fprintf(stderr, "== stage_stream: the fair stream, forced ==\n");
    for (i = 0; i < trace_n; i++)
        fprintf(stderr, "  %s\n", trace_text[i]);
    if (trace_capped)
        fprintf(stderr, "  (trace capped at %d events)\n", TRACE_MAX);
}

/* ------------------------------------------------------------------------------------------
 * Stage 4: reification
 * ---------------------------------------------------------------------------------------- */

static Term *walk_star(Subst *s, Term *t)
{
    Term *v = walk(s, t);

    if (v->kind == TK_PAIR) {
        Term *car = walk_star(s, v->car);
        Term *cdr = walk_star(s, v->cdr);
        return mkpair(car, cdr);
    }
    return v;
}

static Term *names[64];
static int name_vars[64];
static int name_count;
static char name_text[512][16];
static int name_text_used;

static int name_index(long var)
{
    int i;

    for (i = 0; i < name_count; i++)
        if (name_vars[i] == (int)var)
            return i;
    return -1;
}

static Term *reify_name(long var)
{
    int idx = name_index(var);
    const char *text;
    char tmp[16];

    if (idx >= 0)
        return names[idx];
    (void)snprintf(tmp, sizeof tmp, "_.%d", name_count);
    text = name_text[name_text_used];
    name_text_used++;
    (void)snprintf((char *)text, sizeof name_text[0], "%s", tmp);
    names[name_count] = mkatom(text);
    name_vars[name_count] = (int)var;
    name_count++;
    return names[name_count - 1];
}

static Term *reify_walk(Term *t)
{
    if (t->kind == TK_VAR)
        return reify_name(t->num);
    if (t->kind == TK_PAIR) {
        Term *car = reify_walk(t->car);
        Term *cdr = reify_walk(t->cdr);
        return mkpair(car, cdr);
    }
    return t;
}

static Term *reify(Subst *s, Term *t)
{
    Term *v;

    name_count = 0;
    v = walk_star(s, t);
    return reify_walk(v);
}

static void print_answer(Term *t)
{
    long n;

    if (numeral_value(t, &n))
        printf("%ld\n", n);
    else {
        char buf[1024];
        char *p = buf;
        char *end = buf + sizeof buf;

        fmt_term(&p, end, t, 40);
        printf("%s\n", buf);
    }
}

static void stage_reify(void)
{
    int i;
    int j;

    fprintf(stderr, "== stage_reify: each answer as a term ==\n");
    for (i = 0; i < nqueries; i++) {
        Query *q = &queries[i];

        fprintf(stderr, "query %d: %s\n", i + 1, q->text);
        for (j = 0; j < q->nanswers; j++) {
            char buf[TRACE_LEN];
            char *p = buf;
            char *end = buf + sizeof buf;
            long n;

            fmt_state(&p, end, q->states[j]);
            fprintf(stderr, "  answer %d: %s\n", j + 1, buf);
            q->reified[j] = reify(q->states[j]->subst, q->answer);
            if (numeral_value(q->reified[j], &n))
                fprintf(stderr, "    reified: %ld\n", n);
            else {
                fprintf(stderr, "    reified: ");
                p = buf;
                end = buf + sizeof buf;
                fmt_term(&p, end, q->reified[j], 30);
                fprintf(stderr, "%s\n", buf);
            }
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * Stage 5: the output and the counters
 * ---------------------------------------------------------------------------------------- */

static void stage_run(long base_unify, long base_walk, long base_bind, long base_made,
                      long base_forced, long base_answers)
{
    int i;
    int j;

    for (i = 0; i < nqueries; i++)
        for (j = 0; j < queries[i].nanswers; j++)
            print_answer(queries[i].reified[j]);

    fprintf(stderr, "== stage_run: counters ==\n");
    fprintf(stderr, "  answers: %ld\n", c_answers - base_answers);
    fprintf(stderr, "  unifications: %ld\n", c_unify - base_unify);
    fprintf(stderr, "  walk steps: %ld\n", c_walk - base_walk);
    fprintf(stderr, "  bindings added: %ld\n", c_bind - base_bind);
    fprintf(stderr, "  suspensions made: %ld\n", c_made - base_made);
    fprintf(stderr, "  suspensions forced: %ld\n", c_forced - base_forced);
    fprintf(stderr, "  stream nodes: %d\n", stream_ids);
    fprintf(stderr, "  trace events: %d%s\n", trace_n, trace_capped ? " (capped)" : "");
}

/* ------------------------------------------------------------------------------------------
 * main
 * ---------------------------------------------------------------------------------------- */

int main(int argc, char **argv)
{
    long base_unify;
    long base_walk;
    long base_bind;
    long base_made;
    long base_forced;
    long base_answers;

    if (argc < 2) {
        fprintf(stderr, "usage: kanren <example>\n");
        return 2;
    }
    init_atoms();
    if (!stage_relations(argv[1])) {
        fprintf(stderr, "kanren: unknown example: %s\n", argv[1]);
        return 2;
    }
    stage_unify();

    base_unify = c_unify;
    base_walk = c_walk;
    base_bind = c_bind;
    base_made = c_made;
    base_forced = c_forced;
    base_answers = c_answers;

    run_all_queries();
    stage_stream();
    stage_reify();
    stage_run(base_unify, base_walk, base_bind, base_made, base_forced, base_answers);
    return 0;
}
