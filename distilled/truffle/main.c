/*
 * truffle: self-specializing node trees and partial evaluation, after Truffle and Graal.
 *
 * A Truffle language is written as an interpreter over a tree of nodes. Each arithmetic node
 * rewrites itself while it runs: the first type it sees installs a fast specialization, a
 * second type makes it polymorphic with one check per cached case (widening int to double
 * where that pairing applies), and a value that fits none of them makes it generic. Graal
 * then partially evaluates the
 * node tree: it treats the tree as constant data, inlines each node's execute method into one
 * graph, folds the type checks of constants, and drops a branch whose condition is constant
 * without ever parsing the other arm. A guard that fails at run time transfers execution back
 * to the interpreter, which rewrites the node and computes the value generically.
 *
 * This entry skips the parser and the Java host: the node tree of every example is built by
 * hand. It keeps the two mechanisms that make the design worth reading, self-specialization
 * and partial evaluation, and interprets the resulting graph instead of emitting machine code.
 *
 * Usage: ./a.out <example> [code.bin]
 *   Prints the program's output on stdout and the tree, the graph and the notes of each stage
 *   on stderr. No machine code is generated, so the code.bin argument is accepted and ignored.
 *
 * Stages:
 *   stage_ast         build the node tree of the example and print every function and node
 *   stage_specialize  run the warm-up of the program twice, rewriting each node as it goes
 *   stage_pe          inline the tree into one graph, one op per node evaluation
 *   stage_opt         fold constants, fold type tests, deduplicate, remove dead ops
 *   stage_run         interpret the optimized graph, falling back on a failed guard
 */
#include <setjmp.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------------------------------
 * Memory: everything is freed in one go at exit
 * ---------------------------------------------------------------------------------------- */

union alloc_header {
    union alloc_header *next;
    max_align_t align;
};

static union alloc_header *all_allocations;

static void *allocate(size_t size)
{
    union alloc_header *header = calloc(1, sizeof(*header) + size);
    if (header == NULL) { /* GCOVR_EXCL_BR_LINE: allocation failure is not tested */
        abort(); /* GCOVR_EXCL_LINE: allocation failure is not tested */
    }
    header->next = all_allocations;
    all_allocations = header;
    return header + 1;
}

static void free_all(void)
{
    while (all_allocations != NULL) {
        union alloc_header *next = all_allocations->next;
        free(all_allocations);
        all_allocations = next;
    }
}

/* ------------------------------------------------------------------------------------------
 * Values: the types a Truffle specialization chain distinguishes
 * ---------------------------------------------------------------------------------------- */

enum vtype { V_INT, V_DOUBLE, V_BOOL, V_OBJ };

static const char *const type_names[] = { "int", "double", "bool", "object" };

struct value {
    enum vtype type;
    long long i;
    double d;
    const char *text; /* the payload of an object, always a string here */
};

static struct value value_of(enum vtype type)
{
    struct value v;
    memset(&v, 0, sizeof(v));
    v.type = type;
    return v;
}

static struct value v_int(long long i)
{
    struct value v = value_of(V_INT);
    v.i = i;
    return v;
}

static struct value v_double(double d)
{
    struct value v = value_of(V_DOUBLE);
    v.d = d;
    return v;
}

static struct value v_bool(int b)
{
    struct value v = value_of(V_BOOL);
    v.i = b != 0;
    return v;
}

static struct value v_string(const char *s)
{
    struct value v = value_of(V_OBJ);
    v.text = s;
    return v;
}

/* A string operand is unboxed the way the generic case of a Truffle node does it. */
static double as_double(struct value v)
{
    if (v.type == V_OBJ) {
        return strtod(v.text, NULL);
    }
    if (v.type == V_DOUBLE) {
        return v.d;
    }
    return (double)v.i;
}

static void fprint_value(FILE *out, struct value v, int quoted)
{
    switch (v.type) { // GCOVR_EXCL_BR_LINE: every value type has a case
    case V_INT:
        fprintf(out, "%lld", v.i);
        break;
    case V_DOUBLE:
        fprintf(out, "%g", v.d);
        break;
    case V_BOOL:
        fputs(v.i != 0 ? "true" : "false", out);
        break;
    case V_OBJ:
        if (quoted) {
            fputc('"', out);
        }
        fputs(v.text, out);
        if (quoted) {
            fputc('"', out);
        }
        break;
    }
}

/* ------------------------------------------------------------------------------------------
 * Node kinds, and the arithmetic the tree interpreter and the graph interpreter share
 * ---------------------------------------------------------------------------------------- */

enum node_kind {
    N_ADD, N_SUB, N_MUL, N_LT,
    N_INT, N_DOUBLE, N_STRING, N_VAR,
    N_LET, N_ASSIGN, N_IF, N_WHILE, N_RETURN, N_PRINT, N_BLOCK, N_CALL
};

static const char *const kind_names[] = {
    "add", "sub", "mul", "lt",
    "int", "double", "string", "var",
    "let", "assign", "if", "while", "return", "print", "block", "call"
};

static int is_arith(enum node_kind kind)
{
    return kind <= N_LT;
}

/* An operation that mixes in a double or an object is computed in double precision. */
static struct value arith(enum node_kind kind, struct value l, struct value r)
{
    int use_double = l.type == V_OBJ || r.type == V_OBJ || l.type == V_DOUBLE ||
                     r.type == V_DOUBLE;
    double a = as_double(l);
    double b = as_double(r);
    struct value out = value_of(use_double ? V_DOUBLE : V_INT);
    switch ((int)kind) { // GCOVR_EXCL_BR_LINE: every arithmetic kind has a case
    case N_ADD:
        out.d = a + b;
        out.i = l.i + r.i;
        break;
    case N_SUB:
        out.d = a - b;
        out.i = l.i - r.i;
        break;
    case N_MUL:
        out.d = a * b;
        out.i = l.i * r.i;
        break;
    case N_LT:
        out = v_bool(a < b);
        break;
    }
    return out;
}
/* ------------------------------------------------------------------------------------------
 * The node tree: one tree of statements and expressions per function
 * ---------------------------------------------------------------------------------------- */

enum spec_state { SPEC_UNINIT, SPEC_MONO, SPEC_POLY, SPEC_GENERIC };

static const char *const spec_names[] = { "uninitialized", "monomorphic", "polymorphic",
                                          "generic" };

struct spec {
    enum spec_state state;
    int ncases;
    enum vtype cases[2];
    int widened;
};

struct node {
    int id;
    enum node_kind kind;
    const char *name;
    struct value lit;
    struct spec spec;
    struct function *callee;
    int nchildren;
    struct node **children;
    int profile[4]; /* how often this node produced each value type */
};

struct function {
    const char *name;
    const char *param;
    struct node *body;
};

struct program {
    struct function funcs[8];
    int nfuncs;
    struct node *main_body;
    int warmup; /* main statements executed before compilation */
};

/* Node ids are assigned by a post-order walk after the tree is built, so they do not depend
 * on the order in which a C compiler evaluates the constructor arguments. */
static int next_node_id = 1;

