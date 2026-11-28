/*
 * bulfinch: a cut-down copy of Bob Nystrom's Bulfinch, the compiler and VM he wrote while
 * working out how a register machine should pass values around.
 *
 * The compiler never asks an expression where to put its value by "the next free register".
 * Every expression is compiled with a destination the parent chose, and the special
 * destination DISCARD means that nobody wants the result. Whole subtrees then emit nothing,
 * and a call whose result is discarded still reserves one register for it.
 *
 * Functions lay their registers out as [params][locals][temporaries]. Every local is reserved
 * before the first temporary is allocated, because a call argument may declare a local:
 *
 *   foo(2, var a = 3)
 *
 * The 2 is compiled before the declaration is seen, so the compiler has to be two passes: a
 * name resolver assigns every local its register first, and only then does codegen run.
 *
 * When a call runs, the callee's frame begins at the caller's first argument register, so the
 * callee's parameters are the caller's argument slots. The caller's function register sits
 * just below the window, and the CALL's destination can be anywhere below it.
 *
 * Real Bulfinch has no arithmetic, no loops and no print, so the examples use primitive
 * functions (print, add, sub, mul, lt) supplied by this VM, and the expected output still
 * comes from real Lua 5.4 running each program.lua.
 *
 * Usage: ./a.out <example> [code.bin]
 *   Prints the program's output on stdout and the intermediate form after each stage on
 *   stderr. The VM generates no machine code, so code.bin is ignored.
 *
 * Stages:
 *   stage_ast      print the hardcoded expression tree
 *   stage_resolve  assign local indices, flatten upvar chains, mark globals
 *   stage_frame    lay out [params][locals][temporaries] and print register counts
 *   stage_codegen  compile with destinations, DISCARD and the shared call window
 *   stage_run      execute the bytecode and print counters
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_NODES 256
#define MAX_KIDS 12
#define MAX_FUNCS 24
#define MAX_LOCALS 8
#define MAX_UPVARS 12
#define MAX_UVREFS 128
#define MAX_CONSTS 32
#define MAX_CODE 192
#define MAX_TOPS 4
#define MAX_NAMES 32

#define DISCARD (-1)

/* ------------------------------------------------------------------------------------------
 * Upvar references and functions.
 *
 * A Func is what the name resolver fills in: the parameters, every local in declaration
 * order, and the upvars that this function closes over. The register layout is not part of
 * it yet; that belongs to stage_frame.
 * ---------------------------------------------------------------------------------------- */

typedef struct Node Node;
typedef struct Func Func;
typedef struct Code Code;

struct UpvarRef {
    const char *name;
    int is_local; /* 1: a register of the enclosing function, 0: an upvar of it */
    int index;    /* the register or the enclosing upvar slot */
    int slot;     /* this function's own upvar slot, assigned while unwinding */
};

struct Func {
    const char *name;
    int nparams;
    const char *params[MAX_LOCALS];
    int nlocals;
    const char *locals[MAX_LOCALS];
    int nupvars;
    struct UpvarRef *upvars[MAX_UPVARS];
    Func *outer; /* the enclosing function, or NULL at the top level */
    int nested;  /* how many nested functions have been named so far */
};

/* ------------------------------------------------------------------------------------------
 * The expression tree.
 *
 * Bulfinch's parser produces these nodes; the entry builds them by hand. The only node that
 * the real parser does not produce at this commit is N_NUM, because its lexer has strings
 * only, but the compiler's constant pool and bytecode.txt already use numbers.
 * ---------------------------------------------------------------------------------------- */

enum node_kind { N_NUM, N_STR, N_NAME, N_CALL, N_FUNC, N_VAR, N_ASSIGN, N_IF, N_SEQ };

enum scope { SC_UNRESOLVED, SC_LOCAL, SC_UPVAR, SC_GLOBAL };

struct Node {
    int kind;
    long num;
    const char *text;
    Node *a;
    Node *b;
    Node *c;
    Node *kids[MAX_KIDS];
    int nkids;
    int nparams;
    const char *params[MAX_LOCALS];
    Func *func;
    int scope;
    int index;
    struct UpvarRef *upvar;
};

static Node nodes[MAX_NODES];
static int node_count;
static Func funcs[MAX_FUNCS];
static int func_count;
static struct UpvarRef uprefs[MAX_UVREFS];
static int upref_count;

static Node *make_node(int kind)
{
    Node *n = &nodes[node_count++];
    n->kind = kind;
    return n;
}

static Node *make_num(long value)
{
    Node *n = make_node(N_NUM);
    n->num = value;
    return n;
}

static Node *make_str(const char *value)
{
    Node *n = make_node(N_STR);
    n->text = value;
    return n;
}

static Node *make_name(const char *name)
{
    Node *n = make_node(N_NAME);
    n->text = name;
    return n;
}

static Node *make_call(Node *callee)
{
    Node *n = make_node(N_CALL);
    n->a = callee;
    return n;
}

static void call_arg(Node *call, Node *arg)
{
    call->kids[call->nkids++] = arg;
}

static Node *make_seq(void)
{
    return make_node(N_SEQ);
}

static void seq_add(Node *seq, Node *expr)
{
    seq->kids[seq->nkids++] = expr;
}

static Node *make_var(const char *name, Node *value)
{
    Node *n = make_node(N_VAR);
    n->text = name;
    n->a = value;
    return n;
}

static Node *make_assign(const char *name, Node *value)
{
    Node *n = make_node(N_ASSIGN);
    n->text = name;
    n->a = value;
    return n;
}

static Node *make_if(Node *cond, Node *then_arm, Node *else_arm)
{
    Node *n = make_node(N_IF);
    n->a = cond;
    n->b = then_arm;
    n->c = else_arm;
    return n;
}

static Node *make_func(const char *name, Node *body)
{
    Node *n = make_node(N_FUNC);
    n->text = name;
    n->a = body;
    return n;
}

static void func_param(Node *fn, const char *name)
{
    fn->params[fn->nparams++] = name;
}

/* ------------------------------------------------------------------------------------------
 * The examples. Each one is a Bulfinch program: a list of top-level functions, of which
 * main is the one the VM calls. The other top-level functions are the helpers an example
 * needs: fact, inc and emit.
 * ---------------------------------------------------------------------------------------- */

