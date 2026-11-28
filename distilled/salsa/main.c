/*
 * salsa: the incremental query system that rustc uses, cut down to a graph of memoized queries.
 *
 * A compiler asks questions such as "the type of this item" or "the parsed text of this module".
 * Salsa memoizes each answer under (query, key) and, while the body runs, records every query it
 * reads, in read order. The dependency graph is therefore an output of the execution, not something
 * written down in advance: a body that takes the false arm of an `if` never reads what the true arm
 * would have read.
 *
 * The database tracks one revision. Setting an input field bumps it and stamps that field with the
 * new revision; nothing else is invalidated eagerly, and every old memo keeps the revision in which
 * it was last verified. On the next demand a memo is checked against its previous verification
 * revision by asking each recorded dependency, in order, `maybe_changed_after`:
 *
 *   - an input answers from its field stamp;
 *   - a derived query is verified first if it was not verified in this revision, and then answers
 *     by comparing its changed-at revision, so a subtree that has already been verified costs one
 *     comparison.
 *
 * If every dependency is unchanged, the memo is marked verified and the body is not run (green).
 * If one changed, the body runs again with fresh dependency capture (red). When the new value
 * equals the old one the memo is backdated to its old changed-at revision, and the change stops
 * there (this is salsa's backdating, and it is what keeps a comment edit from invalidating the
 * type check).
 *
 * Not here: the procedural macros, Rust, cycles and fixpoint iteration, durability, tracked
 * structs and interning, accumulators, parallelism and cancellation, LRU eviction and persistence.
 * Each example is a query graph built in C, with bodies as expression trees, next to the Lua
 * program that prints the same result.
 *
 * Usage: ./a.out <example> [code.bin]
 *   Prints the program's output on stdout and the database after each stage on stderr. Nothing is
 *   compiled, so the code.bin argument is ignored.
 *
 * Stages:
 *   stage_queries    the input fields with their values, the derived queries and their bodies,
 *                    the dependencies each body would read, and the world revision
 *   stage_compute    demand the output: evaluate each query on first use, capture its dynamic
 *                    dependencies in read order, memoize the value, print the memo table and edges
 *   stage_edit       set one input, bump the revision, stamp the field, list the stale memos
 *   stage_recompute  demand the output again: verify dependencies in order with maybe_changed_after,
 *                    reuse a memo whose dependencies are all unchanged, re-run a body that is forced,
 *                    backdate an equal value, and print every query as verified or recomputed
 *   stage_run        print the output and the counters
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_QUERIES 16
#define MAX_KEYS 16
#define MAX_DEPS 8
#define MAX_EXPRS 256
#define MAX_READS 16
#define TEXT_LEN 64

/* ---------------------------------------------------------------------------------------- */
/* Values and query bodies                                                                  */
/* ---------------------------------------------------------------------------------------- */

enum { V_INT, V_STR };

typedef struct {
    int tag;
    long num;
    char text[TEXT_LEN];
} Value;

/* A body is an expression tree. The only effectful node is E_READ, which demands another query. */
enum { E_CONST, E_KEY, E_READ, E_ADD, E_SUB, E_MUL, E_LT, E_IF, E_CONCAT };

typedef struct Expr Expr;
struct Expr {
    int op;
    Value value;         /* E_CONST */
    int query;           /* E_READ */
    const char *arg;     /* E_KEY: the name of the enclosing query's key */
    Expr *key;           /* E_READ: key expression, NULL means key 0 */
    Expr *a;             /* both operands, or the condition */
    Expr *b;
    Expr *c;             /* E_IF: the else arm */
};

/* ---------------------------------------------------------------------------------------- */
/* The database                                                                             */
/* ---------------------------------------------------------------------------------------- */

enum { Q_INPUT, Q_DERIVED };

typedef struct {
    int kind;
    const char *name;
    const char *arg;     /* a keyed query's argument name, NULL when keyless */
    Expr *body;          /* derived queries */
    Value value;         /* input queries */
    int changed_at;      /* input queries: the revision of the last write */
} QueryDef;

typedef struct {
    int q;
    long key;
} Dep;

typedef struct {
    int filled;
    Value value;
    int ndeps;
    Dep deps[MAX_DEPS];
    int verified_at;
    int changed_at;
} Memo;

static QueryDef defs[MAX_QUERIES];
static int ndefs;
static Memo memos[MAX_QUERIES][MAX_KEYS];

static Expr exprs[MAX_EXPRS];
static int nexprs;