static void assign_ids(struct node *n)
{
    int i;
    for (i = 0; i < n->nchildren; i++) {
        if (n->children[i] != NULL) {
            assign_ids(n->children[i]);
        }
    }
    n->id = next_node_id;
    next_node_id += 1;
}

static struct node *node_new(enum node_kind kind)
{
    struct node *n = allocate(sizeof(*n));
    n->kind = kind;
    n->spec.state = SPEC_UNINIT;
    return n;
}

static struct node *node_lit(struct value v)
{
    int kind = v.type == V_DOUBLE ? N_DOUBLE : v.type == V_OBJ ? N_STRING : N_INT;
    struct node *n = node_new((enum node_kind)kind);
    n->lit = v;
    return n;
}

static struct node *node_int(long long i) { return node_lit(v_int(i)); }
static struct node *node_double(double d) { return node_lit(v_double(d)); }
static struct node *node_string(const char *s) { return node_lit(v_string(s)); }

static struct node *node_bin(enum node_kind kind, struct node *left, struct node *right)
{
    struct node *n = node_new(kind);
    n->nchildren = 2;
    n->children = allocate(2 * sizeof(*n->children));
    n->children[0] = left;
    n->children[1] = right;
    return n;
}

static struct node *node_one(enum node_kind kind, struct node *child)
{
    struct node *n = node_new(kind);
    n->nchildren = 1;
    n->children = allocate(sizeof(*n->children));
    n->children[0] = child;
    return n;
}

static struct node *node_var(const char *name)
{
    struct node *n = node_new(N_VAR);
    n->name = name;
    return n;
}

static struct node *node_set(enum node_kind kind, const char *name, struct node *value)
{
    struct node *n = node_one(kind, value);
    n->name = name;
    return n;
}

static struct node *node_print(struct node *value) { return node_one(N_PRINT, value); }
static struct node *node_return(struct node *value) { return node_one(N_RETURN, value); }

static struct node *node_block(void)
{
    struct node *n = node_new(N_BLOCK);
    n->children = allocate(32 * sizeof(*n->children));
    return n;
}

static void block_add(struct node *block, struct node *child)
{
    block->children[block->nchildren] = child;
    block->nchildren += 1;
}

static struct node *node_if(struct node *cond, struct node *then_block, struct node *else_block)
{
    struct node *n = node_new(N_IF);
    n->nchildren = 3;
    n->children = allocate(3 * sizeof(*n->children));
    n->children[0] = cond;
    n->children[1] = then_block;
    n->children[2] = else_block;
    return n;
}

static struct node *node_while(struct node *cond, struct node *body)
{
    struct node *n = node_new(N_WHILE);
    n->nchildren = 2;
    n->children = allocate(2 * sizeof(*n->children));
    n->children[0] = cond;
    n->children[1] = body;
    return n;
}

static struct node *node_call(const char *name, struct node *arg)
{
    struct node *n = node_one(N_CALL, arg);
    n->name = name;
    return n;
}

/* ------------------------------------------------------------------------------------------
 * stage_ast: print the tree as it is before anything runs
 * ---------------------------------------------------------------------------------------- */

static void print_cases(FILE *out, const struct spec *s)
{
    int i;
    if (s->ncases == 0) {
        return;
    }
    fputs(" cases=[", out);
    for (i = 0; i < s->ncases; i++) {
        if (i > 0) {
            fputc(',', out);
        }
        fputs(type_names[s->cases[i]], out);
    }
    fputc(']', out);
}

static void dump_node(struct node *n, int depth)
{
    int i;
    for (i = 0; i < depth; i++) {
        fputs("  ", stderr);
    }
    fprintf(stderr, "#%d %s", n->id, kind_names[n->kind]);
    if (n->kind == N_INT || n->kind == N_DOUBLE || n->kind == N_STRING) {
        fputc(' ', stderr);
        fprint_value(stderr, n->lit, 1);
    }
    if (n->name != NULL) {
        fprintf(stderr, " %s", n->name);
    }
    if (is_arith(n->kind)) {
        fprintf(stderr, " spec=%s", spec_names[n->spec.state]);
        print_cases(stderr, &n->spec);
    }
    fputc('\n', stderr);
    for (i = 0; i < n->nchildren; i++) {
        if (n->children[i] != NULL) {
            dump_node(n->children[i], depth + 1);
        }
    }
}

static void stage_ast(const struct program *p)
{
    int i;
    fputs("=== stage_ast ===\n", stderr);
    for (i = 0; i < p->nfuncs; i++) {
        fprintf(stderr, "function %s(%s)\n", p->funcs[i].name, p->funcs[i].param);
        dump_node(p->funcs[i].body, 1);
    }
    fputs("function main\n", stderr);
    dump_node(p->main_body, 1);
    fputc('\n', stderr);
}

/* ------------------------------------------------------------------------------------------
 * The tree interpreter: what runs before compilation and what a deopt falls back on
 * ---------------------------------------------------------------------------------------- */

struct env {
    int n;
    struct {
        const char *name;
        struct value value;
    } slots[16];
};

/* Every read follows the let or assignment that put the name into the environment. */
static struct value env_get(const struct env *e, const char *name)
{
    int i = e->n;
    do {
        i -= 1;
    } while (strcmp(e->slots[i].name, name) != 0);
    return e->slots[i].value;
}

static void env_put(struct env *e, const char *name, struct value v)
{
    int i;
    for (i = e->n - 1; i >= 0; i--) {
        if (strcmp(e->slots[i].name, name) == 0) {
            e->slots[i].value = v;
            return;
        }
    }
    e->slots[e->n].name = name;
    e->slots[e->n].value = v;
    e->n += 1;
}

static int printing_enabled;
static FILE *print_stream; /* where the tree interpreter prints: the graph buffer or stdout */

/* The node's signature is the widest of its operand types. */
static enum vtype signature(struct value l, struct value r)
{
    if (l.type == V_OBJ || r.type == V_OBJ) {
        return V_OBJ;
    }
    if (l.type == V_DOUBLE || r.type == V_DOUBLE) {
        return V_DOUBLE;
    }
    return V_INT;
}

static void specialize_rewrite(struct node *n, enum vtype sig)
{
    struct spec *s = &n->spec;
    if (s->state == SPEC_UNINIT) {
        s->state = SPEC_MONO;
        s->ncases = 1;
        s->cases[0] = sig;
        fprintf(stderr, "  #%d %s: install the %s specialization\n", n->id,
                kind_names[n->kind], type_names[sig]);
        return;
    }
    if (s->state == SPEC_GENERIC) {
        return;
    }
    if (s->state == SPEC_MONO) {
        if (s->cases[0] == sig) {
            return;
        }
        int was_int = s->cases[0] == V_INT;
        int is_double = sig == V_DOUBLE;
        s->cases[1] = sig;
        s->ncases = 2;
        s->state = SPEC_POLY;
        s->widened = was_int & is_double;
        if (s->widened) {
            fprintf(stderr, "  #%d %s: widen from int to double, polymorphic\n", n->id,
                    kind_names[n->kind]);
        } else {
            fprintf(stderr, "  #%d %s: polymorphic with a check per case\n", n->id,
                    kind_names[n->kind]);
        }
        return;
    }
    if (s->cases[0] == sig || s->cases[1] == sig) {
        return;
    }
    s->state = SPEC_GENERIC;
    fprintf(stderr, "  #%d %s: generic, the %s value fits no cached case\n", n->id,
            kind_names[n->kind], type_names[sig]);
}