static Node *tops[MAX_TOPS];
static int ntop;

static void add_top(Node *fn)
{
    tops[ntop++] = fn;
}

/* print("Hello, world!") */
static void build_hello(void)
{
    Node *callee = make_name("print");
    Node *arg = make_str("Hello, world!");
    Node *call = make_call(callee);
    Node *main_fn;
    call_arg(call, arg);
    main_fn = make_func("main", call);
    add_top(main_fn);
}

/* print((2 + 3) * 4 - 6), as add, mul and sub calls */
static void build_arithmetic(void)
{
    Node *two = make_num(2);
    Node *three = make_num(3);
    Node *add = make_call(make_name("add"));
    Node *four = make_num(4);
    Node *mul;
    Node *six = make_num(6);
    Node *sub;
    Node *print;
    Node *main_fn;

    call_arg(add, two);
    call_arg(add, three);

    mul = make_call(make_name("mul"));
    call_arg(mul, add);
    call_arg(mul, four);

    sub = make_call(make_name("sub"));
    call_arg(sub, mul);
    call_arg(sub, six);

    print = make_call(make_name("print"));
    call_arg(print, sub);

    main_fn = make_func("main", print);
    add_top(main_fn);
}

/* if lt(a, b) { a = b; print(a) } else { print(a = b) } */
static void build_branch(void)
{
    Node *a = make_var("a", make_num(3));
    Node *b = make_var("b", make_num(5));
    Node *lt = make_call(make_name("lt"));
    Node *then_arm = make_seq();
    Node *assign_then;
    Node *print_then;
    Node *assign_else;
    Node *print_else;
    Node *body = make_seq();
    Node *main_fn;

    call_arg(lt, make_name("a"));
    call_arg(lt, make_name("b"));

    assign_then = make_assign("a", make_name("b"));
    seq_add(then_arm, assign_then);
    print_then = make_call(make_name("print"));
    call_arg(print_then, make_name("a"));
    seq_add(then_arm, print_then);

    assign_else = make_assign("a", make_name("b"));
    print_else = make_call(make_name("print"));
    call_arg(print_else, assign_else);

    seq_add(body, a);
    seq_add(body, b);
    seq_add(body, make_if(lt, then_arm, print_else));

    main_fn = make_func("main", body);
    add_top(main_fn);
}

/* fn fact(n) { if lt(n, 2) { 1 } else { mul(n, fact(sub(n, 1))) } }
 * print(fact(5)) */
static void build_call(void)
{
    Node *lt = make_call(make_name("lt"));
    Node *mul;
    Node *sub;
    Node *recursive;
    Node *one = make_num(1);
    Node *two = make_num(2);
    Node *body;
    Node *fact;
    Node *five = make_num(5);
    Node *main_call;
    Node *main_body;
    Node *main_fn;

    call_arg(lt, make_name("n"));
    call_arg(lt, two);

    sub = make_call(make_name("sub"));
    call_arg(sub, make_name("n"));
    call_arg(sub, one);

    recursive = make_call(make_name("fact"));
    call_arg(recursive, sub);

    mul = make_call(make_name("mul"));
    call_arg(mul, make_name("n"));
    call_arg(mul, recursive);

    body = make_if(lt, one, mul);
    fact = make_func("fact", body);
    func_param(fact, "n");
    add_top(fact);

    main_body = make_call(make_name("print"));
    main_call = make_call(make_name("fact"));
    call_arg(main_call, five);
    call_arg(main_body, main_call);
    main_fn = make_func("main", main_body);
    add_top(main_fn);
}

/* The while loop of the Lua example, written with closures and tail recursion:
 *   var i = 1; var sum = 0
 *   var check = fn() { lt(i, 11) }
 *   var sum_from = fn() {
 *     var advance = fn() { i = add(i, 1) }
 *     if check() { sum = add(sum, i); advance(); sum_from() } else { sum }
 *   }
 *   sum_from()
 *   print(sum)
 */
static void build_loop(void)
{
    Node *one = make_num(1);
    Node *zero = make_num(0);
    Node *eleven = make_num(11);
    Node *i = make_var("i", one);
    Node *sum = make_var("sum", zero);
    Node *lt;
    Node *check_body;
    Node *check;
    Node *check_var;
    Node *advance_assign;
    Node *advance;
    Node *advance_var;
    Node *sum_assign;
    Node *advance_call;
    Node *recurse;
    Node *then_arm;
    Node *sum_read;
    Node *sum_from_body;
    Node *sum_from;
    Node *sum_from_var;
    Node *call_sum_from;
    Node *print;
    Node *main_body;
    Node *main_fn;

    lt = make_call(make_name("lt"));
    call_arg(lt, make_name("i"));
    call_arg(lt, eleven);
    check_body = lt;
    check = make_func("check", check_body);
    check_var = make_var("check", check);

    advance_assign = make_assign("i", make_call(make_name("add")));
    call_arg(advance_assign->a, make_name("i"));
    call_arg(advance_assign->a, make_num(1));
    advance = make_func("advance", advance_assign);
    advance_var = make_var("advance", advance);

    sum_assign = make_assign("sum", make_call(make_name("add")));
    call_arg(sum_assign->a, make_name("sum"));
    call_arg(sum_assign->a, make_name("i"));
    advance_call = make_call(make_name("advance"));
    recurse = make_call(make_name("sum_from"));
    then_arm = make_seq();
    seq_add(then_arm, sum_assign);
    seq_add(then_arm, advance_call);
    seq_add(then_arm, recurse);

    sum_read = make_name("sum");
    sum_from_body = make_seq();
    seq_add(sum_from_body, advance_var);
    seq_add(sum_from_body, make_if(make_call(make_name("check")), then_arm, sum_read));
    sum_from = make_func("sum_from", sum_from_body);
    sum_from_var = make_var("sum_from", sum_from);

    call_sum_from = make_call(make_name("sum_from"));
    print = make_call(make_name("print"));
    call_arg(print, make_name("sum"));

    main_body = make_seq();
    seq_add(main_body, i);
    seq_add(main_body, sum);
    seq_add(main_body, check_var);
    seq_add(main_body, sum_from_var);
    seq_add(main_body, call_sum_from);
    seq_add(main_body, print);

    main_fn = make_func("main", main_body);
    add_top(main_fn);
}