static int current_revision = 1;
static int root_query;
static int edit_target;
static const char *example_name;

static Memo *active;      /* the memo whose body is running, NULL outside a body */
static int exec_depth;    /* the dump depth of the running body */

static long n_computed;
static long n_recomputed;
static long n_verified;
static long n_red;
static long n_backdated;
static long n_edges_checked;
static long n_edges_recorded;

/* ---------------------------------------------------------------------------------------- */
/* Small helpers                                                                            */
/* ---------------------------------------------------------------------------------------- */

static Value v_int(long n)
{
    Value v;
    v.tag = V_INT;
    v.num = n;
    v.text[0] = '\0';
    return v;
}

static Value v_str(const char *s)
{
    Value v;
    v.tag = V_STR;
    v.num = 0;
    snprintf(v.text, sizeof v.text, "%s", s);
    return v;
}

/* The examples keep every concatenation well inside TEXT_LEN, so this copies without a bound
 * check: the strings are fixed in this file, and a longer one would be a bug in the example. */
static Value v_concat(Value a, Value b)
{
    Value v;
    size_t la = strlen(a.text);
    size_t lb = strlen(b.text);
    v.tag = V_STR;
    v.num = 0;
    memcpy(v.text, a.text, la);
    memcpy(v.text + la, b.text, lb + 1);
    return v;
}

static int value_equal(Value a, Value b)
{
    if (a.tag == V_INT) return a.num == b.num;
    return strcmp(a.text, b.text) == 0;
}

static void fmt_value(char *out, size_t cap, Value v)
{
    if (v.tag == V_INT) snprintf(out, cap, "%ld", v.num);
    else snprintf(out, cap, "\"%s\"", v.text);
}

static void fmt_query(char *out, size_t cap, int q, long key)
{
    if (defs[q].kind == Q_INPUT) snprintf(out, cap, "%s", defs[q].name);
    else if (defs[q].arg == NULL) snprintf(out, cap, "%s()", defs[q].name);
    else snprintf(out, cap, "%s(%ld)", defs[q].name, key);
}

static void fmt_deps(char *out, size_t cap, const Memo *m)
{
    size_t len = 0;
    int i;

    out[0] = '\0';
    if (m->ndeps == 0) {
        snprintf(out, cap, "(none)");
        return;
    }
    for (i = 0; i < m->ndeps; i++) {
        char name[64];
        int written;
        fmt_query(name, sizeof name, m->deps[i].q, m->deps[i].key);
        if (i > 0) {
            out[len] = ',';
            out[len + 1] = ' ';
            len += 2;
            out[len] = '\0';
        }
        written = snprintf(out + len, cap - len, "%s", name);
        len += (size_t)written;
    }
}

static void indent(int depth)
{
    int i;
    for (i = 0; i < depth; i++) fputs("  ", stderr);
}

/* ---------------------------------------------------------------------------------------- */
/* Building expressions and queries                                                         */
/* ---------------------------------------------------------------------------------------- */

static Expr *new_expr(int op)
{
    Expr *e = &exprs[nexprs];
    nexprs++;
    memset(e, 0, sizeof *e);
    e->op = op;
    return e;
}

static Expr *e_int(long n)
{
    Expr *e = new_expr(E_CONST);
    e->value = v_int(n);
    return e;
}

static Expr *e_str(const char *s)
{
    Expr *e = new_expr(E_CONST);
    e->value = v_str(s);
    return e;
}

static Expr *e_key(const char *arg)
{
    Expr *e = new_expr(E_KEY);
    e->arg = arg;
    return e;
}

static Expr *e_read(int q)
{
    Expr *e = new_expr(E_READ);
    e->query = q;
    return e;
}

static Expr *e_read_key(int q, Expr *key)
{
    Expr *e = new_expr(E_READ);
    e->query = q;
    e->key = key;
    return e;
}

static Expr *e_bin(int op, Expr *a, Expr *b)
{
    Expr *e = new_expr(op);
    e->a = a;
    e->b = b;
    return e;
}

static Expr *e_if(Expr *cond, Expr *then_arm, Expr *else_arm)
{
    Expr *e = new_expr(E_IF);
    e->a = cond;
    e->b = then_arm;
    e->c = else_arm;
    return e;
}

static int add_input(const char *name, Value value)
{
    int q = ndefs;
    defs[q].kind = Q_INPUT;
    defs[q].name = name;
    defs[q].arg = NULL;
    defs[q].body = NULL;
    defs[q].value = value;
    defs[q].changed_at = current_revision;
    ndefs++;
    return q;
}