static int exec_node(struct node *n, struct env *e, struct value *out);

static int exec_block(struct node *block, struct env *e, struct value *out)
{
    int i;
    if (block == NULL) {
        return 0;
    }
    for (i = 0; i < block->nchildren; i++) {
        if (exec_node(block->children[i], e, out)) {
            return 1;
        }
    }
    return 0;
}

static int exec_call(struct node *call, struct env *e, struct value *out)
{
    struct env callee;
    struct value arg;
    exec_node(call->children[0], e, &arg);
    memset(&callee, 0, sizeof(callee));
    env_put(&callee, call->callee->param, arg);
    (void)exec_block(call->callee->body, &callee, out);
    return 0;
}

static int exec_node(struct node *n, struct env *e, struct value *out)
{
    struct value l;
    struct value r;
    if (n->kind == N_INT || n->kind == N_DOUBLE || n->kind == N_STRING) {
        *out = n->lit;
        return 0;
    }
    if (n->kind == N_VAR) {
        *out = env_get(e, n->name);
        return 0;
    }
    if (is_arith(n->kind)) {
        exec_node(n->children[0], e, &l);
        exec_node(n->children[1], e, &r);
        specialize_rewrite(n, signature(l, r));
        *out = arith(n->kind, l, r);
        n->profile[out->type] += 1;
        return 0;
    }
    if (n->kind == N_LET || n->kind == N_ASSIGN) {
        exec_node(n->children[0], e, &l);
        env_put(e, n->name, l);
        *out = l;
        return 0;
    }
    if (n->kind == N_IF) {
        exec_node(n->children[0], e, &l);
        return exec_block(l.i != 0 ? n->children[1] : n->children[2], e, out);
    }
    if (n->kind == N_WHILE) {
        for (;;) {
            exec_node(n->children[0], e, &l);
            if (l.i == 0) {
                return 0;
            }
            if (exec_block(n->children[1], e, out)) {
                return 1;
            }
        }
    }
    if (n->kind == N_RETURN) {
        exec_node(n->children[0], e, out);
        return 1;
    }
    if (n->kind == N_PRINT) {
        exec_node(n->children[0], e, out);
        if (printing_enabled) {
            fprint_value(print_stream, *out, 0);
            fputc('\n', print_stream);
        }
        return 0;
    }
    return exec_call(n, e, out);
}

/* ------------------------------------------------------------------------------------------
 * stage_specialize: run the warm-up twice and print the settled profiles
 * ---------------------------------------------------------------------------------------- */

static void dump_profile(struct node *n)
{
    int i;
    int t;
    if (n == NULL) {
        return;
    }
    if (is_arith(n->kind)) {
        fprintf(stderr, "    #%d %s: %s", n->id, kind_names[n->kind],
                spec_names[n->spec.state]);
        print_cases(stderr, &n->spec);
        fputs(" results={", stderr);
        for (t = 0; t < 4; t++) {
            if (n->profile[t] > 0) {
                fprintf(stderr, "%s:%d ", type_names[t], n->profile[t]);
            }
        }
        fputs("}\n", stderr);
    }
    for (i = 0; i < n->nchildren; i++) {
        dump_profile(n->children[i]);
    }
}

static void run_warmup(struct program *p)
{
    struct env env;
    struct value out;
    int i;
    memset(&env, 0, sizeof(env));
    for (i = 0; i < p->warmup; i++) {
        (void)exec_node(p->main_body->children[i], &env, &out);
    }
}

static void stage_specialize(struct program *p)
{
    int i;
    fputs("=== stage_specialize ===\n", stderr);
    fprintf(stderr, "warm-up: the first %d of %d main statements, printing suppressed\n",
            p->warmup, p->main_body->nchildren);
    printing_enabled = 0;
    fputs("first pass, every node starts uninitialized:\n", stderr);
    run_warmup(p);
    fputs("second pass, a settled node takes its cached case:\n", stderr);
    run_warmup(p);
    fputs("profiles:\n", stderr);
    for (i = 0; i < p->nfuncs; i++) {
        fprintf(stderr, "  %s(%s)\n", p->funcs[i].name, p->funcs[i].param);
        dump_profile(p->funcs[i].body);
    }
    fputs("  main\n", stderr);
    dump_profile(p->main_body);
    fputc('\n', stderr);
}

/* ------------------------------------------------------------------------------------------
 * The graph: a flat list of ops. Control flow stays structured, as statements, instead of
 * becoming basic blocks, and a slot is read at the top of a loop instead of through a phi.
 * ---------------------------------------------------------------------------------------- */

enum gop { G_CONST, G_GET, G_ADD, G_SUB, G_MUL, G_LT, G_CHECK, G_CALL };

static const char *const gop_names[] = { "const", "get", "add", "sub", "mul", "lt", "check",
                                         "call" };

#define MAX_OPS 1024
#define MAX_FRAMES 256

struct frame_state {
    int n;
    struct {
        const char *name;
        int op;
    } slots[24];
};

struct opdef {
    enum gop kind;
    int a;
    int b;
    struct value cval;
    const char *name;
    struct node *node;
    struct function *callee;
    int cases[2];
    int ncases;
    int frame;
    enum vtype rtype;
    int dead;
    const char *note;
};

enum gskind { GS_BLOCK, GS_SET, GS_PRINT, GS_IF, GS_WHILE };

struct gstmt {
    enum gskind kind;
    int op;
    const char *name;
    struct gstmt *a;
    struct gstmt *b;
    int first_op;
    int last_op;
    int n;
    struct gstmt **kids;
};

static struct opdef ops[MAX_OPS + 1];
static int nops;
static struct frame_state frames[MAX_FRAMES];
static int nframes;
static int known[MAX_OPS + 1];
static struct value known_value[MAX_OPS + 1];
static int alias[MAX_OPS + 1];
static int used[MAX_OPS + 1];

static struct gstmt *stmt_new(enum gskind kind)
{
    struct gstmt *s = allocate(sizeof(*s));
    s->kind = kind;
    return s;
}

static struct gstmt *stmt_block(void)
{
    struct gstmt *s = stmt_new(GS_BLOCK);
    s->kids = allocate(32 * sizeof(*s->kids));
    return s;
}

static void stmt_add(struct gstmt *block, struct gstmt *s)
{
    block->kids[block->n] = s;
    block->n += 1;
}

static struct gstmt *stmt_set(const char *name, int op)
{
    struct gstmt *s = stmt_new(GS_SET);
    s->name = name;
    s->op = op;
    return s;
}

static struct gstmt *stmt_print(int op)
{
    struct gstmt *s = stmt_new(GS_PRINT);
    s->op = op;
    return s;
}

static struct gstmt *stmt_if(int op, struct gstmt *then_block, struct gstmt *else_block)
{
    struct gstmt *s = stmt_new(GS_IF);
    s->op = op;
    s->a = then_block;
    s->b = else_block;
    return s;
}