/* Expressions whose value nobody wants: a closure, a call, a string, a number, a name, a
 * global assignment and an if, each in a non-final position. A discarded name or number emits
 * nothing at all, a discarded call still reserves its result slot, and a global assignment
 * compiles nothing, as in the real Compiler (it has no branch for globals). */
static void build_discard(void)
{
    Node *local_a;
    Node *never;
    Node *never_call;
    Node *discarded_fn;
    Node *discarded_call;
    Node *discarded_str;
    Node *discarded_num;
    Node *discarded_name;
    Node *discarded_assign;
    Node *lt;
    Node *taken;
    Node *not_taken;
    Node *discarded_if;
    Node *last;
    Node *body = make_seq();
    Node *main_fn;

    local_a = make_var("a", make_num(1));
    discarded_num = make_num(7);
    discarded_name = make_name("a");
    discarded_assign = make_assign("unused", make_str("ignored"));

    never_call = make_call(make_name("print"));
    call_arg(never_call, make_str("never"));
    never = make_func("never", never_call);
    discarded_fn = never;

    discarded_call = make_call(make_name("print"));
    call_arg(discarded_call, make_str("a"));
    discarded_str = make_str("ignored");

    lt = make_call(make_name("lt"));
    call_arg(lt, make_num(1));
    call_arg(lt, make_num(2));
    taken = make_call(make_name("print"));
    call_arg(taken, make_str("taken"));
    not_taken = make_call(make_name("print"));
    call_arg(not_taken, make_str("not taken"));
    discarded_if = make_if(lt, taken, not_taken);

    last = make_call(make_name("print"));
    call_arg(last, make_str("b"));

    seq_add(body, local_a);
    seq_add(body, discarded_fn);
    seq_add(body, discarded_call);
    seq_add(body, discarded_str);
    seq_add(body, discarded_num);
    seq_add(body, discarded_name);
    seq_add(body, discarded_assign);
    seq_add(body, discarded_if);
    seq_add(body, last);

    main_fn = make_func("main", body);
    add_top(main_fn);
}

/* A call nested inside a call, with a local declared in argument position:
 *   fn inc(n) { add(n, 1) }
 *   fn emit(v) { print(v) }
 *   fn main() { emit(add(inc(2), var a = 3)) }
 * emit's callee frame starts at main's first argument, and inc returns into the slot that is
 * add's first argument. */
static void build_window(void)
{
    Node *inc_body;
    Node *inc;
    Node *emit_body;
    Node *emit;
    Node *var_a;
    Node *inc_call;
    Node *add;
    Node *emit_call;
    Node *main_fn;

    inc_body = make_call(make_name("add"));
    call_arg(inc_body, make_name("n"));
    call_arg(inc_body, make_num(1));
    inc = make_func("inc", inc_body);
    func_param(inc, "n");
    add_top(inc);

    emit_body = make_call(make_name("print"));
    call_arg(emit_body, make_name("v"));
    emit = make_func("emit", emit_body);
    func_param(emit, "v");
    add_top(emit);

    var_a = make_var("a", make_num(3));
    inc_call = make_call(make_name("inc"));
    call_arg(inc_call, make_num(2));
    add = make_call(make_name("add"));
    call_arg(add, inc_call);
    call_arg(add, var_a);
    emit_call = make_call(make_name("emit"));
    call_arg(emit_call, add);
    main_fn = make_func("main", emit_call);
    add_top(main_fn);
}

struct Example {
    const char *name;
    void (*build)(void);
};

static const struct Example examples[] = {
    {"hello", build_hello},       {"arithmetic", build_arithmetic},
    {"branch", build_branch},     {"call", build_call},
    {"loop", build_loop},         {"discard", build_discard},
    {"window", build_window},
};

/* ------------------------------------------------------------------------------------------
 * stage_ast: print the tree, one node per line, children indented.
 * ---------------------------------------------------------------------------------------- */

static void indent(int depth)
{
    for (int i = 0; i < depth; i++) {
        fprintf(stderr, "  ");
    }
}

static void print_scope(const Node *n)
{
    if (n->scope == SC_LOCAL) {
        fprintf(stderr, " : local r%d", n->index);
    } else if (n->scope == SC_UPVAR) {
        fprintf(stderr, " : upvar u%d", n->upvar->slot);
    } else if (n->scope == SC_GLOBAL) {
        fprintf(stderr, " : global");
    }
}

static void print_tree(const Node *n, int depth)
{
    indent(depth);
    switch (n->kind) { // GCOVR_EXCL_BR_LINE: every node kind has a case
    case N_NUM:
        fprintf(stderr, "num %ld\n", n->num);
        break;
    case N_STR:
        fprintf(stderr, "str \"%s\"\n", n->text);
        break;
    case N_NAME:
        fprintf(stderr, "name %s", n->text);
        print_scope(n);
        fprintf(stderr, "\n");
        break;
    case N_CALL:
        fprintf(stderr, "call\n");
        print_tree(n->a, depth + 1);
        for (int i = 0; i < n->nkids; i++) {
            print_tree(n->kids[i], depth + 1);
        }
        break;
    case N_FUNC:
        fprintf(stderr, "fn %s\n", n->text);
        for (int i = 0; i < n->nparams; i++) {
            indent(depth + 1);
            fprintf(stderr, "param %s\n", n->params[i]);
        }
        print_tree(n->a, depth + 1);
        break;
    case N_VAR:
        fprintf(stderr, "var %s", n->text);
        print_scope(n);
        fprintf(stderr, "\n");
        print_tree(n->a, depth + 1);
        break;
    case N_ASSIGN:
        fprintf(stderr, "assign %s", n->text);
        print_scope(n);
        fprintf(stderr, "\n");
        print_tree(n->a, depth + 1);
        break;
    case N_IF:
        fprintf(stderr, "if\n");
        print_tree(n->a, depth + 1);
        print_tree(n->b, depth + 1);
        print_tree(n->c, depth + 1);
        break;
    case N_SEQ:
        fprintf(stderr, "seq\n");
        for (int i = 0; i < n->nkids; i++) {
            print_tree(n->kids[i], depth + 1);
        }
        break;
    }
}