static int add_derived(const char *name, const char *arg, Expr *body)
{
    int q = ndefs;
    defs[q].kind = Q_DERIVED;
    defs[q].name = name;
    defs[q].arg = arg;
    defs[q].body = body;
    defs[q].value = v_int(0);
    defs[q].changed_at = 0;
    ndefs++;
    return q;
}

/* ---------------------------------------------------------------------------------------- */
/* Printing an expression                                                                   */
/* ---------------------------------------------------------------------------------------- */

static const char *binary_op(int op)
{
    if (op == E_ADD) return " + ";
    if (op == E_SUB) return " - ";
    if (op == E_MUL) return " * ";
    if (op == E_LT) return " < ";
    return " ++ ";
}

static int binary_prec(int op)
{
    if (op == E_MUL) return 3;
    if (op == E_ADD) return 2;
    if (op == E_SUB) return 2;
    if (op == E_LT) return 1;
    return 0;
}

static void print_expr(FILE *out, const Expr *e, int min_prec)
{
    if (e->op == E_KEY) {
        fputs(e->arg, out);
        return;
    }
    if (e->op == E_CONST) {
        char buf[96];
        fmt_value(buf, sizeof buf, e->value);
        fputs(buf, out);
        return;
    }
    if (e->op == E_READ) {
        fputs(defs[e->query].name, out);
        if (defs[e->query].kind == Q_DERIVED) {
            fputc('(', out);
            if (e->key != NULL) print_expr(out, e->key, 0);
            fputc(')', out);
        }
        return;
    }
    if (e->op == E_IF) {
        fputs("if ", out);
        print_expr(out, e->a, 0);
        fputs(" { ", out);
        print_expr(out, e->b, 0);
        fputs(" } else { ", out);
        print_expr(out, e->c, 0);
        fputs(" }", out);
        return;
    }
    {
        int prec = binary_prec(e->op);
        int wrap = prec < min_prec;
        if (wrap) fputc('(', out);
        print_expr(out, e->a, prec);
        fputs(binary_op(e->op), out);
        print_expr(out, e->b, prec + 1);
        if (wrap) fputc(')', out);
    }
}

static void collect_reads(const Expr *e, const Expr *list[], int *n)
{
    if (e->op == E_READ) {
        list[*n] = e;
        *n = *n + 1;
        return;
    }
    if (e->op == E_CONST || e->op == E_KEY) return;
    if (e->op == E_IF) {
        collect_reads(e->a, list, n);
        collect_reads(e->b, list, n);
        collect_reads(e->c, list, n);
        return;
    }
    collect_reads(e->a, list, n);
    collect_reads(e->b, list, n);
}

/* ---------------------------------------------------------------------------------------- */
/* Evaluating a body, capturing dependencies                                                */
/* ---------------------------------------------------------------------------------------- */

static Value eval(const Expr *e, long key);
static Value query_get(int q, long key, int depth);
static void execute(int q, long key, int forced, int depth);
static void maybe_verify(int q, long key, int depth);
static int maybe_changed_after(int q, long key, int rev, int depth);

static void dep_add(Memo *m, int q, long key)
{
    int i;
    for (i = 0; i < m->ndeps; i++) {
        /* Both halves of the identity are compared, without short-circuiting: a read of the same
         * query with another key is a different dependency. */
        int same = (m->deps[i].q == q) & (m->deps[i].key == key);
        if (same) return;
    }
    m->deps[m->ndeps].q = q;
    m->deps[m->ndeps].key = key;
    m->ndeps = m->ndeps + 1;
    n_edges_recorded++;
}

static Value eval_binary(const Expr *e, long key)
{
    Value a = eval(e->a, key);
    Value b = eval(e->b, key);
    if (e->op == E_ADD) return v_int(a.num + b.num);
    if (e->op == E_SUB) return v_int(a.num - b.num);
    return v_int(a.num * b.num);
}