static struct gstmt *stmt_while(int op, struct gstmt *body)
{
    struct gstmt *s = stmt_new(GS_WHILE);
    s->op = op;
    s->a = body;
    return s;
}

static int new_op(enum gop kind)
{
    struct opdef *o;
    nops += 1;
    o = &ops[nops];
    memset(o, 0, sizeof(*o));
    o->kind = kind;
    o->rtype = V_OBJ;
    return nops;
}

static int same_literal(struct value a, struct value b)
{
    if (a.type != b.type) {
        return 0;
    }
    if (a.type == V_DOUBLE) {
        return a.d == b.d;
    }
    if (a.type == V_OBJ) {
        return strcmp(a.text, b.text) == 0;
    }
    return a.i == b.i;
}

static int emit_const(struct value v)
{
    int id;
    int i;
    for (i = 1; i <= nops; i++) {
        if (ops[i].kind == G_CONST && same_literal(ops[i].cval, v)) {
            return i;
        }
    }
    id = new_op(G_CONST);
    ops[id].cval = v;
    ops[id].rtype = v.type;
    known[id] = 1;
    known_value[id] = v;
    return id;
}

/* ------------------------------------------------------------------------------------------
 * stage_pe: the slot environment at compile time, and one op per node evaluation
 * ---------------------------------------------------------------------------------------- */

struct pe_env {
    int n;
    struct {
        const char *name;
        int op;
    } slots[24];
};

static int pe_env_find(const struct pe_env *e, const char *name)
{
    int i;
    for (i = e->n - 1; i >= 0; i--) {
        if (strcmp(e->slots[i].name, name) == 0) {
            return i;
        }
    }
    return -1;
}

static int pe_env_get(const struct pe_env *e, const char *name)
{
    int i = e->n;
    do {
        i -= 1;
    } while (strcmp(e->slots[i].name, name) != 0);
    return e->slots[i].op;
}

static void pe_env_bind(struct pe_env *e, const char *name, int op)
{
    int i = pe_env_find(e, name);
    if (i < 0) {
        e->slots[e->n].name = name;
        e->slots[e->n].op = op;
        e->n += 1;
        return;
    }
    e->slots[i].op = op;
}

struct pectx {
    struct pe_env env;
    struct function *stack[8];
    int depth;
    int returned;
    int ret_op;
};

static int pe_expr(struct pectx *c, struct node *n);
static struct gstmt *pe_block(struct pectx *c, struct node *block);
static void pe_if(struct pectx *c, struct node *n, struct gstmt *out);
static void pe_while(struct pectx *c, struct node *n, struct gstmt *out);

static int record_frame(const struct pe_env *e)
{
    struct frame_state *f = &frames[nframes];
    int i;
    f->n = e->n;
    for (i = 0; i < e->n; i++) {
        f->slots[i].name = e->slots[i].name;
        f->slots[i].op = e->slots[i].op;
    }
    nframes += 1;
    return nframes - 1;
}

/* The guard that Graal keeps for a specialized node: the cached cases, and a frame state that
 * says where the interpreter resumes when the guard fails. */
static int emit_check(struct pectx *c, struct node *n, int a, int b)
{
    int id = new_op(G_CHECK);
    int i;
    ops[id].a = a;
    ops[id].b = b;
    ops[id].node = n;
    ops[id].ncases = n->spec.ncases;
    for (i = 0; i < n->spec.ncases; i++) {
        ops[id].cases[i] = (int)n->spec.cases[i];
    }
    ops[id].frame = record_frame(&c->env);
    return id;
}

static int emit_arith(struct pectx *c, struct node *n, int a, int b)
{
    struct value v = value_of(V_INT);
    int folded = known[a] && known[b];
    int id;
    if (folded) {
        v = arith(n->kind, known_value[a], known_value[b]);
    }
    if (n->spec.ncases > 0) {
        a = emit_check(c, n, a, b);
    }
    id = new_op((enum gop)(G_ADD + ((int)n->kind - N_ADD)));
    ops[id].a = a;
    ops[id].b = b;
    ops[id].node = n;
    if (folded) {
        ops[id].rtype = v.type;
        known[id] = 1;
        known_value[id] = v;
        ops[id].note = "both operands constant";
    } else if (n->kind == N_LT) {
        ops[id].rtype = V_BOOL;
    } else if (n->spec.ncases > 0) {
        ops[id].rtype = n->spec.cases[n->spec.ncases - 1];
    }
    return id;
}

static void note(int op, const char *text)
{
    ops[op].note = text;
}

static void pe_stmt(struct pectx *c, struct node *n, struct gstmt *out);
static int pe_expr(struct pectx *c, struct node *n);
static void dump_graph(const char *title, struct gstmt *root);

static struct gstmt *pe_block(struct pectx *c, struct node *block)
{
    struct gstmt *out = stmt_block();
    int i;
    if (block == NULL) {
        return out;
    }
    for (i = 0; i < block->nchildren; i++) {
        pe_stmt(c, block->children[i], out);
        if (c->returned) {
            break;
        }
    }
    return out;
}

static void splice(struct gstmt *into, struct gstmt *from)
{
    int i;
    for (i = 0; i < from->n; i++) {
        stmt_add(into, from->kids[i]);
    }
}

/* Names assigned inside a loop body are the loop-carried slots. */
static int collect_assigned(struct node *n, const char **names, int count)
{
    int i;
    if (n == NULL) {
        return count;
    }
    if (n->kind == N_LET || n->kind == N_ASSIGN) {
        int found = 0;
        for (i = 0; i < count; i++) {
            if (strcmp(names[i], n->name) == 0) {
                found = 1;
            }
        }
        if (!found) {
            names[count] = n->name;
            count += 1;
        }
    }
    for (i = 0; i < n->nchildren; i++) {
        count = collect_assigned(n->children[i], names, count);
    }
    return count;
}

static int on_stack(const struct pectx *c, struct function *fn)
{
    int i;
    for (i = 0; i < c->depth; i++) {
        if (c->stack[i] == fn) {
            return 1;
        }
    }
    return 0;
}

static int emit_call(struct node *n, int arg, const char *why)
{
    int id = new_op(G_CALL);
    ops[id].a = arg;
    ops[id].name = n->callee->name;
    ops[id].callee = n->callee;
    ops[id].note = why;
    return id;
}

/* Inline a call when the callee's execute folds to a value with no statements left over.
 * A recursive call is never inlined, since inlining it would not terminate. */
static int pe_call(struct pectx *c, struct node *n)
{
    int arg = pe_expr(c, n->children[0]);
    int saved_ops;
    int saved_frames;
    int top;
    struct pectx sub;
    struct gstmt *body;
    int i;
    if (on_stack(c, n->callee)) {
        return emit_call(n, arg, "recursive, so the call stays a call");
    }
    saved_ops = nops;
    saved_frames = nframes;
    sub = *c;
    sub.stack[sub.depth] = n->callee;
    sub.depth += 1;
    sub.returned = 0;
    sub.ret_op = 0;
    pe_env_bind(&sub.env, n->callee->param, arg);
    body = pe_block(&sub, n->callee->body);
    if (body->n == 0) {
        if (known[sub.ret_op]) {
            note(sub.ret_op, "inlined, the constant argument gives a constant result");
        }
        return sub.ret_op;
    }
    top = nops;
    nops = saved_ops;
    nframes = saved_frames;
    for (i = saved_ops + 1; i <= top; i++) {
        known[i] = 0;
    }
    return emit_call(n, arg, "the body needs statements, so the call stays a call");
}