static void stage_ast(void)
{
    fprintf(stderr, "== stage_ast: the hardcoded expression tree ==\n");
    for (int i = 0; i < ntop; i++) {
        print_tree(tops[i], 0);
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_resolve: Bulfinch's NameResolver.
 *
 * Locals are added in the order the resolver walks the tree, so the parameters come first and
 * each var declaration adds its name when it is visited. A name that is not a local looks
 * outward; every function between the use and the declaration gets an upvar entry, which is
 * how a closure reaches a variable that belongs to a grandparent. A name that no function
 * owns is a global.
 * ---------------------------------------------------------------------------------------- */

static Func *new_func(const char *name)
{
    Func *f = &funcs[func_count++];
    f->name = name;
    return f;
}

static struct UpvarRef *new_upref(const char *name, int is_local, int index)
{
    struct UpvarRef *u = &uprefs[upref_count++];
    u->name = name;
    u->is_local = is_local;
    u->index = index;
    u->slot = -1;
    return u;
}

static int find_local(const Func *f, const char *name)
{
    for (int i = 0; i < f->nlocals; i++) {
        if (strcmp(f->locals[i], name) == 0) {
            return i;
        }
    }
    return -1;
}

static struct UpvarRef *resolve_name(Node *name, const Func *self, Func *scope);

static void resolve_node(Node *n, Func *self, const char *parent_name);

/* A function literal is compiled for its side effects before its body is resolved, as in the
 * real Compiler: the resolver only names it and gives it an outer scope. */
static void resolve_function(Node *fn, const char *name, Func *outer)
{
    fn->func = new_func(name);
    fn->func->outer = outer;
    fn->func->nparams = fn->nparams;
    for (int i = 0; i < fn->nparams; i++) {
        fn->func->params[i] = fn->params[i];
        fn->func->locals[fn->func->nlocals++] = fn->params[i];
    }
    resolve_node(fn->a, fn->func, name);
}

static void resolve_node(Node *n, Func *self, const char *parent_name)
{
    switch (n->kind) { // GCOVR_EXCL_BR_LINE: every node kind has a case
    case N_NUM:
    case N_STR:
        break;
    case N_NAME:
        resolve_name(n, self, self);
        break;
    case N_CALL:
        resolve_node(n->a, self, parent_name);
        for (int i = 0; i < n->nkids; i++) {
            resolve_node(n->kids[i], self, parent_name);
        }
        break;
    case N_FUNC: {
        char *name = NULL;
        char buffer[MAX_NAMES];
        int order = self->nested++;
        snprintf(buffer, sizeof buffer, "%s:%d", parent_name, order);
        name = malloc(strlen(buffer) + 1);
        if (name == NULL) { // GCOVR_EXCL_BR_LINE: out of memory is not an example
            abort();         /* GCOVR_EXCL_LINE: out of memory is not an example */
        }
        strcpy(name, buffer);
        n->text = name;
        resolve_function(n, name, self);
        break;
    }
    case N_VAR:
        n->scope = SC_LOCAL;
        n->index = self->nlocals;
        self->locals[self->nlocals++] = n->text;
        resolve_node(n->a, self, parent_name);
        break;
    case N_ASSIGN:
        resolve_name(n, self, self);
        resolve_node(n->a, self, parent_name);
        break;
    case N_IF:
        resolve_node(n->a, self, parent_name);
        resolve_node(n->b, self, parent_name);
        resolve_node(n->c, self, parent_name);
        break;
    case N_SEQ:
        for (int i = 0; i < n->nkids; i++) {
            resolve_node(n->kids[i], self, parent_name);
        }
        break;
    }
}

/* The real resolver returns an UpvarRef that describes where the name was found, and every
 * function on the way back adds that ref to its own upvar list. `scope` is the function being
 * searched, and `self` is the one whose name is being resolved. */
static struct UpvarRef *resolve_name(Node *name, const Func *self, Func *scope)
{
    int local;
    struct UpvarRef *up;

    if (scope == NULL) {
        name->scope = SC_GLOBAL;
        return NULL;
    }

    local = find_local(scope, name->text);
    if (local != -1) {
        if (scope == self) {
            name->scope = SC_LOCAL;
            name->index = local;
        }
        return new_upref(name->text, 1, local);
    }

    up = resolve_name(name, self, scope->outer);
    if (up == NULL) {
        return NULL;
    }

    up->slot = scope->nupvars;
    scope->upvars[scope->nupvars++] = up;

    if (scope == self) {
        name->scope = SC_UPVAR;
        name->upvar = up;
    }
    return new_upref(name->text, 0, up->slot);
}

static void print_func_info(const Func *f)
{
    fprintf(stderr, "fn %s\n  params:", f->name);
    for (int i = 0; i < f->nparams; i++) {
        fprintf(stderr, " %s", f->params[i]);
    }
    fprintf(stderr, "\n  locals:");
    for (int i = f->nparams; i < f->nlocals; i++) {
        fprintf(stderr, " %d:%s", i, f->locals[i]);
    }
    fprintf(stderr, "\n  upvars:");
    for (int i = 0; i < f->nupvars; i++) {
        const struct UpvarRef *u = f->upvars[i];
        fprintf(stderr, " u%d:%s<-", i, u->name);
        if (u->is_local) {
            fprintf(stderr, "r%d", u->index);
        } else {
            fprintf(stderr, "u%d", u->index);
        }
    }
    fprintf(stderr, "\n");
}

static void print_resolved_func(const Node *fn)
{
    print_func_info(fn->func);
}

static void collect_funcs(const Node *n)
{
    switch (n->kind) { // GCOVR_EXCL_BR_LINE: every node kind has a case
    case N_FUNC:
        print_resolved_func(n);
        collect_funcs(n->a);
        break;
    case N_CALL:
        collect_funcs(n->a);
        for (int i = 0; i < n->nkids; i++) {
            collect_funcs(n->kids[i]);
        }
        break;
    case N_VAR:
    case N_ASSIGN:
        collect_funcs(n->a);
        break;
    case N_IF:
        collect_funcs(n->a);
        collect_funcs(n->b);
        collect_funcs(n->c);
        break;
    case N_SEQ:
        for (int i = 0; i < n->nkids; i++) {
            collect_funcs(n->kids[i]);
        }
        break;
    case N_NUM:
    case N_STR:
    case N_NAME:
        break;
    }
}

static void stage_resolve(void)
{
    fprintf(stderr, "== stage_resolve: locals in declaration order, upvar chains flattened ==\n");
    for (int i = 0; i < ntop; i++) {
        resolve_function(tops[i], tops[i]->text, NULL);
    }
    fprintf(stderr, "functions:\n");
    for (int i = 0; i < ntop; i++) {
        collect_funcs(tops[i]);
    }
    fprintf(stderr, "tree:\n");
    for (int i = 0; i < ntop; i++) {
        print_tree(tops[i], 0);
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_frame and stage_codegen: the compiler.
 *
 * Registers are [params][locals][temporaries]. The params are the first locals. Every local
 * is reserved before the first temporary, so mUsedRegisters starts at the local count. push
 * allocates a temporary at the top of the window and pop releases it; the function's register
 * count is the high-water mark. Every expression is compiled into a destination its parent
 * chose, and DISCARD (-1) means the value is not wanted.
 * ---------------------------------------------------------------------------------------- */

enum opcode {
    OP_CONSTANT,
    OP_MOVE,
    OP_CALL,
    OP_RETURN,
    OP_JUMP,
    OP_JUMP_IF_FALSE,
    OP_LOAD_GLOBAL,
    OP_LOAD_UPVAR,
    OP_STORE_UPVAR,
    OP_CLOSURE,
    OP_ADD_UPVAR,
    OP_ADD_OUTER_UPVAR,
};

enum const_kind { K_NUM, K_STR, K_CODE };

struct Constant {
    int kind;
    long num;
    const char *str;
    Code *code;
};

struct Ins {
    int op;
    int a;
    int b;
    int c;
    int discarded; /* a CALL whose destination was DISCARD, kept for the dump */
};

struct Code {
    const char *name;
    Func *func;
    struct Constant consts[MAX_CONSTS];
    int nconst;
    struct Ins ins[MAX_CODE];
    int ncode;
    int num_registers;
};

static Code codes[MAX_FUNCS];
static int code_count;

typedef struct {
    Code *code;
    int used;
} Compiler;

static Code *new_code(Func *func, const char *name)
{
    Code *c = &codes[code_count++];
    c->func = func;
    c->name = name;
    c->num_registers = func->nlocals;
    return c;
}

static int push(Compiler *c)
{
    c->used++;
    if (c->used > c->code->num_registers) {
        c->code->num_registers = c->used;
    }
    return c->used - 1;
}

static void pop(Compiler *c)
{
    c->used--;
}

static int add_const_num(Code *code, long value)
{
    int index = code->nconst++;
    code->consts[index].kind = K_NUM;
    code->consts[index].num = value;
    return index;
}

static int add_const_str(Code *code, const char *value)
{
    int index = code->nconst++;
    code->consts[index].kind = K_STR;
    code->consts[index].str = value;
    return index;
}

static int add_const_code(Code *code, Code *child)
{
    int index = code->nconst++;
    code->consts[index].kind = K_CODE;
    code->consts[index].code = child;
    return index;
}

static void emit(Compiler *c, int op, int a, int b, int d)
{
    struct Ins *ins = &c->code->ins[c->code->ncode++];
    ins->op = op;
    ins->a = a;
    ins->b = b;
    ins->c = d;
}

static int start_jump(Compiler *c)
{
    int at = c->code->ncode;
    emit(c, OP_JUMP, 0, 0, 0);
    return at;
}

static void patch_jump(Compiler *c, int at)
{
    c->code->ins[at].op = OP_JUMP;
    c->code->ins[at].a = c->code->ncode - at - 1;
}

static void patch_jump_if_false(Compiler *c, int at, int cond)
{
    c->code->ins[at].op = OP_JUMP_IF_FALSE;
    c->code->ins[at].a = cond;
    c->code->ins[at].b = c->code->ncode - at - 1;
}

static void gen(Compiler *c, Node *n, int dest);

static Code *compile_function(Node *fn)
{
    Code *code = new_code(fn->func, fn->func->name);
    Compiler c;
    int result;

    c.code = code;
    c.used = fn->func->nlocals;
    result = push(&c);
    gen(&c, fn->a, result);
    emit(&c, OP_RETURN, result, 0, 0);
    pop(&c);
    return code;
}

static void gen_call(Compiler *c, Node *n, int dest)
{
    int discarded = (dest == DISCARD);
    int result = discarded ? push(c) : dest;
    int fn = push(c);
    int args[MAX_KIDS];

    gen(c, n->a, fn);
    for (int i = 0; i < n->nkids; i++) {
        args[i] = push(c);
        gen(c, n->kids[i], args[i]);
    }
    emit(c, OP_CALL, result, fn, n->nkids);
    c->code->ins[c->code->ncode - 1].discarded = discarded;
    for (int i = 0; i < n->nkids; i++) {
        pop(c);
    }
    pop(c);
    if (discarded) {
        pop(c);
    }
}

static void gen(Compiler *c, Node *n, int dest)
{
    switch (n->kind) { // GCOVR_EXCL_BR_LINE: every node kind has a case
    case N_NUM:
        if (dest == DISCARD) {
            return;
        }
        emit(c, OP_CONSTANT, add_const_num(c->code, n->num), dest, 0);
        break;
    case N_STR:
        if (dest == DISCARD) {
            return;
        }
        emit(c, OP_CONSTANT, add_const_str(c->code, n->text), dest, 0);
        break;
    case N_NAME:
        if (dest == DISCARD) {
            return;
        }
        if (n->scope == SC_LOCAL) {
            emit(c, OP_MOVE, n->index, dest, 0);
        } else if (n->scope == SC_UPVAR) {
            emit(c, OP_LOAD_UPVAR, n->upvar->slot, dest, 0);
        } else {
            emit(c, OP_LOAD_GLOBAL, add_const_str(c->code, n->text), dest, 0);
        }
        break;
    case N_VAR:
        gen(c, n->a, n->index);
        if (dest != DISCARD) {
            emit(c, OP_MOVE, n->index, dest, 0);
        }
        break;
    case N_ASSIGN:
        if (n->scope == SC_LOCAL) {
            gen(c, n->a, n->index);
            if (dest != DISCARD) {
                emit(c, OP_MOVE, n->index, dest, 0);
            }
        } else if (n->scope == SC_UPVAR) {
            int reg = dest;
            if (reg == DISCARD) {
                reg = push(c);
            }
            gen(c, n->a, reg);
            emit(c, OP_STORE_UPVAR, n->upvar->slot, reg, 0);
            if (dest == DISCARD) {
                pop(c);
            }
        }
        break;
    case N_CALL:
        gen_call(c, n, dest);
        break;
    case N_FUNC: {
        Code *child;
        int index;
        if (dest == DISCARD) {
            return;
        }
        child = compile_function(n);
        index = add_const_code(c->code, child);
        emit(c, OP_CLOSURE, index, dest, 0);
        for (int i = 0; i < n->func->nupvars; i++) {
            struct UpvarRef *u = n->func->upvars[i];
            if (u->is_local) {
                emit(c, OP_ADD_UPVAR, u->index, 0, 0);
            } else {
                emit(c, OP_ADD_OUTER_UPVAR, u->index, 0, 0);
            }
        }
        break;
    }
    case N_IF: {
        int cond = dest;
        int jump_to_else;
        int jump_over_else;
        /* The real compiler passes the destination down as the condition register, which
         * breaks for a discarded if. Here a discarded if tests a temporary instead. */
        if (cond == DISCARD) {
            cond = push(c);
        }
        gen(c, n->a, cond);
        jump_to_else = start_jump(c);
        gen(c, n->b, dest);
        jump_over_else = start_jump(c);
        patch_jump_if_false(c, jump_to_else, cond);
        gen(c, n->c, dest);
        patch_jump(c, jump_over_else);
        if (dest == DISCARD) {
            pop(c);
        }
        break;
    }
    case N_SEQ:
        for (int i = 0; i < n->nkids; i++) {
            gen(c, n->kids[i], i == n->nkids - 1 ? dest : DISCARD);
        }
        break;
    }
}

static const char *const op_names[] = {
    "CONSTANT", "MOVE",     "CALL",           "RETURN",       "JUMP",
    "JUMP_IF_FALSE", "LOAD_GLOBAL", "LOAD_UPVAR", "STORE_UPVAR", "CLOSURE",
    "ADD_UPVAR", "ADD_OUTER_UPVAR",
};

static void print_const(const struct Constant *k)
{
    switch (k->kind) { // GCOVR_EXCL_BR_LINE: every constant kind has a case
    case K_NUM:
        fprintf(stderr, "%ld", k->num);
        break;
    case K_STR:
        fprintf(stderr, "\"%s\"", k->str);
        break;
    case K_CODE:
        fprintf(stderr, "<fn %s>", k->code->name);
        break;
    }
}

static void reg_name(char *buf, size_t size, const Code *code, int reg)
{
    if (reg < code->func->nlocals) {
        snprintf(buf, size, "r%d (%s)", reg, code->func->locals[reg]);
    } else {
        snprintf(buf, size, "r%d", reg);
    }
}

/* stage_frame prints the layout, one function at a time. The count of temporaries is the
 * function's register count minus its locals, which is where the high-water mark landed. */
static void print_frames(const Code *code)
{
    fprintf(stderr, "fn %s  params %d  locals %d  registers %d\n", code->name,
            code->func->nparams, code->func->nlocals, code->num_registers);
    for (int i = 0; i < code->func->nlocals; i++) {
        fprintf(stderr, "  r%-2d %-10s %s\n", i, code->func->locals[i],
                i < code->func->nparams ? "param" : "local");
    }
    for (int i = code->func->nlocals; i < code->num_registers; i++) {
        fprintf(stderr, "  r%-2d <temp>\n", i);
    }
    for (int i = 0; i < code->nconst; i++) {
        if (code->consts[i].kind == K_CODE) {
            print_frames(code->consts[i].code);
        }
    }
}

static void stage_frame(void)
{
    fprintf(stderr, "== stage_frame: [params][locals][temporaries], locals reserved first ==\n");
    for (int i = 0; i < ntop; i++) {
        print_frames(&codes[i]);
    }
}

static void print_ins(const Code *code, int at)
{
    const struct Ins *ins = &code->ins[at];
    const char *name = op_names[ins->op];
    char ra[32];
    char rb[32];
    char rc[32];

    reg_name(ra, sizeof ra, code, ins->a);
    reg_name(rb, sizeof rb, code, ins->b);
    reg_name(rc, sizeof rc, code, ins->b + 1);
    switch (ins->op) { // GCOVR_EXCL_BR_LINE: every opcode has a case
    case OP_CONSTANT:
        fprintf(stderr, "%-14s %d (", name, ins->a);
        print_const(&code->consts[ins->a]);
        fprintf(stderr, ") -> %s\n", rb);
        break;
    case OP_MOVE:
        fprintf(stderr, "%-14s %s -> %s\n", name, ra, rb);
        break;
    case OP_CALL:
        fprintf(stderr, "%-14s %s <- %s, %d arg%s", name, ra, rb, ins->c,
                ins->c == 1 ? "" : "s");
        if (ins->discarded) {
            fprintf(stderr, "  [DISCARD: slot %s still reserved]", ra);
        }
        fprintf(stderr, "  [window %s]\n", rc);
        break;
    case OP_RETURN:
        fprintf(stderr, "%-14s %s\n", name, ra);
        break;
    case OP_JUMP:
        fprintf(stderr, "%-14s +%d -> %d\n", name, ins->a, at + ins->a + 1);
        break;
    case OP_JUMP_IF_FALSE:
        fprintf(stderr, "%-14s %s, +%d -> %d\n", name, ra, ins->b, at + ins->b + 1);
        break;
    case OP_LOAD_GLOBAL:
        fprintf(stderr, "%-14s %d (", name, ins->a);
        print_const(&code->consts[ins->a]);
        fprintf(stderr, ") -> %s\n", rb);
        break;
    case OP_LOAD_UPVAR:
        fprintf(stderr, "%-14s u%d (%s) -> %s\n", name, ins->a,
                code->func->upvars[ins->a]->name, rb);
        break;
    case OP_STORE_UPVAR:
        fprintf(stderr, "%-14s u%d (%s) <- %s\n", name, ins->a,
                code->func->upvars[ins->a]->name, rb);
        break;
    case OP_CLOSURE:
        fprintf(stderr, "%-14s %d (", name, ins->a);
        print_const(&code->consts[ins->a]);
        fprintf(stderr, ") -> %s\n", rb);
        break;
    case OP_ADD_UPVAR:
        fprintf(stderr, "  %-12s %s\n", name, ra);
        break;
    case OP_ADD_OUTER_UPVAR:
        fprintf(stderr, "  %-12s u%d (%s)\n", name, ins->a,
                code->func->upvars[ins->a]->name);
        break;
    }
}

static void print_code(const Code *code)
{
    fprintf(stderr, "function %s (%d registers, %d upvars)\n", code->name,
            code->num_registers, code->func->nupvars);
    fprintf(stderr, "constants\n");
    for (int i = 0; i < code->nconst; i++) {
        fprintf(stderr, "  %-3d : ", i);
        print_const(&code->consts[i]);
        fprintf(stderr, "\n");
    }
    fprintf(stderr, "code\n");
    for (int i = 0; i < code->ncode; i++) {
        fprintf(stderr, "  %2d  ", i);
        print_ins(code, i);
    }
    for (int i = 0; i < code->nconst; i++) {
        if (code->consts[i].kind == K_CODE) {
            print_code(code->consts[i].code);
        }
    }
}

static void stage_codegen(void)
{
    fprintf(stderr, "== stage_codegen: every expression has the destination its parent chose ==\n");
    for (int i = 0; i < ntop; i++) {
        print_code(&codes[i]);
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_run: the register VM.
 *
 * The stack is one array of values and a frame is a base index into it. A call puts the
 * callee and its arguments at the top of the caller's window and starts the callee's frame at
 * the first argument, so a callee's register 0 is the caller's first argument slot. RETURN
 * writes the result into the destination named by the caller's CALL, one instruction back.
 *
 * An upvalue is the absolute stack index of a captured register. The real VM closes upvalues
 * when their frame returns; no example returns a closure, so this VM leaves them open.
 * ---------------------------------------------------------------------------------------- */

#define STACK_MAX 256
#define FRAMES_MAX 32
#define CLOSURE_MAX 64
#define GLOBAL_MAX 8

enum value_kind { V_NIL, V_NUM, V_STR, V_CLOSURE };

typedef struct Closure Closure;

struct Value {
    int kind;
    long num;
    const char *str;
    Closure *closure;
};

struct Closure {
    int native; /* -1 for a compiled function, otherwise the primitive id */
    Code *code;
    int nupvals;
    int upvals[MAX_UPVARS];
};

struct Frame {
    Closure *closure;
    Code *code;
    int start;
    int ip;
};

static struct Value stack[STACK_MAX];
static int stack_top;
static struct Frame frames[FRAMES_MAX];
static int depth;
static Closure closures[CLOSURE_MAX];
static int closure_count;

static struct {
    const char *name;
    Closure *closure;
} globals[GLOBAL_MAX];
static int nglobals;

static long instr_count;
static long call_count;
static int deepest;

static struct Value make_nil(void)
{
    struct Value v;
    v.kind = V_NIL;
    v.num = 0;
    v.str = NULL;
    v.closure = NULL;
    return v;
}

static struct Value value_num(long n)
{
    struct Value v = make_nil();
    v.kind = V_NUM;
    v.num = n;
    return v;
}

static Closure *new_closure(void)
{
    Closure *c = &closures[closure_count++];
    c->native = -1;
    c->code = NULL;
    c->nupvals = 0;
    return c;
}

static void add_global(const char *name, Closure *closure)
{
    globals[nglobals].name = name;
    globals[nglobals].closure = closure;
    nglobals++;
}

static Closure *find_global(const char *name)
{
    for (int i = 0; i < nglobals; i++) { // GCOVR_EXCL_BR_LINE: every global an example names is defined above
        if (strcmp(globals[i].name, name) == 0) {
            return globals[i].closure;
        }
    }
    return NULL; // GCOVR_EXCL_LINE: every global an example names is defined above
}

static struct Value native_print(const struct Value *args)
{
    if (args[0].kind == V_NUM) {
        printf("%ld\n", args[0].num);
    } else {
        printf("%s\n", args[0].str);
    }
    return make_nil();
}

static struct Value native_arith(int op, const struct Value *args)
{
    long a = args[0].num;
    long b = args[1].num;
    if (op == 0) {
        return value_num(a + b);
    }
    if (op == 1) {
        return value_num(a - b);
    }
    return value_num(a * b);
}

static struct Value native_lt(const struct Value *args)
{
    return value_num(args[0].num < args[1].num ? 1 : 0);
}

static struct Value call_native(int id, const struct Value *args)
{
    switch (id) { // GCOVR_EXCL_BR_LINE: the ids come from the primitive table above
    case 0:
        return native_print(args);
    case 1:
    case 2:
    case 3:
        return native_arith(id - 1, args);
    default:
        return native_lt(args);
    }
}

static int truthy(struct Value v)
{
    /* The real VM tests for a non-empty string. This VM's conditions are lt calls, which
     * return a number, so nonzero is true and zero is false. */
    return v.num != 0;
}

static void push_frame(Closure *closure, int start)
{
    struct Frame *f = &frames[depth++];
    f->closure = closure;
    f->code = closure->code;
    f->start = start;
    f->ip = 0;
    if (depth > deepest) {
        deepest = depth;
    }
    while (stack_top < start + closure->code->num_registers) {
        stack[stack_top] = make_nil();
        stack_top++;
    }
}

static struct Value load(const struct Frame *f, int reg)
{
    return stack[f->start + reg];
}

static void store(const struct Frame *f, int reg, struct Value v)
{
    stack[f->start + reg] = v;
}

static void stage_run(void)
{
    Closure *main_closure;
    struct Value result;

    fprintf(stderr, "== stage_run: executed instructions, indented by call depth ==\n");

    for (int i = 0; i < ntop; i++) {
        Closure *c = new_closure();
        c->code = &codes[i];
        add_global(codes[i].name, c);
    }
    {
        static Closure natives[5];
        static const char *const names[] = {"print", "add", "sub", "mul", "lt"};
        for (int i = 0; i < 5; i++) {
            natives[i].native = i;
            natives[i].code = NULL;
            natives[i].nupvals = 0;
            add_global(names[i], &natives[i]);
        }
    }

    main_closure = find_global("main");
    push_frame(main_closure, 0);

    for (;;) {
        struct Frame *f = &frames[depth - 1];
        struct Ins ins = f->code->ins[f->ip++];
        instr_count++;
        fprintf(stderr, "%*s%-8s %2d  ", (depth - 1) * 2, "", f->code->name, f->ip - 1);
        print_ins(f->code, f->ip - 1);

        switch (ins.op) { // GCOVR_EXCL_BR_LINE: ADD_UPVAR and ADD_OUTER_UPVAR are consumed by CLOSURE
        case OP_CONSTANT: {
            struct Constant *k = &f->code->consts[ins.a];
            if (k->kind == K_NUM) {
                store(f, ins.b, value_num(k->num));
            } else {
                struct Value v = make_nil();
                v.kind = V_STR;
                v.str = k->str;
                store(f, ins.b, v);
            }
            break;
        }
        case OP_MOVE:
            store(f, ins.b, load(f, ins.a));
            break;
        case OP_CALL: {
            struct Value fn = load(f, ins.b);
            Closure *closure = fn.closure;
            call_count++;
            if (closure->native >= 0) {
                struct Value value = call_native(closure->native, &stack[f->start + ins.b + 1]);
                store(f, ins.a, value);
            } else {
                int start = f->start + ins.b + 1;
                fprintf(stderr, "%*s  -> enter %s: frame r%d..r%d\n", (depth - 1) * 2, "",
                        closure->code->name, start, start + closure->code->num_registers - 1);
                push_frame(closure, start);
            }
            break;
        }
        case OP_RETURN: {
            struct Value value = load(f, ins.a);
            int dest;
            depth--;
            if (depth == 0) {
                fprintf(stderr, "%-8s   -> program result\n", "");
                result = value;
                goto done;
            }
            {
                struct Frame *caller = &frames[depth - 1];
                dest = caller->code->ins[caller->ip - 1].a;
                stack_top = caller->start + caller->code->num_registers;
                stack[caller->start + dest] = value;
                fprintf(stderr, "%-8s   -> caller CALL destination r%d\n", "", dest);
            }
            break;
        }
        case OP_JUMP:
            f->ip += ins.a;
            break;
        case OP_JUMP_IF_FALSE:
            if (!truthy(load(f, ins.a))) {
                f->ip += ins.b;
            }
            break;
        case OP_LOAD_GLOBAL: {
            struct Value v = make_nil();
            Closure *closure = find_global(f->code->consts[ins.a].str);
            // GCOVR_EXCL_START: every global an example names is defined above
            if (closure == NULL) {
                fprintf(stderr, "bulfinch: unknown global %s\n", f->code->consts[ins.a].str);
                abort();
            }
            // GCOVR_EXCL_STOP
            v.kind = V_CLOSURE;
            v.closure = closure;
            store(f, ins.b, v);
            break;
        }
        case OP_LOAD_UPVAR:
            store(f, ins.b, stack[f->closure->upvals[ins.a]]);
            break;
        case OP_STORE_UPVAR:
            stack[f->closure->upvals[ins.a]] = load(f, ins.b);
            break;
        case OP_CLOSURE: {
            Closure *closure = new_closure();
            closure->code = f->code->consts[ins.a].code;
            closure->nupvals = closure->code->func->nupvars;
            for (int i = 0; i < closure->nupvals; i++) {
                struct Ins up = f->code->ins[f->ip++];
                if (up.op == OP_ADD_UPVAR) {
                    closure->upvals[i] = f->start + up.a;
                } else {
                    closure->upvals[i] = f->closure->upvals[up.a];
                }
            }
            {
                struct Value v = make_nil();
                v.kind = V_CLOSURE;
                v.closure = closure;
                store(f, ins.b, v);
            }
            break;
        }
        // GCOVR_EXCL_START: ADD_UPVAR and ADD_OUTER_UPVAR are consumed by CLOSURE
        default:
            abort();
        // GCOVR_EXCL_STOP
        }
    }

done:
    (void)result;
    fprintf(stderr, "== stage_run: counters ==\n");
    fprintf(stderr, "instructions %ld\n", instr_count);
    fprintf(stderr, "calls %ld\n", call_count);
    fprintf(stderr, "deepest frame %d\n", deepest);
    fprintf(stderr, "registers per frame:");
    for (int i = 0; i < ntop; i++) {
        fprintf(stderr, " %s %d", codes[i].name, codes[i].num_registers);
    }
    fprintf(stderr, "\n");
}

/* ------------------------------------------------------------------------------------------
 * Driver.
 * ---------------------------------------------------------------------------------------- */

static const struct Example *find_example(const char *name)
{
    for (size_t i = 0; i < sizeof examples / sizeof examples[0]; i++) {
        if (strcmp(examples[i].name, name) == 0) {
            return &examples[i];
        }
    }
    return NULL;
}

int main(int argc, char **argv)
{
    const struct Example *example;

    if (argc < 2) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }
    example = find_example(argv[1]);
    if (example == NULL) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }

    example->build();

    stage_ast();
    stage_resolve();
    for (int i = 0; i < ntop; i++) {
        compile_function(tops[i]);
    }
    stage_frame();
    stage_codegen();
    stage_run();
    return 0;
}