static Value eval(const Expr *e, long key)
{
    if (e->op == E_CONST) return e->value;
    if (e->op == E_KEY) return v_int(key);
    if (e->op == E_READ) {
        long read_key = 0;
        if (e->key != NULL) {
            Value kv = eval(e->key, key);
            read_key = kv.num;
        }
        return query_get(e->query, read_key, exec_depth + 1);
    }
    if (e->op == E_IF) {
        Value cond = eval(e->a, key);
        if (cond.num != 0) return eval(e->b, key);
        return eval(e->c, key);
    }
    if (e->op == E_LT) {
        Value a = eval(e->a, key);
        Value b = eval(e->b, key);
        return v_int(a.num < b.num);
    }
    if (e->op == E_CONCAT) {
        Value a = eval(e->a, key);
        Value b = eval(e->b, key);
        return v_concat(a, b);
    }
    return eval_binary(e, key);
}

/* ---------------------------------------------------------------------------------------- */
/* The memo table and the demand-driven algorithm                                           */
/* ---------------------------------------------------------------------------------------- */

static Value query_get(int q, long key, int depth)
{
    char name[64];

    if (defs[q].kind == Q_INPUT) {
        /* Only eval reads an input, and eval runs inside a body, so active is non-NULL here. */
        char value_buf[96];
        fmt_query(name, sizeof name, q, key);
        fmt_value(value_buf, sizeof value_buf, defs[q].value);
        indent(depth);
        fprintf(stderr, "read %s = %s\n", name, value_buf);
        dep_add(active, q, key);
        return defs[q].value;
    }
    {
        Memo *m = &memos[q][key];
        if (active != NULL) {
            fmt_query(name, sizeof name, q, key);
            indent(depth);
            fprintf(stderr, "read %s\n", name);
        }
        if (!m->filled) {
            execute(q, key, -1, depth);
        } else if (m->verified_at != current_revision) {
            maybe_verify(q, key, depth);
        }
        if (active != NULL) dep_add(active, q, key);
        return m->value;
    }
}

static void execute(int q, long key, int forced, int depth)
{
    Memo *m = &memos[q][key];
    Memo *saved_active = active;
    int saved_depth = exec_depth;
    int first = !m->filled;
    int backdated = 0;
    Value new_value;
    char name[64];
    char value_buf[96];
    char deps_buf[256];

    fmt_query(name, sizeof name, q, key);
    indent(depth);
    if (forced < 0) {
        fprintf(stderr, "execute %s at revision %d\n", name, current_revision);
    } else {
        char forced_name[64];
        fmt_query(forced_name, sizeof forced_name, m->deps[forced].q, m->deps[forced].key);
        fprintf(stderr, "execute %s at revision %d, forced by %s\n", name, current_revision, forced_name);
    }
    m->filled = 1;
    m->ndeps = 0;
    active = m;
    exec_depth = depth;
    new_value = eval(defs[q].body, key);
    active = saved_active;
    exec_depth = saved_depth;

    if (first) {
        m->changed_at = current_revision;
        n_computed++;
    } else {
        n_recomputed++;
        if (value_equal(new_value, m->value)) {
            backdated = 1;
            n_backdated++;
        } else {
            m->changed_at = current_revision;
            n_red++;
        }
    }
    m->value = new_value;
    m->verified_at = current_revision;

    fmt_value(value_buf, sizeof value_buf, m->value);
    fmt_deps(deps_buf, sizeof deps_buf, m);
    indent(depth);
    if (first) {
        fprintf(stderr, "memo %s = %s, deps: %s (changed at rev %d)\n", name, value_buf, deps_buf, m->changed_at);
    } else if (backdated) {
        fprintf(stderr, "memo %s = %s, deps: %s (same value, backdated to rev %d, green)\n", name, value_buf, deps_buf, m->changed_at);
    } else {
        fprintf(stderr, "memo %s = %s, deps: %s (red, changed at rev %d)\n", name, value_buf, deps_buf, m->changed_at);
    }
}

static void maybe_verify(int q, long key, int depth)
{
    Memo *m = &memos[q][key];
    char name[64];
    int forced = -1;
    int i;

    /* The hot path: already verified in this revision, answer from changed_at alone. */
    if (m->verified_at == current_revision) return;

    fmt_query(name, sizeof name, q, key);
    indent(depth);
    fprintf(stderr, "verify %s after rev %d\n", name, m->verified_at);
    for (i = 0; i < m->ndeps; i++) {
        if (maybe_changed_after(m->deps[i].q, m->deps[i].key, m->verified_at, depth + 1)) {
            forced = i;
            break;
        }
    }
    if (forced < 0) {
        m->verified_at = current_revision;
        n_verified++;
        indent(depth);
        fprintf(stderr, "memo %s: verified green, body not run\n", name);
    } else {
        execute(q, key, forced, depth);
    }
}