static int pe_expr(struct pectx *c, struct node *n)
{
    int a;
    int b;
    switch ((int)n->kind) {
    case N_INT:
    case N_DOUBLE:
    case N_STRING:
        return emit_const(n->lit);
    case N_VAR:
        return pe_env_get(&c->env, n->name);
    case N_CALL:
        return pe_call(c, n);
    default:
        a = pe_expr(c, n->children[0]);
        b = pe_expr(c, n->children[1]);
        return emit_arith(c, n, a, b);
    }
}

/* After a join, a variable assigned on either side is read from its slot, because the
 * assignment nodes no longer describe a single value. */
static void bind_slots(struct pectx *c, const char **names, int n, const char *why)
{
    int i;
    for (i = 0; i < n; i++) {
        int get = new_op(G_GET);
        ops[get].name = names[i];
        ops[get].note = why;
        pe_env_bind(&c->env, names[i], get);
    }
}

static void pe_if(struct pectx *c, struct node *n, struct gstmt *out)
{
    int op = pe_expr(c, n->children[0]);
    if (known[op]) {
        int taken = known_value[op].i != 0;
        note(op, taken ? "constant true, the else arm is never parsed"
                       : "constant false, the then arm is never parsed");
        splice(out, pe_block(c, n->children[taken ? 1 : 2]));
        return;
    }
    {
        const char *names[16];
        int nnames = collect_assigned(n->children[1], names, 0);
        struct gstmt *then_block;
        struct gstmt *else_block;
        struct pe_env entry = c->env;
        int saved = c->returned;
        nnames = collect_assigned(n->children[2], names, nnames);
        c->returned = 0;
        then_block = pe_block(c, n->children[1]);
        c->env = entry;
        c->returned = 0;
        else_block = pe_block(c, n->children[2]);
        c->env = entry;
        c->returned = saved;
        stmt_add(out, stmt_if(op, then_block, else_block));
        bind_slots(c, names, nnames, "branch join, read from the slot");
        note(op, "not constant, both arms are compiled");
    }
}

static void pe_while(struct pectx *c, struct node *n, struct gstmt *out)
{
    const char *names[16];
    int nnames = collect_assigned(n->children[1], names, 0);
    int saved = c->returned;
    int first = nops + 1;
    int op;
    struct gstmt *w;
    bind_slots(c, names, nnames, "loop-carried slot, read at the top of each iteration");
    c->returned = 0;
    op = pe_expr(c, n->children[0]);
    w = stmt_while(op, pe_block(c, n->children[1]));
    w->first_op = first;
    w->last_op = nops;
    stmt_add(out, w);
    c->returned = saved;
    bind_slots(c, names, nnames, "loop exit, read from the slot");
}

static void pe_stmt(struct pectx *c, struct node *n, struct gstmt *out)
{
    switch ((int)n->kind) { // GCOVR_EXCL_BR_LINE: a block holds only these statement kinds
    case N_LET:
    case N_ASSIGN: {
        int op = pe_expr(c, n->children[0]);
        pe_env_bind(&c->env, n->name, op);
        stmt_add(out, stmt_set(n->name, op));
        break;
    }
    case N_PRINT:
        stmt_add(out, stmt_print(pe_expr(c, n->children[0])));
        break;
    case N_RETURN:
        c->ret_op = pe_expr(c, n->children[0]);
        c->returned = 1;
        break;
    case N_IF:
        pe_if(c, n, out);
        break;
    case N_WHILE:
        pe_while(c, n, out);
        break;
    }
}

static struct gstmt *stage_pe(struct program *p)
{
    struct pectx c;
    struct gstmt *root;
    memset(&c, 0, sizeof(c));
    fputs("=== stage_pe ===\n", stderr);
    fputs("the tree is constant data: every node's execute is inlined, in call order\n", stderr);
    root = pe_block(&c, p->main_body);
    dump_graph("graph after pe", root);
    return root;
}

/* ------------------------------------------------------------------------------------------
 * Printing a graph
 * ---------------------------------------------------------------------------------------- */

static int is_arith_op(enum gop kind)
{
    return kind >= G_ADD && kind <= G_LT;
}

static void dump_op(int id)
{
    struct opdef *o = &ops[id];
    int i;
    fprintf(stderr, "  t%-3d %-6s", id, gop_names[o->kind]);
    switch (o->kind) { // GCOVR_EXCL_BR_LINE: every graph op kind has a case
    case G_CONST:
        fputc(' ', stderr);
        fprint_value(stderr, o->cval, 1);
        break;
    case G_GET:
        fprintf(stderr, " %s", o->name);
        break;
    case G_ADD:
    case G_SUB:
    case G_MUL:
    case G_LT:
        fprintf(stderr, " t%d t%d", o->a, o->b);
        break;
    case G_CHECK:
        fprintf(stderr, " t%d t%d node=#%d cases=[", o->a, o->b, o->node->id);
        for (i = 0; i < o->ncases; i++) {
            if (i > 0) {
                fputc(',', stderr);
            }
            fputs(type_names[o->cases[i]], stderr);
        }
        fprintf(stderr, "] frame=f%d", o->frame);
        break;
    case G_CALL:
        fprintf(stderr, " %s(t%d)", o->name, o->a);
        break;
    }
    if (o->kind == G_CONST || o->kind == G_GET || is_arith_op(o->kind)) {
        fprintf(stderr, "  %s", o->rtype == V_OBJ ? "dynamic" : type_names[o->rtype]);
    }
    if (o->note != NULL) {
        fprintf(stderr, "   ; %s", o->note);
    }
    fputc('\n', stderr);
}

static void dump_stmt(struct gstmt *s, int depth)
{
    int i;
    if (s->kind != GS_BLOCK) {
        for (i = 0; i < depth; i++) {
            fputs("  ", stderr);
        }
    }
    switch (s->kind) { // GCOVR_EXCL_BR_LINE: every statement kind has a case
    case GS_BLOCK:
        for (i = 0; i < s->n; i++) {
            dump_stmt(s->kids[i], depth);
        }
        break;
    case GS_SET:
        fprintf(stderr, "set %s = t%d\n", s->name, s->op);
        break;
    case GS_PRINT:
        fprintf(stderr, "print t%d\n", s->op);
        break;
    case GS_IF:
        fprintf(stderr, "if t%d then\n", s->op);
        dump_stmt(s->a, depth + 1);
        if (s->b->n == 0) {
            break;
        }
        for (i = 0; i <= depth; i++) {
            fputs("  ", stderr);
        }
        fputs("else\n", stderr);
        dump_stmt(s->b, depth + 1);
        break;
    case GS_WHILE:
        fprintf(stderr, "while t%d\n", s->op);
        dump_stmt(s->a, depth + 1);
        break;
    }
}

static void dump_graph(const char *title, struct gstmt *root)
{
    int i;
    int guards = 0;
    fprintf(stderr, "%s:\n", title);
    for (i = 1; i <= nops; i++) {
        if (!ops[i].dead) {
            dump_op(i);
        }
    }
    fputs("  statements:\n", stderr);
    dump_stmt(root, 2);
    fputs("  guards:\n", stderr);
    for (i = 1; i <= nops; i++) {
        if (ops[i].kind == G_CHECK && !ops[i].dead) {
            int j;
            fprintf(stderr, "    t%d on node #%d, frame f%d:", i, ops[i].node->id, ops[i].frame);
            for (j = 0; j < frames[ops[i].frame].n; j++) {
                fprintf(stderr, " %s=t%d", frames[ops[i].frame].slots[j].name,
                        frames[ops[i].frame].slots[j].op);
            }
            fputc('\n', stderr);
            guards += 1;
        }
    }
    if (guards == 0) {
        fputs("    none\n", stderr);
    }
    fputc('\n', stderr);
}

/* ------------------------------------------------------------------------------------------
 * stage_opt: constant folding, type test folding, common subexpression elimination, dead op
 * removal. Four rules, each one prints what it did.
 * ---------------------------------------------------------------------------------------- */

static int resolve(int id)
{
    while (alias[id] != 0) {
        id = alias[id];
    }
    return id;
}

static void use_op(int id)
{
    if (used[id]) {
        return;
    }
    used[id] = 1;
    if (is_arith_op(ops[id].kind) || ops[id].kind == G_CHECK) {
        use_op(ops[id].a);
        use_op(ops[id].b);
    } else if (ops[id].kind == G_CALL) {
        use_op(ops[id].a);
    }
}

static void mark_live(struct gstmt *s)
{
    int i;
    for (i = 0; i < s->n; i++) {
        mark_live(s->kids[i]);
    }
    if (s->op != 0) {
        use_op(s->op);
    }
    if (s->a != NULL) {
        mark_live(s->a);
    }
    if (s->b != NULL) {
        mark_live(s->b);
    }
}

static void resolve_stmt(struct gstmt *s)
{
    int i;
    s->op = resolve(s->op);
    for (i = 0; i < s->n; i++) {
        resolve_stmt(s->kids[i]);
    }
    if (s->a != NULL) {
        resolve_stmt(s->a);
    }
    if (s->b != NULL) {
        resolve_stmt(s->b);
    }
}

static int same_op(int i, int j)
{
    return ops[i].kind == ops[j].kind && resolve(ops[i].a) == resolve(ops[j].a) &&
           resolve(ops[i].b) == resolve(ops[j].b);
}

static void stage_opt(struct gstmt *root)
{
    int i;
    int j;
    int folded_constants = 0;
    int folded_checks = 0;
    int reused = 0;
    int dropped = 0;
    fputs("=== stage_opt ===\n", stderr);
    /* 1. A guard whose operands are both compile-time constants is decided at compile time,
     *    so the type test disappears from the graph. */
    for (i = 1; i <= nops; i++) {
        struct opdef *o = &ops[i];
        if (o->kind != G_CHECK || !known[resolve(o->a)] || !known[resolve(o->b)]) {
            continue;
        }
        alias[i] = resolve(o->a);
        o->dead = 1;
        o->note = "type test folded: both operands are constants";
        folded_checks += 1;
    }
    /* 2. Constant folding: an arithmetic op whose operands are already known. */
    for (i = 1; i <= nops; i++) {
        struct opdef *o = &ops[i];
        if (!is_arith_op(o->kind) || !known[resolve(o->a)] || !known[resolve(o->b)]) {
            continue;
        }
        known[i] = 1;
        known_value[i] = arith(o->node->kind, known_value[resolve(o->a)],
                               known_value[resolve(o->b)]);
        o->a = resolve(o->a);
        o->b = resolve(o->b);
        o->rtype = known_value[i].type;
        o->note = "constant folded at compile time";
        folded_constants += 1;
    }
    /* 3. Common subexpression elimination over constants and arithmetic ops. */
    for (i = 1; i <= nops; i++) {
        if (ops[i].dead) {
            continue;
        }
        if (!is_arith_op(ops[i].kind)) {
            continue;
        }
        for (j = 1; j < i; j++) {
            if (!ops[j].dead && same_op(i, j)) {
                alias[i] = j;
                ops[i].dead = 1;
                ops[i].note = "same value as an earlier op, reused";
                reused += 1;
                break;
            }
        }
    }
    /* 4. Dead op removal: an op that no live statement reaches. */
    for (i = 1; i <= nops; i++) {
        ops[i].a = resolve(ops[i].a);
        ops[i].b = resolve(ops[i].b);
    }
    resolve_stmt(root);
    for (i = 0; i < nframes; i++) {
        for (j = 0; j < frames[i].n; j++) {
            frames[i].slots[j].op = resolve(frames[i].slots[j].op);
        }
    }
    mark_live(root);
    for (i = 1; i <= nops; i++) {
        if (!used[i]) {
            ops[i].dead = 1;
            ops[i].note = "dead, no live statement reaches it";
            dropped += 1;
        }
    }
    fprintf(stderr, "  type tests folded: %d\n", folded_checks);
    fprintf(stderr, "  constants folded: %d\n", folded_constants);
    fprintf(stderr, "  subexpressions reused: %d\n", reused);
    fprintf(stderr, "  dead ops removed: %d\n", dropped);
    dump_graph("graph after opt", root);
}

/* ------------------------------------------------------------------------------------------
 * stage_run: execute the graph. A failed guard abandons the compiled code: the node rewrites
 * itself in the interpreter and the program runs there instead.
 * ---------------------------------------------------------------------------------------- */

static struct env run_env;
static FILE *out_stream;
static int guard_exits;
static int interpreted_calls;
static jmp_buf deopt_jump;

/* An SSA op runs once for each execution of the region that holds it, and its uses read the
 * value it left there. A loop clears the cache of its own range at the top of each iteration. */
static struct value cached_value[MAX_OPS + 1];
static int cached[MAX_OPS + 1];

static int case_covers(const struct opdef *o, enum vtype sig)
{
    int i;
    for (i = 0; i < o->ncases; i++) {
        if ((enum vtype)o->cases[i] == sig) {
            return 1;
        }
    }
    return 0;
}

static struct value run_call(const struct opdef *o, struct value arg)
{
    struct env callee;
    struct value out = v_int(0);
    memset(&callee, 0, sizeof(callee));
    env_put(&callee, o->callee->param, arg);
    interpreted_calls += 1;
    fputs("    call: the callee has no constant argument to inline, so the interpreter runs it\n",
          stderr);
    (void)exec_block(o->callee->body, &callee, &out);
    return out;
}