static int maybe_changed_after(int q, long key, int rev, int depth)
{
    char name[64];
    int changed;

    fmt_query(name, sizeof name, q, key);
    n_edges_checked++;
    if (defs[q].kind == Q_INPUT) {
        changed = defs[q].changed_at > rev;
        indent(depth);
        if (changed) {
            fprintf(stderr, "check %s: maybe_changed_after(rev %d) -> changed (input changed at rev %d)\n", name, rev, defs[q].changed_at);
        } else {
            fprintf(stderr, "check %s: maybe_changed_after(rev %d) -> unchanged (input changed at rev %d)\n", name, rev, defs[q].changed_at);
        }
        return changed;
    }
    {
        Memo *m = &memos[q][key];
        indent(depth);
        fprintf(stderr, "check %s: maybe_changed_after(rev %d)\n", name, rev);
        maybe_verify(q, key, depth + 1);
        changed = m->changed_at > rev;
        indent(depth);
        if (changed) {
            fprintf(stderr, "-> changed (changed at rev %d)\n", m->changed_at);
        } else {
            fprintf(stderr, "-> unchanged (changed at rev %d)\n", m->changed_at);
        }
        return changed;
    }
}

/* ---------------------------------------------------------------------------------------- */
/* Stage 1: the query database                                                              */
/* ---------------------------------------------------------------------------------------- */

static void stage_queries(void)
{
    int q;
    int inputs = 0;
    int derived = 0;

    fprintf(stderr, "== stage_queries: the query database of %s ==\n", example_name);
    fprintf(stderr, "world revision %d\n", current_revision);
    for (q = 0; q < ndefs; q++) {
        if (defs[q].kind == Q_INPUT) inputs++;
        else derived++;
    }
    fprintf(stderr, "input queries (%d)\n", inputs);
    for (q = 0; q < ndefs; q++) {
        if (defs[q].kind == Q_INPUT) {
            char value_buf[96];
            const char *type_name;
            if (defs[q].value.tag == V_INT) type_name = "Int";
            else type_name = "Str";
            fmt_value(value_buf, sizeof value_buf, defs[q].value);
            fprintf(stderr, "  %s: %s = %s (changed at rev %d)\n", defs[q].name, type_name, value_buf, defs[q].changed_at);
        }
    }
    fprintf(stderr, "derived queries (%d)\n", derived);
    for (q = 0; q < ndefs; q++) {
        if (defs[q].kind == Q_DERIVED) {
            const Expr *reads[MAX_READS];
            int nreads = 0;
            int i;
            fputs("  ", stderr);
            fputs(defs[q].name, stderr);
            if (defs[q].arg != NULL) {
                fputc('(', stderr);
                fputs(defs[q].arg, stderr);
                fputc(')', stderr);
            } else {
                fputs("()", stderr);
            }
            fputs(" = ", stderr);
            print_expr(stderr, defs[q].body, 0);
            fputc('\n', stderr);
            collect_reads(defs[q].body, reads, &nreads);
            fputs("    would read:", stderr);
            for (i = 0; i < nreads; i++) {
                if (i > 0) fputs(",", stderr);
                fputc(' ', stderr);
                print_expr(stderr, reads[i], 0);
            }
            fputc('\n', stderr);
        }
    }
    {
        char name[64];
        fmt_query(name, sizeof name, root_query, 0);
        fprintf(stderr, "output query: %s\n", name);
    }
    fprintf(stderr, "memo table is empty at revision %d\n", current_revision);
}

/* ---------------------------------------------------------------------------------------- */
/* Stage 2: demand the output and capture the dependencies                                  */
/* ---------------------------------------------------------------------------------------- */

static void print_table(const char *title, int colors)
{
    int q;
    long k;
    int count = 0;

    for (q = 0; q < ndefs; q++) {
        if (defs[q].kind == Q_INPUT) {
            count++;
            continue;
        }
        for (k = 0; k < MAX_KEYS; k++) {
            if (memos[q][k].filled) count++;
        }
    }
    fprintf(stderr, "%s at revision %d (%d entries)\n", title, current_revision, count);
    for (q = 0; q < ndefs; q++) {
        if (defs[q].kind == Q_INPUT) {
            char value_buf[96];
            fmt_value(value_buf, sizeof value_buf, defs[q].value);
            fprintf(stderr, "  %s (input) = %s, changed at rev %d\n", defs[q].name, value_buf, defs[q].changed_at);
            continue;
        }
        for (k = 0; k < MAX_KEYS; k++) {
            Memo *m = &memos[q][k];
            char name[64];
            char value_buf[96];
            char deps_buf[256];
            const char *color;
            if (!m->filled) continue;
            fmt_query(name, sizeof name, q, k);
            fmt_value(value_buf, sizeof value_buf, m->value);
            fmt_deps(deps_buf, sizeof deps_buf, m);
            if (m->changed_at == current_revision) color = "red";
            else color = "green";
            if (colors) {
                fprintf(stderr, "  %s = %s, changed at rev %d, verified at rev %d, deps: %s (%s)\n", name, value_buf, m->changed_at, m->verified_at, deps_buf, color);
            } else {
                fprintf(stderr, "  %s = %s, changed at rev %d, verified at rev %d, deps: %s\n", name, value_buf, m->changed_at, m->verified_at, deps_buf);
            }
        }
    }
}

static void stage_compute(void)
{
    char name[64];
    Value ignored;
    int q;

    fprintf(stderr, "== stage_compute: demand the output at revision %d ==\n", current_revision);
    fmt_query(name, sizeof name, root_query, 0);
    fprintf(stderr, "demand %s\n", name);
    ignored = query_get(root_query, 0, 0);
    (void)ignored;
    print_table("memo table", 0);
    fprintf(stderr, "read edges (%ld)\n", n_edges_recorded);
    for (q = 0; q < ndefs; q++) {
        long k;
        if (defs[q].kind == Q_INPUT) continue;
        for (k = 0; k < MAX_KEYS; k++) {
            Memo *m = &memos[q][k];
            int i;
            if (!m->filled) continue;
            for (i = 0; i < m->ndeps; i++) {
                char from[64];
                char to[64];
                fmt_query(from, sizeof from, q, k);
                fmt_query(to, sizeof to, m->deps[i].q, m->deps[i].key);
                fprintf(stderr, "  %s -> %s\n", from, to);
            }
        }
    }
    fprintf(stderr, "computed %ld queries, recorded %ld read edges\n", n_computed, n_edges_recorded);
}

/* ---------------------------------------------------------------------------------------- */
/* Stage 3: the edit                                                                        */
/* ---------------------------------------------------------------------------------------- */

static void stage_edit(Value new_value)
{
    Value old_value = defs[edit_target].value;
    char old_buf[96];
    char new_buf[96];
    char name[64];
    int q;
    long k;

    fmt_value(old_buf, sizeof old_buf, old_value);
    fmt_value(new_buf, sizeof new_buf, new_value);
    fmt_query(name, sizeof name, edit_target, 0);
    fprintf(stderr, "== stage_edit: set %s from %s to %s ==\n", name, old_buf, new_buf);
    current_revision++;
    defs[edit_target].value = new_value;
    defs[edit_target].changed_at = current_revision;
    fprintf(stderr, "world revision %d\n", current_revision);
    if (value_equal(old_value, new_value)) {
        fprintf(stderr, "input %s changed at rev %d (the setter records a write even when the value is equal)\n", name, current_revision);
    } else {
        fprintf(stderr, "input %s changed at rev %d\n", name, current_revision);
    }
    fprintf(stderr, "memos verified before this revision\n");
    for (q = 0; q < ndefs; q++) {
        if (defs[q].kind == Q_INPUT) continue;
        for (k = 0; k < MAX_KEYS; k++) {
            Memo *m = &memos[q][k];
            char qname[64];
            if (!m->filled) continue;
            fmt_query(qname, sizeof qname, q, k);
            fprintf(stderr, "  %s verified at rev %d\n", qname, m->verified_at);
        }
    }
}

/* ---------------------------------------------------------------------------------------- */
/* Stage 4: verify or recompute                                                             */
/* ---------------------------------------------------------------------------------------- */

static void stage_recompute(void)
{
    char name[64];
    Value ignored;
    long edges_before = n_edges_recorded;

    fprintf(stderr, "== stage_recompute: demand the output at revision %d ==\n", current_revision);
    fmt_query(name, sizeof name, root_query, 0);
    fprintf(stderr, "demand %s\n", name);
    ignored = query_get(root_query, 0, 0);
    (void)ignored;
    print_table("memo table", 1);
    fprintf(stderr, "read edges recorded during recomputation: %ld\n", n_edges_recorded - edges_before);
    fprintf(stderr, "verified green: %ld, recomputed: %ld (%ld red, %ld backdated), edges checked: %ld\n", n_verified, n_recomputed, n_red, n_backdated, n_edges_checked);
}