static struct value eval_op(int id)
{
    struct opdef *o = &ops[id];
    struct value l;
    struct value r;
    struct value v;
    enum vtype sig;
    if (cached[id]) {
        return cached_value[id];
    }
    if (known[id]) {
        v = known_value[id];
    } else if (o->kind == G_GET) {
        v = env_get(&run_env, o->name);
    } else if (o->kind == G_CALL) {
        v = run_call(o, eval_op(o->a));
    } else if (o->kind == G_CHECK) {
        l = eval_op(o->a);
        r = eval_op(o->b);
        sig = signature(l, r);
        if (!case_covers(o, sig)) {
            guard_exits += 1;
            fprintf(stderr,
                    "  guard t%d on node #%d failed: the signature is %s, the node cached %d "
                    "case(s)\n",
                    id, o->node->id, type_names[sig], o->ncases);
            longjmp(deopt_jump, 1);
        }
        v = l;
    } else {
        l = eval_op(o->a);
        r = eval_op(o->b);
        v = arith(o->node->kind, l, r);
    }
    cached[id] = 1;
    cached_value[id] = v;
    return v;
}

static void run_stmt(struct gstmt *s)
{
    struct value v;
    int i;
    switch (s->kind) { // GCOVR_EXCL_BR_LINE: every statement kind has a case
    case GS_BLOCK:
        for (i = 0; i < s->n; i++) {
            run_stmt(s->kids[i]);
        }
        break;
    case GS_SET:
        env_put(&run_env, s->name, eval_op(s->op));
        break;
    case GS_PRINT:
        v = eval_op(s->op);
        fprint_value(out_stream, v, 0);
        fputc('\n', out_stream);
        break;
    case GS_IF:
        v = eval_op(s->op);
        run_stmt(v.i != 0 ? s->a : s->b);
        break;
    case GS_WHILE:
        for (;;) {
            for (i = s->first_op; i <= s->last_op; i++) {
                cached[i] = 0;
            }
            v = eval_op(s->op);
            if (v.i == 0) {
                break;
            }
            run_stmt(s->a);
        }
        break;
    }
}

static void run_interpreter(struct program *p)
{
    struct env env;
    struct value out;
    int i;
    memset(&env, 0, sizeof(env));
    for (i = 0; i < p->main_body->nchildren; i++) {
        (void)exec_node(p->main_body->children[i], &env, &out);
    }
}

static void stage_run(struct program *p, struct gstmt *root)
{
    FILE *graph_out;
    char chunk[512];
    size_t n;
    fputs("=== stage_run ===\n", stderr);
    graph_out = tmpfile();
    if (graph_out == NULL) { /* GCOVR_EXCL_LINE: a temp file failure is not tested */
        abort(); /* GCOVR_EXCL_LINE: a temp file failure is not tested */
    }
    out_stream = graph_out;
    printing_enabled = 1;
    if (setjmp(deopt_jump) == 0) {
        run_stmt(root);
        fputs("  the graph ran to the end without a failed guard\n", stderr);
    } else {
        fclose(graph_out);
        out_stream = tmpfile();
        if (out_stream == NULL) { /* GCOVR_EXCL_LINE: a temp file failure is not tested */
            abort(); /* GCOVR_EXCL_LINE: a temp file failure is not tested */
        }
        fputs("  the graph is discarded, the node rewrites itself and the interpreter runs\n",
              stderr);
        memset(&run_env, 0, sizeof(run_env));
        print_stream = stdout;
        run_interpreter(p);
    }
    rewind(out_stream);
    while ((n = fread(chunk, 1, sizeof(chunk), out_stream)) > 0) {
        (void)fwrite(chunk, 1, n, stdout);
    }
    fclose(out_stream);
    fprintf(stderr, "  guard exits: %d\n", guard_exits);
    fprintf(stderr, "  G_CALL ops executed by the graph: %d\n", interpreted_calls);
}

/* ------------------------------------------------------------------------------------------
 * The examples: every node tree is built by hand, one builder per example
 * ---------------------------------------------------------------------------------------- */

static struct program *new_program(void)
{
    return allocate(sizeof(struct program));
}

static struct function *add_function(struct program *p, const char *name, const char *param,
                                     struct node *body)
{
    struct function *fn = &p->funcs[p->nfuncs];
    p->nfuncs += 1;
    fn->name = name;
    fn->param = param;
    fn->body = body;
    return fn;
}

static struct function *lookup(struct program *p, const char *name)
{
    int i;
    /* Every call names a function the example defines, so the search always returns early and
     * the loop never runs past its last function. */
    for (i = 0; i < p->nfuncs; i++) { // GCOVR_EXCL_BR_LINE: see above
        if (strcmp(p->funcs[i].name, name) == 0) {
            return &p->funcs[i];
        }
    }
    return NULL; /* GCOVR_EXCL_LINE: every call names a function the example defines */
}

static void link_calls(struct node *n, struct program *p)
{
    int i;
    if (n->kind == N_CALL) {
        n->callee = lookup(p, n->name);
    }
    for (i = 0; i < n->nchildren; i++) {
        if (n->children[i] != NULL) {
            link_calls(n->children[i], p);
        }
    }
}

static struct program *build_hello(void)
{
    struct program *p = new_program();
    struct node *body = node_block();
    block_add(body, node_print(node_string("Hello, world!")));
    p->main_body = body;
    p->warmup = 1;
    return p;
}

static struct program *build_arithmetic(void)
{
    struct program *p = new_program();
    struct node *body = node_block();
    struct node *sum = node_bin(N_ADD, node_int(2), node_int(3));
    struct node *product = node_bin(N_MUL, sum, node_int(4));
    struct node *difference = node_bin(N_SUB, product, node_int(6));
    block_add(body, node_print(difference));
    p->main_body = body;
    p->warmup = 1;
    return p;
}

static struct program *build_branch(void)
{
    struct program *p = new_program();
    struct node *body = node_block();
    struct node *then_block = node_block();
    struct node *else_block = node_block();
    block_add(body, node_set(N_LET, "a", node_int(3)));
    block_add(body, node_set(N_LET, "b", node_int(5)));
    block_add(then_block, node_print(node_var("b")));
    block_add(else_block, node_print(node_var("a")));
    block_add(body, node_if(node_bin(N_LT, node_var("a"), node_var("b")), then_block,
                            else_block));
    p->main_body = body;
    p->warmup = 3;
    return p;
}

static struct program *build_call(void)
{
    struct program *p = new_program();
    struct node *body = node_block();
    struct node *fact_body = node_block();
    struct node *base = node_block();
    block_add(base, node_return(node_int(1)));
    block_add(fact_body, node_if(node_bin(N_LT, node_var("n"), node_int(2)), base, NULL));
    block_add(fact_body,
              node_return(node_bin(N_MUL, node_var("n"),
                                   node_call("fact", node_bin(N_SUB, node_var("n"), node_int(1))))));
    add_function(p, "fact", "n", fact_body);
    block_add(body, node_print(node_call("fact", node_int(5))));
    p->main_body = body;
    p->warmup = 1;
    return p;
}