/* ---------------------------------------------------------------------------------------- */
/* Stage 5: the output and the counters                                                    */
/* ---------------------------------------------------------------------------------------- */

static void print_output(Value v)
{
    if (v.tag == V_INT) printf("%ld\n", v.num);
    else printf("%s\n", v.text);
}

static void stage_run(void)
{
    Memo *m = &memos[root_query][0];
    char name[64];
    char value_buf[96];

    fmt_query(name, sizeof name, root_query, 0);
    fmt_value(value_buf, sizeof value_buf, m->value);
    print_output(m->value);
    fprintf(stderr, "== stage_run: output and counters ==\n");
    fprintf(stderr, "output %s = %s\n", name, value_buf);
    fprintf(stderr, "queries computed: %ld\n", n_computed);
    fprintf(stderr, "queries verified green (body not run): %ld\n", n_verified);
    fprintf(stderr, "queries recomputed: %ld (%ld red, %ld backdated)\n", n_recomputed, n_red, n_backdated);
    fprintf(stderr, "dependency edges checked: %ld\n", n_edges_checked);
    fprintf(stderr, "read edges recorded: %ld\n", n_edges_recorded);
}

/* ---------------------------------------------------------------------------------------- */
/* The examples                                                                             */
/* ---------------------------------------------------------------------------------------- */

static void build_hello(void)
{
    int salutation = add_input("salutation", v_str("Hello"));
    int name = add_input("name", v_str("world"));
    int punctuation = add_input("punctuation", v_str("!"));
    int hello = ndefs;
    Expr *s = e_read(salutation);
    Expr *sep = e_str(", ");
    Expr *c1 = e_bin(E_CONCAT, s, sep);
    Expr *n = e_read(name);
    Expr *c2 = e_bin(E_CONCAT, c1, n);
    Expr *p = e_read(punctuation);
    Expr *body = e_bin(E_CONCAT, c2, p);
    add_derived("hello", NULL, body);
    root_query = hello;
    edit_target = punctuation;
}

static void build_arithmetic(void)
{
    int two = add_input("two", v_int(2));
    int three = add_input("three", v_int(3));
    int four = add_input("four", v_int(4));
    int six = add_input("six", v_int(6));
    int sum = ndefs;
    Expr *two_r = e_read(two);
    Expr *three_r = e_read(three);
    Expr *add = e_bin(E_ADD, two_r, three_r);
    add_derived("sum", NULL, add);
    int product = ndefs;
    Expr *sum_r = e_read(sum);
    Expr *four_r = e_read(four);
    Expr *mul = e_bin(E_MUL, sum_r, four_r);
    add_derived("product", NULL, mul);
    int result = ndefs;
    Expr *product_r = e_read(product);
    Expr *six_r = e_read(six);
    Expr *diff = e_bin(E_SUB, product_r, six_r);
    add_derived("result", NULL, diff);
    root_query = result;
    edit_target = four;
}

static void build_branch(void)
{
    int a = add_input("a", v_int(3));
    int b = add_input("b", v_int(5));
    int less = ndefs;
    Expr *a_r = e_read(a);
    Expr *b_r = e_read(b);
    Expr *cmp = e_bin(E_LT, a_r, b_r);
    add_derived("less", NULL, cmp);
    int result = ndefs;
    Expr *less_r = e_read(less);
    Expr *b_then = e_read(b);
    Expr *a_else = e_read(a);
    Expr *body = e_if(less_r, b_then, a_else);
    add_derived("result", NULL, body);
    root_query = result;
    edit_target = a;
}

static void build_loop(void)
{
    int limit = add_input("limit", v_int(10));
    int sum = ndefs;
    Expr *n = e_key("n");
    Expr *one = e_int(1);
    Expr *cond = e_bin(E_LT, n, one);
    Expr *zero = e_int(0);
    Expr *nm1 = e_bin(E_SUB, n, one);
    Expr *rec = e_read_key(sum, nm1);
    Expr *add = e_bin(E_ADD, n, rec);
    Expr *body = e_if(cond, zero, add);
    add_derived("sum", "n", body);
    int answer = ndefs;
    Expr *limit_r = e_read(limit);
    Expr *call = e_read_key(sum, limit_r);
    add_derived("answer", NULL, call);
    root_query = answer;
    edit_target = limit;
}

static void build_call(void)
{
    int n_input = add_input("n", v_int(5));
    int fact = ndefs;
    Expr *k = e_key("k");
    Expr *two = e_int(2);
    Expr *cond = e_bin(E_LT, k, two);
    Expr *one = e_int(1);
    Expr *km1 = e_bin(E_SUB, k, one);
    Expr *rec = e_read_key(fact, km1);
    Expr *mul = e_bin(E_MUL, k, rec);
    Expr *body = e_if(cond, one, mul);
    add_derived("fact", "k", body);
    int answer = ndefs;
    Expr *n_r = e_read(n_input);
    Expr *call = e_read_key(fact, n_r);
    add_derived("answer", NULL, call);
    root_query = answer;
    edit_target = n_input;
}

static void build_edit(void)
{
    int x = add_input("x", v_int(2));
    int y = add_input("y", v_int(10));
    int dbl = ndefs;
    Expr *x_r = e_read(x);
    Expr *two = e_int(2);
    Expr *mul = e_bin(E_MUL, x_r, two);
    add_derived("double", NULL, mul);
    int square = ndefs;
    Expr *y_a = e_read(y);
    Expr *y_b = e_read(y);
    Expr *sq = e_bin(E_MUL, y_a, y_b);
    add_derived("square", NULL, sq);
    int total = ndefs;
    Expr *dbl_r = e_read(dbl);
    Expr *sq_r = e_read(square);
    Expr *body = e_bin(E_ADD, dbl_r, sq_r);
    add_derived("total", NULL, body);
    root_query = total;
    edit_target = x;
}

static void build_chain(void)
{
    int root = add_input("root", v_int(1));
    int leaf = add_input("leaf", v_int(100));
    int step1 = ndefs;
    Expr *root_r = e_read(root);
    Expr *one = e_int(1);
    Expr *add1 = e_bin(E_ADD, root_r, one);
    add_derived("step1", NULL, add1);
    int step2 = ndefs;
    Expr *step1_r = e_read(step1);
    Expr *one2 = e_int(1);
    Expr *plus1 = e_bin(E_ADD, step1_r, one2);
    Expr *two = e_int(2);
    Expr *mul2 = e_bin(E_MUL, plus1, two);
    add_derived("step2", NULL, mul2);
    int step3 = ndefs;
    Expr *step2_r = e_read(step2);
    Expr *three = e_int(3);
    Expr *add3 = e_bin(E_ADD, step2_r, three);
    add_derived("step3", NULL, add3);
    int step4 = ndefs;
    Expr *step3_r = e_read(step3);
    Expr *four = e_int(4);
    Expr *sub4 = e_bin(E_SUB, step3_r, four);
    add_derived("step4", NULL, sub4);
    int side = ndefs;
    Expr *leaf_r = e_read(leaf);
    Expr *two_side = e_int(2);
    Expr *leaf_twice = e_bin(E_MUL, leaf_r, two_side);
    Expr *step1_side = e_read(step1);
    Expr *side_body = e_bin(E_ADD, leaf_twice, step1_side);
    add_derived("side", NULL, side_body);
    int total = ndefs;
    Expr *step4_r = e_read(step4);
    Expr *side_r = e_read(side);
    Expr *total_body = e_bin(E_ADD, step4_r, side_r);
    add_derived("total", NULL, total_body);
    root_query = total;
    edit_target = root;
}

typedef struct {
    const char *name;
    void (*build)(void);
    Value edit_value;
} Example;

static const Example examples[] = {
    {"hello", build_hello, {V_STR, 0, "!"}},
    {"arithmetic", build_arithmetic, {V_INT, 4, ""}},
    {"branch", build_branch, {V_INT, 3, ""}},
    {"loop", build_loop, {V_INT, 10, ""}},
    {"call", build_call, {V_INT, 5, ""}},
    {"edit", build_edit, {V_INT, 7, ""}},
    {"chain", build_chain, {V_INT, 5, ""}},
};

static const Example *find_example(const char *name)
{
    size_t i;
    for (i = 0; i < sizeof examples / sizeof examples[0]; i++) {
        if (strcmp(examples[i].name, name) == 0) return &examples[i];
    }
    return NULL;
}

int main(int argc, char **argv)
{
    const Example *ex;

    if (argc < 2) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }
    ex = find_example(argv[1]);
    if (ex == NULL) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }
    example_name = ex->name;
    ex->build();

    stage_queries();
    stage_compute();
    stage_edit(ex->edit_value);
    stage_recompute();
    stage_run();
    return 0;
}