static struct program *build_loop(void)
{
    struct program *p = new_program();
    struct node *body = node_block();
    struct node *loop = node_block();
    block_add(body, node_set(N_LET, "sum", node_int(0)));
    block_add(body, node_set(N_LET, "i", node_int(1)));
    block_add(loop, node_set(N_ASSIGN, "sum", node_bin(N_ADD, node_var("sum"), node_var("i"))));
    block_add(loop, node_set(N_ASSIGN, "i", node_bin(N_ADD, node_var("i"), node_int(1))));
    block_add(body, node_while(node_bin(N_LT, node_var("i"), node_int(11)), loop));
    block_add(body, node_print(node_var("sum")));
    p->main_body = body;
    p->warmup = 4;
    return p;
}

static struct program *build_rewrite(void)
{
    struct program *p = new_program();
    struct node *body = node_block();
    struct node *inc_body = node_block();
    struct node *twice_body = node_block();
    struct node *above_body = node_block();
    struct node *above_then = node_block();
    struct node *loop = node_block();
    struct node *then_block = node_block();
    struct node *else_block = node_block();
    struct node *if_s = node_block();
    struct node *if_t = node_block();
    block_add(inc_body, node_return(node_bin(N_ADD, node_var("x"), node_int(1))));
    add_function(p, "inc", "x", inc_body);
    block_add(twice_body,
              node_return(node_call("inc", node_call("inc", node_var("x")))));
    add_function(p, "twice", "x", twice_body);
    block_add(above_then, node_return(node_var("i")));
    block_add(above_body, node_if(node_bin(N_LT, node_var("limit"), node_var("i")),
                                  above_then, NULL));
    block_add(above_body,
              node_set(N_ASSIGN, "i", node_bin(N_ADD, node_var("i"), node_int(1))));
    {
        struct node *above = node_block();
        block_add(above, node_set(N_LET, "i", node_int(1)));
        block_add(above, node_while(node_bin(N_LT, node_var("i"), node_int(100)), above_body));
        block_add(above, node_return(node_int(0)));
        add_function(p, "first_above", "limit", above);
    }
    block_add(body, node_set(N_LET, "a", node_call("first_above", node_int(20))));
    block_add(body, node_print(node_var("a")));
    block_add(body, node_print(node_bin(N_ADD, node_var("a"), node_var("a"))));
    block_add(body, node_print(node_bin(N_ADD, node_var("a"), node_var("a"))));
    block_add(body, node_print(node_call("inc", node_int(1))));
    block_add(body, node_print(node_call("inc", node_double(2.5))));
    block_add(body, node_print(node_call("twice", node_int(1))));
    block_add(body, node_set(N_LET, "s", node_string("4.5")));
    block_add(if_s, node_set(N_ASSIGN, "s", node_string("3.5")));
    block_add(body, node_if(node_bin(N_LT, node_var("a"), node_int(100)), if_s, NULL));
    block_add(if_t, node_set(N_ASSIGN, "t", node_int(1)));
    block_add(body, node_set(N_LET, "t", node_int(0)));
    block_add(body, node_if(node_bin(N_LT, node_var("a"), node_int(0)), if_t, NULL));
    block_add(body, node_print(node_var("t")));
    block_add(body, node_print(node_bin(N_ADD, node_int(1), node_var("a"))));
    block_add(body, node_print(node_call("inc", node_var("s"))));
    block_add(body, node_print(node_bin(N_ADD, node_int(1), node_double(2.5))));
    block_add(body, node_print(node_bin(N_ADD, node_int(1), node_string("3.5"))));
    block_add(body, node_set(N_LET, "i", node_int(1)));
    block_add(body, node_set(N_LET, "v", node_int(1)));
    block_add(then_block, node_set(N_ASSIGN, "v", node_double(2.5)));
    block_add(else_block, node_set(N_ASSIGN, "v", node_int(1)));
    block_add(loop, node_if(node_bin(N_LT, node_var("i"), node_int(2)), then_block, else_block));
    block_add(loop, node_set(N_LET, "w", node_bin(N_ADD, node_var("v"), node_int(0))));
    block_add(loop, node_set(N_LET, "u", node_bin(N_ADD, node_var("v"), node_int(0))));
    block_add(loop, node_set(N_ASSIGN, "v", node_bin(N_ADD, node_var("w"), node_var("u"))));
    block_add(loop, node_set(N_ASSIGN, "i", node_bin(N_ADD, node_var("i"), node_int(1))));
    block_add(body, node_while(node_bin(N_LT, node_var("i"), node_int(3)), loop));
    block_add(body, node_print(node_call("inc", node_var("v"))));
    block_add(body, node_print(node_call("first_above", node_int(30))));
    p->main_body = body;
    p->warmup = 6;
    return p;
}

static struct program *build_pe(void)
{
    struct program *p = new_program();
    struct node *body = node_block();
    struct node *classify_body = node_block();
    struct node *then_block = node_block();
    struct node *else_block = node_block();
    block_add(then_block,
              node_return(node_bin(N_MUL, node_bin(N_ADD, node_var("x"), node_int(1)),
                                   node_int(2))));
    block_add(else_block, node_return(node_bin(N_SUB, node_var("x"), node_int(1))));
    block_add(classify_body,
              node_if(node_bin(N_LT, node_var("x"), node_int(10)), then_block, else_block));
    add_function(p, "classify", "x", classify_body);
    block_add(body, node_print(node_call("classify", node_int(3))));
    block_add(body, node_print(node_call("classify", node_double(12.5))));
    block_add(body, node_print(node_call("classify", node_int(3))));
    block_add(body, node_print(node_bin(N_LT, node_int(3), node_int(4))));
    block_add(body, node_print(node_bin(N_LT, node_int(4), node_int(3))));
    p->main_body = body;
    p->warmup = 5;
    return p;
}

/* ------------------------------------------------------------------------------------------
 * main
 * ---------------------------------------------------------------------------------------- */

struct example {
    const char *name;
    struct program *(*build)(void);
};

static const struct example examples[] = {
    { "arithmetic", build_arithmetic },
    { "branch", build_branch },
    { "call", build_call },
    { "hello", build_hello },
    { "loop", build_loop },
    { "pe", build_pe },
    { "rewrite", build_rewrite },
};

int main(int argc, char **argv)
{
    size_t i;
    int found = -1;
    struct program *p;
    print_stream = stdout;
    struct gstmt *root;
    if (argc < 2) {
        fputs("usage: a.out <example> [code.bin]\n", stderr);
        return 2;
    }
    for (i = 0; i < sizeof(examples) / sizeof(examples[0]); i++) {
        if (strcmp(examples[i].name, argv[1]) == 0) {
            found = (int)i;
        }
    }
    if (found < 0) {
        fprintf(stderr, "unknown example: %s\n", argv[1]);
        return 2;
    }
    p = examples[found].build();
    next_node_id = 1;
    for (i = 0; i < (size_t)p->nfuncs; i++) {
        assign_ids(p->funcs[i].body);
    }
    assign_ids(p->main_body);
    link_calls(p->main_body, p);
    for (i = 0; i < (size_t)p->nfuncs; i++) {
        link_calls(p->funcs[i].body, p);
    }
    stage_ast(p);
    stage_specialize(p);
    root = stage_pe(p);
    stage_opt(root);
    stage_run(p, root);
    free_all();
    return 0;
}
