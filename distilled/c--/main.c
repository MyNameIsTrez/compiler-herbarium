/*
 * c--: a cut-down version of C--, the portable assembly language of Peyton Jones and Ramsey,
 * pinned to the 2.0 specification and to the Quick C-- compiler.
 *
 * C-- is a language for compiler back ends. It is assembly with procedures, typed local
 * registers, multiple results, a guaranteed tail call (`jump`) and non-local exits (`cut to` a
 * continuation). Its distinguishing half is the run-time interface: the compiler records, for
 * every stopping point, where each live local is (a register or a frame slot), and a front-end
 * runtime uses those stack maps to walk the stack, so one garbage collector or exception system
 * works with every C-- compiler.
 *
 * The stages, in the order in which Quick C-- runs them:
 *
 *   stage_program  the C-- program of the example, hardcoded as an AST and printed as C--
 *   stage_cfg      the control-flow graph of each procedure, whose basic blocks hold RTL
 *                  register-transfer lists and whose control edges are separate (Zipcfg)
 *   stage_frame    frame layout and calling convention, plus the frame data recorded at every
 *                  stopping point: live locations, the stackdata table and continuation blocks
 *   stage_run      run the CFG: activations, calls, jumps, cuts, and a toy collector that walks
 *                  the stack maps at a forced allocation point
 *
 * The program is not parsed: the front end below is the hardcoded form a real front end would
 * hand to C--, and stage_program prints it in C-- syntax. The run stage interprets the CFG
 * instead of selecting instructions, as distilled/ghc does for STG; this entry therefore
 * generates no machine code and writes no code.bin.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_PROC 8
#define MAX_DATA 8
#define MAX_VARS 32
#define MAX_PARAMS 8
#define MAX_EXPR 512
#define MAX_STMT 256
#define MAX_BLOCK 64
#define MAX_CONT 2
#define MAX_ACT 32
#define MAX_CELLS 8
#define CELL_SIZE 8
#define HEAP_BASE 0x10000
#define DATA_BASE 0x20000
#define CONT_BASE 0x30000
#define DATA_STRIDE 64
#define CONT_STRIDE 64
#define MEM_SIZE 0x40000

enum kind { K_BITS32 = 1, K_BITSP = 2 };
enum bop { B_NONE, B_ADD, B_SUB, B_MUL, B_LT, B_EQ };
enum ek { X_CONST, X_VAR, X_DATA, X_CONT, X_BIN, X_LOAD };
enum sk {
    S_LABEL, S_GOTO, S_IF, S_ASSIGN, S_STORE, S_CALL, S_JUMP, S_RETURN, S_CUT, S_CONT
};

struct expr {
    int k;          /* enum ek */
    int val;        /* constant, variable index, data index or continuation index */
    int op;         /* enum bop, for X_BIN */
    int a, b;       /* operand expression indices */
    const char *name; /* X_CONT: the continuation's name */
};

struct stmt {
    int k;              /* enum sk */
    int next;           /* next statement in the chain, -1 at the end */
    int label;          /* S_LABEL and S_GOTO */
    int expr;           /* condition, assignment value, stored value, cut continuation */
    int var;            /* assignment target */
    int addr;           /* store address expression */
    int proc;           /* S_CALL and S_JUMP target */
    int nargs, args[MAX_PARAMS];
    int nres, res[MAX_PARAMS];
    int then_s, else_s; /* S_IF: chains, -1 when empty */
    int body;           /* S_CONT: chain */
    int nparams, params[MAX_PARAMS]; /* S_CONT: parameters */
    const char *name;   /* S_CONT: the continuation's name */
};

struct proc {
    const char *name;
    int prim;               /* a foreign procedure provided by the run-time system */
    int nvars;
    const char *vname[MAX_VARS];
    enum kind vkind[MAX_VARS];
    int nparams;
    int nlabels;
    int nconts;
    int body;               /* first statement of the body, -1 when empty */
};

struct datum {
    const char *name;
    const char *text;
};

struct unit {
    struct proc procs[MAX_PROC];
    int nprocs;
    struct datum data[MAX_DATA];
    int ndata;
    struct expr exprs[MAX_EXPR];
    int nexpr;
    struct stmt stmts[MAX_STMT];
    int nstmt;
};

static struct unit u;

/* ------------------------------------------------------------------ */
/* Building the hardcoded front end                                   */
/* ------------------------------------------------------------------ */

static int new_expr(int k)
{
    int i = u.nexpr++;
    u.exprs[i].k = k;
    return i;
}

static int x_const(int v)
{
    int e = new_expr(X_CONST);
    u.exprs[e].val = v;
    return e;
}

static int x_var(int v)
{
    int e = new_expr(X_VAR);
    u.exprs[e].val = v;
    return e;
}

static int x_data(int d)
{
    int e = new_expr(X_DATA);
    u.exprs[e].val = d;
    return e;
}

static int x_cont(int c, const char *name)
{
    int e = new_expr(X_CONT);
    u.exprs[e].val = c;
    u.exprs[e].name = name;
    return e;
}

static int x_bin(enum bop op, int a, int b)
{
    int e = new_expr(X_BIN);
    u.exprs[e].op = op;
    u.exprs[e].a = a;
    u.exprs[e].b = b;
    return e;
}

static int x_load(int addr)
{
    int e = new_expr(X_LOAD);
    u.exprs[e].a = addr;
    return e;
}

static int new_stmt(int k)
{
    int s = u.nstmt++;
    u.stmts[s].k = k;
    u.stmts[s].next = -1;
    u.stmts[s].then_s = -1;
    u.stmts[s].else_s = -1;
    u.stmts[s].body = -1;
    return s;
}

struct chain {
    int head, tail;
};

static void ch_init(struct chain *c)
{
    c->head = -1;
    c->tail = -1;
}

static void ch_add(struct chain *c, int s)
{
    if (c->head < 0) {
        c->head = s;
    } else {
        u.stmts[c->tail].next = s;
    }
    c->tail = s;
}

static struct chain ch_one(int s)
{
    struct chain c = {s, s};
    return c;
}

struct list {
    int n;
    int item[MAX_PARAMS];
};

static void li(struct list *l, int x)
{
    l->item[l->n++] = x;
}

static struct list no_list(void)
{
    struct list l = {0, {0}};
    return l;
}

static int add_proc(const char *name, int prim)
{
    struct proc *p = &u.procs[u.nprocs];
    p->name = name;
    p->prim = prim;
    p->body = -1;
    return u.nprocs++;
}

static void add_var(struct proc *p, const char *name, enum kind kind)
{
    p->vname[p->nvars] = name;
    p->vkind[p->nvars] = kind;
    p->nvars++;
    p->nparams++;
}

static void add_local(struct proc *p, const char *name, enum kind kind)
{
    p->vname[p->nvars] = name;
    p->vkind[p->nvars] = kind;
    p->nvars++;
}

static int add_label(struct proc *p)
{
    return p->nlabels++;
}

static void add_data(const char *name, const char *text)
{
    u.data[u.ndata].name = name;
    u.data[u.ndata].text = text;
    u.ndata++;
}

static int s_label(int label)
{
    int s = new_stmt(S_LABEL);
    u.stmts[s].label = label;
    return s;
}

static int s_goto(int label)
{
    int s = new_stmt(S_GOTO);
    u.stmts[s].label = label;
    return s;
}

static int s_if(int cond, struct chain then_s, struct chain else_s)
{
    int s = new_stmt(S_IF);
    u.stmts[s].expr = cond;
    u.stmts[s].then_s = then_s.head;
    u.stmts[s].else_s = else_s.head;
    return s;
}

static int s_assign(int var, int value)
{
    int s = new_stmt(S_ASSIGN);
    u.stmts[s].var = var;
    u.stmts[s].expr = value;
    return s;
}

static int s_store(int addr, int value)
{
    int s = new_stmt(S_STORE);
    u.stmts[s].addr = addr;
    u.stmts[s].expr = value;
    return s;
}

static int s_call(int proc, struct list args, struct list res)
{
    int s = new_stmt(S_CALL);
    u.stmts[s].proc = proc;
    u.stmts[s].nargs = args.n;
    u.stmts[s].nres = res.n;
    for (int i = 0; i < args.n; i++) {
        u.stmts[s].args[i] = args.item[i];
    }
    for (int i = 0; i < res.n; i++) {
        u.stmts[s].res[i] = res.item[i];
    }
    return s;
}

static int s_jump(int proc, struct list args)
{
    int s = new_stmt(S_JUMP);
    u.stmts[s].proc = proc;
    u.stmts[s].nargs = args.n;
    for (int i = 0; i < args.n; i++) {
        u.stmts[s].args[i] = args.item[i];
    }
    return s;
}

static int s_return(struct list values)
{
    int s = new_stmt(S_RETURN);
    u.stmts[s].nargs = values.n;
    for (int i = 0; i < values.n; i++) {
        u.stmts[s].args[i] = values.item[i];
    }
    return s;
}

static int s_cut(int cont, struct list args)
{
    int s = new_stmt(S_CUT);
    u.stmts[s].expr = cont;
    u.stmts[s].nargs = args.n;
    for (int i = 0; i < args.n; i++) {
        u.stmts[s].args[i] = args.item[i];
    }
    return s;
}

static int s_cont(int index, const char *name, struct list params, struct chain body)
{
    int s = new_stmt(S_CONT);
    u.stmts[s].expr = index;
    u.stmts[s].name = name;
    u.stmts[s].nparams = params.n;
    for (int i = 0; i < params.n; i++) {
        u.stmts[s].params[i] = params.item[i];
    }
    u.stmts[s].body = body.head;
    return s;
}

/* ------------------------------------------------------------------ */
/* The examples                                                       */
/* ------------------------------------------------------------------ */

static void example_hello(void)
{
    struct chain body;

    add_data("hello", "Hello, world!\n");
    add_proc("print_string", 1);
    int m = add_proc("main", 0);
    struct proc *p = &u.procs[m];
    struct list args = no_list();

    li(&args, x_data(0));
    ch_init(&body);
    ch_add(&body, s_call(0, args, no_list()));
    ch_add(&body, s_return(no_list()));
    p->body = body.head;
}

static void example_arithmetic(void)
{
    struct chain body;
    struct list args = no_list();

    add_proc("print_int", 1);
    int m = add_proc("main", 0);
    struct proc *p = &u.procs[m];
    add_local(p, "x", K_BITS32);
    ch_init(&body);
    ch_add(&body, s_assign(0, x_bin(B_SUB,
                                    x_bin(B_MUL, x_bin(B_ADD, x_const(2), x_const(3)),
                                          x_const(4)),
                                    x_const(6))));
    li(&args, x_var(0));
    ch_add(&body, s_call(0, args, no_list()));
    ch_add(&body, s_return(no_list()));
    p->body = body.head;
}

static void example_branch(void)
{
    struct chain body, then_s, else_s;
    struct list args = no_list();

    add_proc("print_int", 1);
    int m = add_proc("main", 0);
    struct proc *p = &u.procs[m];
    add_local(p, "a", K_BITS32);
    add_local(p, "b", K_BITS32);
    ch_init(&body);
    ch_add(&body, s_assign(0, x_const(3)));
    ch_add(&body, s_assign(1, x_const(5)));
    li(&args, x_var(1));
    then_s = ch_one(s_call(0, args, no_list()));
    ch_init(&else_s);
    args.n = 0;
    li(&args, x_var(0));
    ch_add(&else_s, s_call(0, args, no_list()));
    ch_add(&body, s_if(x_bin(B_LT, x_var(0), x_var(1)), then_s, else_s));
    ch_add(&body, s_return(no_list()));
    p->body = body.head;
}

static void example_call(void)
{
    struct chain body, then_s, else_s;
    struct list args = no_list(), res = no_list();

    add_proc("print_int", 1);
    int f = add_proc("fact", 0);
    struct proc *p = &u.procs[f];
    add_var(p, "n", K_BITS32);
    add_local(p, "r", K_BITS32);
    add_local(p, "m", K_BITS32);

    ch_init(&then_s);
    li(&args, x_const(1));
    ch_add(&then_s, s_return(args));

    ch_init(&else_s);
    args.n = 0;
    li(&args, x_bin(B_SUB, x_var(0), x_const(1)));
    ch_add(&else_s, s_assign(2, args.item[0]));
    args.n = 0;
    li(&args, x_var(2));
    li(&res, 1);
    ch_add(&else_s, s_call(f, args, res));
    ch_add(&else_s, s_assign(1, x_bin(B_MUL, x_var(0), x_var(1))));
    args.n = 0;
    li(&args, x_var(1));
    ch_add(&else_s, s_return(args));

    ch_init(&body);
    ch_add(&body, s_if(x_bin(B_LT, x_var(0), x_const(2)), then_s, else_s));
    p->body = body.head;

    int m = add_proc("main", 0);
    p = &u.procs[m];
    add_local(p, "r", K_BITS32);
    ch_init(&body);
    args.n = 0;
    res.n = 0;
    li(&args, x_const(5));
    li(&res, 0);
    ch_add(&body, s_call(f, args, res));
    args.n = 0;
    li(&args, x_var(0));
    ch_add(&body, s_call(0, args, no_list()));
    ch_add(&body, s_return(no_list()));
    p->body = body.head;
}

static void example_loop(void)
{
    struct chain body;
    struct list args = no_list(), res = no_list();

    add_proc("print_int", 1);
    int f = add_proc("sum_from", 0);
    struct proc *p = &u.procs[f];
    add_var(p, "i", K_BITS32);
    add_var(p, "acc", K_BITS32);
    ch_init(&body);
    args.n = 0;
    li(&args, x_var(1));
    ch_add(&body, s_if(x_bin(B_EQ, x_var(0), x_const(11)),
                       ch_one(s_return(args)), (struct chain){-1, -1}));
    args.n = 0;
    li(&args, x_bin(B_ADD, x_var(0), x_const(1)));
    li(&args, x_bin(B_ADD, x_var(1), x_var(0)));
    ch_add(&body, s_jump(f, args));
    p->body = body.head;

    int m = add_proc("main", 0);
    p = &u.procs[m];
    add_local(p, "total", K_BITS32);
    ch_init(&body);
    args.n = 0;
    res.n = 0;
    li(&args, x_const(1));
    li(&args, x_const(0));
    li(&res, 0);
    ch_add(&body, s_call(f, args, res));
    args.n = 0;
    li(&args, x_var(0));
    ch_add(&body, s_call(0, args, no_list()));
    ch_add(&body, s_return(no_list()));
    p->body = body.head;
}

static void example_gc(void)
{
    struct chain body, then_s, else_s;
    struct list args = no_list(), res = no_list();
    int loop, more, done, b, s, m;

    add_proc("print_int", 1);
    add_proc("alloc", 1);

    b = add_proc("build", 0);
    struct proc *p = &u.procs[b];
    loop = add_label(p);
    more = add_label(p);
    done = add_label(p);
    add_var(p, "n", K_BITS32);
    add_local(p, "head", K_BITSP);
    add_local(p, "g", K_BITSP);
    add_local(p, "p", K_BITSP);
    add_local(p, "len", K_BITS32);
    add_local(p, "i", K_BITS32);
    ch_init(&body);
    ch_add(&body, s_assign(1, x_const(0)));
    ch_add(&body, s_assign(4, x_const(0)));
    ch_add(&body, s_assign(5, x_const(0)));
    ch_add(&body, s_label(loop));
    ch_init(&then_s);
    ch_add(&then_s, s_goto(done));
    ch_init(&else_s);
    ch_add(&else_s, s_goto(more));
    ch_add(&body, s_if(x_bin(B_EQ, x_var(5), x_var(0)), then_s, else_s));
    ch_add(&body, s_label(more));
    res.n = 0;
    li(&res, 2);
    ch_add(&body, s_call(1, no_list(), res));
    ch_add(&body, s_store(x_var(2), x_var(5)));
    ch_add(&body, s_store(x_bin(B_ADD, x_var(2), x_const(4)), x_const(0)));
    res.n = 0;
    li(&res, 3);
    ch_add(&body, s_call(1, no_list(), res));
    ch_add(&body, s_store(x_var(3), x_var(5)));
    ch_add(&body, s_store(x_bin(B_ADD, x_var(3), x_const(4)), x_var(1)));
    ch_add(&body, s_assign(1, x_var(3)));
    ch_add(&body, s_assign(4, x_bin(B_ADD, x_var(4), x_const(1))));
    ch_add(&body, s_assign(5, x_bin(B_ADD, x_var(5), x_const(1))));
    ch_add(&body, s_goto(loop));
    ch_add(&body, s_label(done));
    args.n = 0;
    li(&args, x_var(1));
    li(&args, x_var(4));
    ch_add(&body, s_return(args));
    p->body = body.head;

    s = add_proc("sum", 0);
    p = &u.procs[s];
    loop = add_label(p);
    more = add_label(p);
    done = add_label(p);
    add_var(p, "p", K_BITSP);
    add_local(p, "s", K_BITS32);
    ch_init(&body);
    ch_add(&body, s_assign(1, x_const(0)));
    ch_add(&body, s_label(loop));
    ch_init(&then_s);
    ch_add(&then_s, s_goto(done));
    ch_init(&else_s);
    ch_add(&else_s, s_goto(more));
    ch_add(&body, s_if(x_bin(B_EQ, x_var(0), x_const(0)), then_s, else_s));
    ch_add(&body, s_label(more));
    ch_add(&body, s_assign(1, x_bin(B_ADD, x_var(1), x_load(x_var(0)))));
    ch_add(&body, s_assign(0, x_load(x_bin(B_ADD, x_var(0), x_const(4)))));
    ch_add(&body, s_goto(loop));
    ch_add(&body, s_label(done));
    args.n = 0;
    li(&args, x_var(1));
    ch_add(&body, s_return(args));
    p->body = body.head;

    m = add_proc("main", 0);
    p = &u.procs[m];
    add_local(p, "l", K_BITSP);
    add_local(p, "total", K_BITS32);
    add_local(p, "count", K_BITS32);
    ch_init(&body);
    args.n = 0;
    res.n = 0;
    li(&args, x_const(6));
    li(&res, 0);
    li(&res, 2);
    ch_add(&body, s_call(b, args, res));
    args.n = 0;
    res.n = 0;
    li(&args, x_var(0));
    li(&res, 1);
    ch_add(&body, s_call(s, args, res));
    args.n = 0;
    li(&args, x_var(1));
    ch_add(&body, s_call(0, args, no_list()));
    args.n = 0;
    li(&args, x_var(2));
    ch_add(&body, s_call(0, args, no_list()));
    ch_add(&body, s_return(no_list()));
    p->body = body.head;
}

static void example_cut(void)
{
    struct chain body, handler;
    struct list args = no_list(), res = no_list();
    int t, mid, o, a, m, x;

    add_proc("print_int", 1);
    add_proc("print_string", 1);
    add_data("bad", "unreachable\n");
    add_data("unwound", "unwound\n");

    t = add_proc("thrower", 0);
    add_var(&u.procs[t], "k", K_BITSP);
    ch_init(&body);
    li(&args, x_const(7));
    ch_add(&body, s_cut(x_var(0), args));
    u.procs[t].body = body.head;

    mid = add_proc("middle", 0);
    add_var(&u.procs[mid], "k", K_BITSP);
    ch_init(&body);
    args.n = 0;
    li(&args, x_var(0));
    ch_add(&body, s_call(t, args, no_list()));
    args.n = 0;
    li(&args, x_data(0));
    ch_add(&body, s_call(1, args, no_list()));
    ch_add(&body, s_return(no_list()));
    u.procs[mid].body = body.head;

    o = add_proc("outer", 0);
    add_var(&u.procs[o], "k", K_BITSP);
    ch_init(&body);
    args.n = 0;
    li(&args, x_var(0));
    ch_add(&body, s_call(mid, args, no_list()));
    args.n = 0;
    li(&args, x_data(0));
    ch_add(&body, s_call(1, args, no_list()));
    ch_add(&body, s_return(no_list()));
    u.procs[o].body = body.head;

    a = add_proc("add1", 0);
    add_var(&u.procs[a], "x", K_BITS32);
    ch_init(&body);
    args.n = 0;
    li(&args, x_bin(B_ADD, x_var(0), x_const(1)));
    ch_add(&body, s_return(args));
    u.procs[a].body = body.head;

    m = add_proc("main", 0);
    add_local(&u.procs[m], "r", K_BITS32);
    add_local(&u.procs[m], "k", K_BITSP);
    add_local(&u.procs[m], "x", K_BITS32);
    u.procs[m].nconts = 1;
    x = 2;
    ch_init(&handler);
    args.n = 0;
    li(&args, x_data(1));
    ch_add(&handler, s_call(1, args, no_list()));
    args.n = 0;
    li(&args, x_var(x));
    ch_add(&handler, s_call(0, args, no_list()));
    ch_add(&handler, s_return(no_list()));

    ch_init(&body);
    args.n = 0;
    res.n = 0;
    li(&args, x_const(41));
    li(&res, 0);
    ch_add(&body, s_call(a, args, res));
    args.n = 0;
    li(&args, x_var(0));
    ch_add(&body, s_call(0, args, no_list()));
    ch_add(&body, s_assign(1, x_cont(0, "handler")));
    args.n = 0;
    li(&args, x_var(1));
    ch_add(&body, s_call(o, args, no_list()));
    args.n = 0;
    li(&args, x_data(0));
    ch_add(&body, s_call(1, args, no_list()));
    ch_add(&body, s_return(no_list()));
    args.n = 0;
    li(&args, x);
    ch_add(&body, s_cont(0, "handler", args, handler));
    u.procs[m].body = body.head;
}

static void build_example(const char *name)
{
    memset(&u, 0, sizeof u);
    if (strcmp(name, "hello") == 0) {
        example_hello();
    } else if (strcmp(name, "arithmetic") == 0) {
        example_arithmetic();
    } else if (strcmp(name, "branch") == 0) {
        example_branch();
    } else if (strcmp(name, "call") == 0) {
        example_call();
    } else if (strcmp(name, "loop") == 0) {
        example_loop();
    } else if (strcmp(name, "gc") == 0) {
        example_gc();
    } else if (strcmp(name, "cut") == 0) {
        example_cut();
    } else {
        fprintf(stderr, "c--: unknown example '%s'\n", name);
        exit(2);
    }
}

/* ------------------------------------------------------------------ */
/* stage_program: print the hardcoded C-- program                     */
/* ------------------------------------------------------------------ */

static FILE *dump;

static const char *kind_name(enum kind k)
{
    return k == K_BITSP ? "bitsp" : "bits32";
}

static const char *bop_name(enum bop op)
{
    static const char *const names[] = {"?", "+", "-", "*", "<", "=="};
    return names[op];
}

static void print_string_lit(const char *text)
{
    for (const char *c = text; *c != '\0'; c++) {
        if (*c == '\n') {
            fputs("\\n", dump);
        } else {
            fputc(*c, dump);
        }
    }
    fputs("\\0", dump);
}

static void print_expr(const struct proc *p, int e)
{
    const struct expr *x = &u.exprs[e];
    switch (x->k) { // GCOVR_EXCL_BR_LINE: every expression kind has a case
    case X_CONST:
        fprintf(dump, "%d", x->val);
        break;
    case X_VAR:
        fprintf(dump, "%s", p->vname[x->val]);
        break;
    case X_DATA:
        fprintf(dump, "%s", u.data[x->val].name);
        break;
    case X_CONT:
        fprintf(dump, "%s", x->name);
        break;
    case X_BIN:
        fputc('(', dump);
        print_expr(p, x->a);
        fprintf(dump, " %s ", bop_name(x->op));
        print_expr(p, x->b);
        fputc(')', dump);
        break;
    case X_LOAD:
        fprintf(dump, "bits32[");
        print_expr(p, x->a);
        fputc(']', dump);
        break;
    }
}

static void print_args(const struct proc *p, const struct stmt *st)
{
    for (int i = 0; i < st->nargs; i++) {
        if (i > 0) {
            fputs(", ", dump);
        }
        print_expr(p, st->args[i]);
    }
}

static void print_chain(const struct proc *p, int s, int depth);

static void print_indent(int depth)
{
    for (int i = 0; i < depth; i++) {
        fputs("  ", dump);
    }
}

static void print_stmt(const struct proc *p, const struct stmt *st, int depth)
{
    print_indent(depth);
    switch (st->k) { // GCOVR_EXCL_BR_LINE: every statement kind has a case
    case S_LABEL:
        fprintf(dump, "L%d:\n", st->label);
        break;
    case S_GOTO:
        fprintf(dump, "goto L%d;\n", st->label);
        break;
    case S_IF:
        fprintf(dump, "if ");
        print_expr(p, st->expr);
        fputs(" {\n", dump);
        print_chain(p, st->then_s, depth + 1);
        print_indent(depth);
        fputc('}', dump);
        if (st->else_s >= 0) {
            fprintf(dump, " else {\n");
            print_chain(p, st->else_s, depth + 1);
            print_indent(depth);
            fputc('}', dump);
        }
        fputc('\n', dump);
        break;
    case S_ASSIGN:
        fprintf(dump, "%s = ", p->vname[st->var]);
        print_expr(p, st->expr);
        fprintf(dump, ";\n");
        break;
    case S_STORE:
        fprintf(dump, "bits32[");
        print_expr(p, st->addr);
        fprintf(dump, "] = ");
        print_expr(p, st->expr);
        fprintf(dump, ";\n");
        break;
    case S_CALL:
    case S_JUMP:
        if (st->k == S_JUMP) {
            fprintf(dump, "jump ");
        }
        if (st->nres > 0) {
            const char *sep = "";
            for (int i = 0; i < st->nres; i++) {
                fprintf(dump, "%s%s", sep, p->vname[st->res[i]]);
                sep = ", ";
            }
            fprintf(dump, " = ");
        }
        fprintf(dump, "%s(", u.procs[st->proc].name);
        print_args(p, st);
        fprintf(dump, ");\n");
        break;
    case S_RETURN:
        if (st->nargs == 0) {
            fprintf(dump, "return;\n");
        } else {
            fprintf(dump, "return(");
            print_args(p, st);
            fprintf(dump, ");\n");
        }
        break;
    case S_CUT:
        fprintf(dump, "cut to ");
        print_expr(p, st->expr);
        fprintf(dump, "(");
        print_args(p, st);
        fprintf(dump, ") also aborts;\n");
        break;
    case S_CONT:
        fprintf(dump, "continuation %s(", st->name);
        const char *sep = "";
        for (int i = 0; i < st->nparams; i++) {
            fprintf(dump, "%s%s %s", sep, kind_name(p->vkind[st->params[i]]),
                    p->vname[st->params[i]]);
            sep = ", ";
        }
        fprintf(dump, "):\n");
        print_chain(p, st->body, depth + 1);
        break;
    }
}

static void print_chain(const struct proc *p, int s, int depth)
{
    for (int i = s; i >= 0; i = u.stmts[i].next) {
        print_stmt(p, &u.stmts[i], depth);
    }
}

static void stage_program(const char *example)
{
    int nprim = 0;

    dump = stderr;
    fprintf(dump, "== stage_program: C-- program of %s ==\n", example);
    fprintf(dump, "target memsize 8 byteorder little pointersize 32 wordsize 32;\n");
    fprintf(dump, "export main;\n");
    fprintf(dump, "import");
    for (int i = 0; i < u.nprocs; i++) {
        if (u.procs[i].prim) {
            fprintf(dump, "%s %s", nprim ? "," : "", u.procs[i].name);
            nprim++;
        }
    }
    fprintf(dump, ";\n");
    if (u.ndata > 0) {
        fprintf(dump, "section \"data\" {\n");
        for (int i = 0; i < u.ndata; i++) {
            fprintf(dump, "  %s: bits8[] \"", u.data[i].name);
            print_string_lit(u.data[i].text);
            fprintf(dump, "\";\n");
        }
        fprintf(dump, "}\n");
    }
    for (int i = 0; i < u.nprocs; i++) {
        struct proc *p = &u.procs[i];
        if (p->prim) {
            continue;
        }
        fprintf(dump, "%s(", p->name);
        for (int j = 0; j < p->nparams; j++) {
            fprintf(dump, "%s%s %s", j ? ", " : "", kind_name(p->vkind[j]), p->vname[j]);
        }
        fprintf(dump, ") {\n");
        if (p->nvars > p->nparams) {
            int j = p->nparams;
            int first_group = 1;
            fputs("  ", dump);
            while (j < p->nvars) {
                enum kind kind = p->vkind[j];
                int first_name = 1;
                if (!first_group) {
                    fputs(";\n  ", dump);
                }
                first_group = 0;
                fprintf(dump, "%s ", kind_name(kind));
                while (j < p->nvars && p->vkind[j] == kind) {
                    if (!first_name) {
                        fputs(", ", dump);
                    }
                    first_name = 0;
                    fprintf(dump, "%s", p->vname[j]);
                    j++;
                }
            }
            fputs(";\n", dump);
        }
        print_chain(p, p->body, 1);
        fprintf(dump, "}\n");
    }
}

/* ------------------------------------------------------------------ */
/* stage_cfg: lower each procedure to a CFG of RTL blocks             */
/* ------------------------------------------------------------------ */

struct cblock {
    int label;              /* label number, or -1 */
    int cont;               /* continuation index of an entry block, or -1 */
    int cont_stmt;          /* the S_CONT statement of an entry block */
    int effect[32];         /* RTL statements of the block, in order */
    int neffects;
    int term;               /* terminator statement index, or -1 */
    int succ[2];
    int nsucc;
    int succ_label[2];
    int nsucc_label;
    int preds[MAX_BLOCK];
    int npreds;
    unsigned live_in;
    unsigned live_out;
    unsigned roots;         /* live at the call or cut, where a stack map is recorded */
    unsigned use;
    unsigned def;
};

struct cproc {
    int nblocks;
    int entry;
    int label_block[MAX_VARS];
    int cont_block[MAX_CONT];
};

static struct cblock blocks[MAX_PROC][MAX_BLOCK];
static struct cproc cfg[MAX_PROC];

static struct cblock *new_block(int pi)
{
    struct cproc *cp = &cfg[pi];
    struct cblock *b = &blocks[pi][cp->nblocks++];
    memset(b, 0, sizeof *b);
    b->label = -1;
    b->cont = -1;
    b->cont_stmt = -1;
    b->term = -1;
    return b;
}

static int block_id(int pi, const struct cblock *b)
{
    return (int)(b - blocks[pi]);
}

static void link_blocks(int pi, int from, int to)
{
    struct cblock *b = &blocks[pi][from];
    b->succ[b->nsucc++] = to;
}

/* A fallthrough edge: the block has no terminating statement, so its only effect is the edge. */
static void edge_fall(int pi, int from, int to)
{
    /* The block ends a chain without a transfer, so its only terminator is the edge itself. */
    blocks[pi][from].term = -2;
    link_blocks(pi, from, to);
}

static int flatten(int pi, const struct proc *p, int s, int cur);

/* The joinpoint of an if: every arm that falls through gets an edge to it. */
static int flatten_if(int pi, const struct proc *p, const struct stmt *st, int cur)
{
    struct cblock *tb = new_block(pi);
    struct cblock *eb = new_block(pi);
    int t = block_id(pi, tb), e = block_id(pi, eb);
    int t_end, e_end, join;

    blocks[pi][cur].term = (int)(st - u.stmts);
    link_blocks(pi, cur, t);
    link_blocks(pi, cur, e);
    t_end = flatten(pi, p, st->then_s, t);
    e_end = flatten(pi, p, st->else_s, e);
    if (t_end < 0 && e_end < 0) {
        return -1;
    }
    join = block_id(pi, new_block(pi));
    int ends[2] = {t_end, e_end};
    for (int k = 0; k < 2; k++) {
        if (ends[k] >= 0) {
            edge_fall(pi, ends[k], join);
        }
    }
    return join;
}

static int flatten(int pi, const struct proc *p, int s, int cur)
{
    for (int i = s; i >= 0; i = u.stmts[i].next) {
        struct stmt *st = &u.stmts[i];
        switch (st->k) { // GCOVR_EXCL_BR_LINE: every statement kind has a case
        case S_LABEL: {
            struct cblock *b = new_block(pi);
            int id = block_id(pi, b);
            b->label = st->label;
            cfg[pi].label_block[st->label] = id;
            if (cur >= 0) {
                edge_fall(pi, cur, id);
            }
            cur = id;
            break;
        }
        case S_ASSIGN:
        case S_STORE:
            blocks[pi][cur].effect[blocks[pi][cur].neffects++] = i;
            break;
        case S_IF:
            cur = flatten_if(pi, p, st, cur);
            break;
        case S_GOTO:
            blocks[pi][cur].term = i;
            blocks[pi][cur].succ_label[blocks[pi][cur].nsucc_label++] = st->label;
            cur = -1;
            break;
        case S_CALL: {
            struct cblock *ret = new_block(pi);
            int r = block_id(pi, ret);
            blocks[pi][cur].term = i;
            link_blocks(pi, cur, r);
            cur = r;
            break;
        }
        case S_JUMP:
        case S_RETURN:
        case S_CUT:
            blocks[pi][cur].term = i;
            cur = -1;
            break;
        case S_CONT: {
            struct cblock *b = new_block(pi);
            int id = block_id(pi, b);
            b->cont = st->expr;
            b->cont_stmt = i;
            cfg[pi].cont_block[st->expr] = id;
            (void)flatten(pi, p, st->body, id);
            break;
        }
        }
    }
    return cur;
}

static void build_cfg(int pi)
{
    struct cproc *cp = &cfg[pi];
    const struct proc *p = &u.procs[pi];
    int b;

    memset(cp, 0, sizeof *cp);
    for (int i = 0; i < MAX_CONT; i++) {
        cp->cont_block[i] = -1;
    }
    cp->entry = block_id(pi, new_block(pi));
    b = flatten(pi, p, p->body, cp->entry);
    if (b >= 0) { // GCOVR_EXCL_BR_LINE: every example body ends in return, jump or cut
        fprintf(stderr, "c--: procedure %s falls off the end\n", p->name); // GCOVR_EXCL_LINE
        abort(); /* GCOVR_EXCL_LINE every example's body ends in return, jump or cut */
    }

    /* Resolve forward label references and record predecessors. */
    for (int i = 0; i < cp->nblocks; i++) {
        struct cblock *blk = &blocks[pi][i];
        for (int k = 0; k < blk->nsucc_label; k++) {
            blk->succ[blk->nsucc++] = cp->label_block[blk->succ_label[k]];
        }
        for (int k = 0; k < blk->nsucc; k++) {
            struct cblock *to = &blocks[pi][blk->succ[k]];
            to->preds[to->npreds++] = i;
        }
    }

}

static void print_effect(const struct proc *p, const struct stmt *st)
{
    if (st->k == S_ASSIGN) {
        fprintf(dump, "%s = ", p->vname[st->var]);
        print_expr(p, st->expr);
    } else {
        fprintf(dump, "bits32[");
        print_expr(p, st->addr);
        fprintf(dump, "] = ");
        print_expr(p, st->expr);
    }
}

static void print_block(int pi, int id)
{
    const struct proc *p = &u.procs[pi];
    const struct cblock *b = &blocks[pi][id];

    fprintf(dump, "  block %d (%s", id,
            id == cfg[pi].entry ? "entry"
            : b->label >= 0 ? "label"
            : b->cont >= 0 ? "continuation"
            : "join");
    if (b->label >= 0) {
        fprintf(dump, " L%d", b->label);
    }
    if (b->cont >= 0) {
        fprintf(dump, " cont %d", b->cont);
    }
    fprintf(dump, ", preds");
    if (b->npreds == 0) {
        fprintf(dump, " none");
    }
    for (int i = 0; i < b->npreds; i++) {
        fprintf(dump, " %d", b->preds[i]);
    }
    fprintf(dump, ")\n");
    for (int i = 0; i < b->neffects; i++) {
        fprintf(dump, "    ");
        print_effect(p, &u.stmts[b->effect[i]]);
        fprintf(dump, "\n");
    }
    if (b->term == -2) {
        fprintf(dump, "    fallthrough %d\n", b->succ[0]);
        return;
    }
    /* Every other block ends in a transfer, a call or a return. */
    const struct stmt *st = &u.stmts[b->term];
    fprintf(dump, "    ");
    switch (st->k) { // GCOVR_EXCL_BR_LINE: a terminator is a transfer, a call or a return
    case S_GOTO:
        fprintf(dump, "goto %d (L%d)\n", b->succ[0], st->label);
        break;
    case S_IF:
        fprintf(dump, "if ");
        print_expr(p, st->expr);
        fprintf(dump, " then %d else %d\n", b->succ[0], b->succ[1]);
        break;
    case S_CALL:
        if (st->nres > 0) {
            const char *sep = "";
            for (int i = 0; i < st->nres; i++) {
                fprintf(dump, "%s%s", sep, p->vname[st->res[i]]);
                sep = ", ";
            }
            fprintf(dump, " = ");
        }
        fprintf(dump, "call %s(", u.procs[st->proc].name);
        print_args(p, st);
        fprintf(dump, "); return %d\n", b->succ[0]);
        break;
    case S_JUMP:
        fprintf(dump, "jump %s(", u.procs[st->proc].name);
        print_args(p, st);
        fprintf(dump, "); tail\n");
        break;
    case S_RETURN:
        if (st->nargs == 0) {
            fprintf(dump, "return\n");
        } else {
            fprintf(dump, "return(");
            print_args(p, st);
            fprintf(dump, ")\n");
        }
        break;
    case S_CUT:
        fprintf(dump, "cut to ");
        print_expr(p, st->expr);
        fprintf(dump, "(");
        print_args(p, st);
        fprintf(dump, ") also aborts\n");
        break;
    }
}

static void stage_cfg(const char *example)
{
    dump = stderr;
    fprintf(dump, "== stage_cfg: control-flow graph and RTL of %s ==\n", example);
    for (int pi = 0; pi < u.nprocs; pi++) {
        if (u.procs[pi].prim) {
            continue;
        }
        build_cfg(pi);
        fprintf(dump, "proc %s (entry block %d, %d blocks):\n", u.procs[pi].name,
                cfg[pi].entry, cfg[pi].nblocks);
        for (int i = 0; i < cfg[pi].nblocks; i++) {
            print_block(pi, i);
        }
    }
}
/* ------------------------------------------------------------------ */
/* stage_frame: frames, the calling convention and the stack maps     */
/* ------------------------------------------------------------------ */

enum place { P_SLOT, P_REG };

struct frame_info {
    int place[MAX_VARS];
    int loc[MAX_VARS];      /* register index or slot number */
    int nslots;
    int nregs;
    int inalloc;            /* size of the incoming argument block */
};

static struct frame_info fi[MAX_PROC];

static unsigned reads_expr(int e)
{
    const struct expr *x = &u.exprs[e];
    switch (x->k) {
    case X_VAR:
        return 1u << x->val;
    case X_BIN:
        return reads_expr(x->a) | reads_expr(x->b);
    case X_LOAD:
        return reads_expr(x->a);
    default:
        return 0;
    }
}

static unsigned reads_args(const struct stmt *st)
{
    unsigned r = 0;
    for (int i = 0; i < st->nargs; i++) {
        r |= reads_expr(st->args[i]);
    }
    return r;
}

/* Backward live-variable analysis over the CFG. One word of bits per set. */
static void compute_liveness(int pi)
{
    struct cproc *cp = &cfg[pi];

    for (int i = 0; i < cp->nblocks; i++) {
        struct cblock *b = &blocks[pi][i];
        unsigned use = 0, def = 0;
        for (int k = 0; k < b->neffects; k++) {
            const struct stmt *st = &u.stmts[b->effect[k]];
            if (st->k == S_ASSIGN) {
                use |= reads_expr(st->expr) & ~def;
                def |= 1u << st->var;
            } else {
                use |= (reads_expr(st->addr) | reads_expr(st->expr)) & ~def;
            }
        }
        if (b->term >= 0) {
            const struct stmt *st = &u.stmts[b->term];
            if (st->k == S_IF) {
                use |= reads_expr(st->expr) & ~def;
            } else if (st->k == S_CALL) {
                use |= reads_args(st) & ~def;
                for (int k = 0; k < st->nres; k++) {
                    def |= 1u << st->res[k];
                }
            } else if (st->k == S_CUT) {
                use |= (reads_expr(st->expr) | reads_args(st)) & ~def;
            } else if (st->k == S_RETURN || st->k == S_JUMP) {
                use |= reads_args(st) & ~def;
            }
        }
        b->use = use;
        b->def = def;
        b->live_in = use;
        b->live_out = 0;
    }

    for (int changed = 1; changed;) {
        changed = 0;
        for (int i = 0; i < cp->nblocks; i++) {
            struct cblock *b = &blocks[pi][i];
            unsigned out = 0, in;
            for (int k = 0; k < b->nsucc; k++) {
                out |= blocks[pi][b->succ[k]].live_in;
            }
            in = b->use | (out & ~b->def);
            if (in != b->live_in || out != b->live_out) {
                b->live_in = in;
                b->live_out = out;
                changed = 1;
            }
        }
    }

    /* The map recorded at a stopping point holds the values that must survive the call: the
       arguments (the callee reads them) and everything live on the other side. */
    for (int i = 0; i < cp->nblocks; i++) {
        struct cblock *b = &blocks[pi][i];
        b->roots = b->live_in;
        if (b->term >= 0) {
            const struct stmt *st = &u.stmts[b->term];
            if (st->k == S_CALL) {
                unsigned results = 0;
                for (int k = 0; k < st->nres; k++) {
                    results |= 1u << st->res[k];
                }
                b->roots = reads_args(st) | (b->live_out & ~results);
            } else if (st->k == S_CUT) {
                b->roots = reads_expr(st->expr) | reads_args(st);
            } else if (st->k == S_JUMP) {
                b->roots = reads_args(st);
            }
        }
    }
}

/* A variable used in a single block stays in a register, the rest get frame slots. This is the
   cheap version of Quick C--'s variable-placement automaton; there is no allocator. */
static void place_vars(int pi)
{
    struct frame_info *f = &fi[pi];
    const struct proc *p = &u.procs[pi];

    memset(f, 0, sizeof *f);
    for (int v = 0; v < p->nvars; v++) {
        int count = 0;
        for (int i = 0; i < cfg[pi].nblocks; i++) {
            if ((blocks[pi][i].use | blocks[pi][i].def) & (1u << v)) {
                count++;
            }
        }
        if (count <= 1) {
            f->place[v] = P_REG;
            f->loc[v] = f->nregs++;
        } else {
            f->place[v] = P_SLOT;
            f->loc[v] = f->nslots++;
        }
    }
    f->inalloc = 4 + 4 * p->nparams;
}

static void print_loc(int pi, int v)
{
    const struct frame_info *f = &fi[pi];
    if (f->place[v] == P_REG) {
        fprintf(dump, "r%d", f->loc[v]);
    } else {
        fprintf(dump, "vfp-%d", 4 * (f->loc[v] + 1));
    }
}

static void print_stack_map(int pi, unsigned roots)
{
    const struct proc *p = &u.procs[pi];
    for (int v = 0; v < p->nvars; v++) {
        if (roots & (1u << v)) {
            fprintf(dump, " %s=", p->vname[v]);
            print_loc(pi, v);
        }
    }
}

static const char *block_kind(int pi, const struct cblock *b)
{
    if (block_id(pi, b) == cfg[pi].entry) {
        return "entry";
    }
    if (b->cont >= 0) {
        return "continuation";
    }
    return b->label >= 0 ? "label" : "block";
}

static void stage_frame(const char *example)
{
    dump = stderr;
    fprintf(dump, "== stage_frame: frames, calling convention and stack maps of %s ==\n",
            example);
    fprintf(dump, "convention: the callee deallocates, so caller vfp = callee vfp + inalloc - "
                  "outalloc\n");
    for (int pi = 0; pi < u.nprocs; pi++) {
        if (u.procs[pi].prim) {
            continue;
        }
        const struct proc *p = &u.procs[pi];
        struct frame_info *f = &fi[pi];
        int outalloc = 0;

        compute_liveness(pi);
        place_vars(pi);
        for (int i = 0; i < cfg[pi].nblocks; i++) {
            const struct cblock *b = &blocks[pi][i];
            if (b->term >= 0) {
                const struct stmt *st = &u.stmts[b->term];
                if (st->k == S_CALL || st->k == S_JUMP) {
                    int sz = 4 + 4 * st->nargs;
                    if (sz > outalloc) {
                        outalloc = sz;
                    }
                }
            }
        }
        fprintf(dump, "proc %s: inalloc %d (return address + %d parameter(s)), outalloc %d, "
                      "%d register(s) and %d slot(s) for locals\n",
                p->name, f->inalloc, p->nparams, outalloc, f->nregs, f->nslots);
        for (int v = 0; v < p->nvars; v++) {
            fprintf(dump, "  %-6s %-6s ", p->vname[v], kind_name(p->vkind[v]));
            print_loc(pi, v);
            fprintf(dump, "\n");
        }
        fprintf(dump, "  stackdata (a pointer local is scanned only where its block says live):");
        for (int v = 0; v < p->nvars; v++) {
            if (p->vkind[v] == K_BITSP) {
                fprintf(dump, " %s ", p->vname[v]);
                print_loc(pi, v);
                fprintf(dump, ",");
            }
        }
        fprintf(dump, "\n  blocks and their frame data:\n");
        for (int i = 0; i < cfg[pi].nblocks; i++) {
            const struct cblock *b = &blocks[pi][i];
            fprintf(dump, "    block %d (%s", i, block_kind(pi, b));
            if (b->label >= 0) {
                fprintf(dump, " L%d", b->label);
            }
            fprintf(dump, ")\n      live-in:");
            for (int v = 0; v < p->nvars; v++) {
                if (b->live_in & (1u << v)) {
                    fprintf(dump, " %s=", p->vname[v]);
                    print_loc(pi, v);
                }
            }
            fprintf(dump, "\n");
            if (b->term >= 0
                && (u.stmts[b->term].k == S_CALL || u.stmts[b->term].k == S_JUMP)) {
                fprintf(dump, "      %s site: outalloc %d, stack map:",
                        u.stmts[b->term].k == S_CALL ? "call" : "tail",
                        4 + 4 * u.stmts[b->term].nargs);
                print_stack_map(pi, b->roots);
                fprintf(dump, "\n");
            } else if (b->term >= 0 && u.stmts[b->term].k == S_CUT) {
                fprintf(dump, "      cut site: stack map:");
                print_stack_map(pi, b->roots);
                fprintf(dump, "\n");
            }
        }
        fprintf(dump, "  continuations:");
        if (p->nconts == 0) {
            fprintf(dump, " none\n");
        } else {
            fprintf(dump, "\n");
            for (int c = 0; c < p->nconts; c++) {
                const struct cblock *b = &blocks[pi][cfg[pi].cont_block[c]];
                const struct stmt *st = &u.stmts[b->cont_stmt];
                fprintf(dump, "    cont %d: block %d, block size %d, params:", c,
                        block_id(pi, b), 4 * st->nparams);
                for (int k = 0; k < st->nparams; k++) {
                    fprintf(dump, " %s ", p->vname[st->params[k]]);
                    print_loc(pi, st->params[k]);
                    fprintf(dump, ",");
                }
                fprintf(dump, "\n");
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* stage_run: the activation stack, the collector and cut to          */
/* ------------------------------------------------------------------ */

struct act {
    int proc;
    int block;
    int ip;                 /* effect index; equals the block's effect count at its terminator */
    unsigned long reg[MAX_VARS];
    unsigned long slot[MAX_VARS];
    int ret_block;          /* where the caller resumes when this activation returns */
    int nret;
    int ret_var[MAX_PARAMS];
};

static struct act acts[MAX_ACT];
static int top = -1;
static int program_done;

static unsigned char mem[MEM_SIZE];
static struct {
    int used;
    int mark;
} cells[MAX_CELLS];

static unsigned long mem_get32(unsigned long addr)
{
    return (unsigned long)mem[addr] | ((unsigned long)mem[addr + 1] << 8) |
           ((unsigned long)mem[addr + 2] << 16) | ((unsigned long)mem[addr + 3] << 24);
}

static void mem_put32(unsigned long addr, unsigned long value)
{
    mem[addr] = (unsigned char)value;
    mem[addr + 1] = (unsigned char)(value >> 8);
    mem[addr + 2] = (unsigned char)(value >> 16);
    mem[addr + 3] = (unsigned char)(value >> 24);
}

static unsigned long rd(const struct act *a, int v)
{
    const struct frame_info *f = &fi[a->proc];
    return f->place[v] == P_REG ? a->reg[f->loc[v]] : a->slot[f->loc[v]];
}

static void wr(struct act *a, int v, unsigned long value)
{
    const struct frame_info *f = &fi[a->proc];
    if (f->place[v] == P_REG) {
        a->reg[f->loc[v]] = value;
    } else {
        a->slot[f->loc[v]] = value;
    }
}

static unsigned long data_addr(int d)
{
    return DATA_BASE + (unsigned long)d * DATA_STRIDE;
}

static unsigned long cont_addr(int act, int c)
{
    return CONT_BASE + (unsigned long)act * CONT_STRIDE + (unsigned long)c;
}

static unsigned long eval(const struct act *a, int e)
{
    const struct expr *x = &u.exprs[e];
    switch (x->k) { // GCOVR_EXCL_BR_LINE: every expression kind has a case
    case X_CONST:
        return (unsigned long)x->val;
    case X_VAR:
        return rd(a, x->val);
    case X_DATA:
        return data_addr(x->val);
    case X_CONT:
        return cont_addr((int)(a - acts), x->val);
    case X_BIN: {
        unsigned long l = eval(a, x->a), r = eval(a, x->b);
        if (x->op == B_ADD) {
            return l + r;
        }
        if (x->op == B_SUB) {
            return l - r;
        }
        if (x->op == B_MUL) {
            return l * r;
        }
        if (x->op == B_LT) {
            return (unsigned long)((long)l < (long)r);
        }
        return l == r;
    }
    case X_LOAD:
        return mem_get32(eval(a, x->a));
    }
    return 0; /* GCOVR_EXCL_LINE: every expression kind returns above */
}

static int in_heap(unsigned long p)
{
    /* One unsigned compare catches both ends: a pointer below the heap wraps to a huge value. */
    return p - HEAP_BASE < (unsigned long)MAX_CELLS * CELL_SIZE;
}

static int mark_chain(unsigned long p)
{
    int marked = 0;
    while (in_heap(p)) {
        int cell = (int)((p - HEAP_BASE) / CELL_SIZE);
        if (cells[cell].mark) { // GCOVR_EXCL_BR_LINE: the example lists are acyclic
            break; /* GCOVR_EXCL_LINE: the example lists are acyclic */
        }
        cells[cell].mark = 1;
        marked++;
        p = mem_get32(HEAP_BASE + (unsigned long)cell * CELL_SIZE + 4);
    }
    return marked;
}

/* The toy collector: walk every activation from the youngest, using the stack map of the
   stopping point at which it is suspended, and mark the cells reachable from its live pointer
   locals. Then sweep the unmarked cells. */
static void collect(void)
{
    int marked = 0, freed = 0;

    fprintf(dump, "  collect: %d activation(s) on the stack\n", top + 1);
    for (int d = top; d >= 0; d--) {
        struct act *a = &acts[d];
        const struct proc *p = &u.procs[a->proc];
        unsigned live = blocks[a->proc][a->block].roots;
        fprintf(dump, "    activation %d %s at block %d, stack map:", d, p->name, a->block);
        for (int v = 0; v < p->nvars; v++) {
            if (p->vkind[v] != K_BITSP) {
                continue;
            }
            if (!(live & (1u << v))) {
                continue;
            }
            unsigned long value = rd(a, v);
            fprintf(dump, " %s=", p->vname[v]);
            print_loc(a->proc, v);
            fprintf(dump, "(0x%lx)", value);
            marked += mark_chain(value);
        }
        fprintf(dump, "\n");
    }
    /* The collector runs only when the arena is full, so every cell is either marked (live)
       or garbage. */
    for (int i = 0; i < MAX_CELLS; i++) {
        if (cells[i].mark) {
            cells[i].mark = 0;
        } else {
            cells[i].used = 0;
            freed++;
        }
    }
    fprintf(dump, "    %d cell(s) marked, %d reclaimed\n", marked, freed);
}

/* The arena is full only when every cell is in use: that is the forced allocation point at
   which the collector runs. A real mutator would trigger on a size field, as Quick C--'s
   allocation primitives do. */
static int find_free(void)
{
    for (int i = 0; i < MAX_CELLS; i++) {
        if (!cells[i].used) {
            return i;
        }
    }
    return -1;
}

/* The arena is full only when every cell is in use: that is the forced allocation point at
   which the collector runs. A real mutator would trigger on a size field, as Quick C--'s
   allocation primitives do. */
static unsigned long alloc_cell(void)
{
    int cell = find_free();

    if (cell < 0) {
        collect();
        cell = find_free();
    }
    if (cell < 0) { // GCOVR_EXCL_BR_LINE: the collector always reclaims the four garbage cells
        fprintf(dump, "  alloc: out of memory\n"); // GCOVR_EXCL_LINE
        exit(1); /* GCOVR_EXCL_LINE the collector always reclaims the garbage of this example */
    }
    cells[cell].used = 1;
    fprintf(dump, "  alloc: cell %d at 0x%lx\n", cell,
            HEAP_BASE + (unsigned long)cell * CELL_SIZE);
    return HEAP_BASE + (unsigned long)cell * CELL_SIZE;
}

static unsigned long primitive(int proc, const unsigned long *args)
{
    const char *name = u.procs[proc].name;
    if (strcmp(name, "print_int") == 0) {
        printf("%lu\n", args[0]);
        return 0;
    }
    if (strcmp(name, "print_string") == 0) {
        fputs((const char *)&mem[args[0]], stdout);
        return 0;
    }
    /* alloc is the only other primitive the examples import. */
    return alloc_cell();
}

static int succ_of(int pi, int blk)
{
    return blocks[pi][blk].succ[0];
}

static void push_activation(int proc, const unsigned long *args)
{
    int id = ++top;
    struct act *a = &acts[id];
    memset(a, 0, sizeof *a);
    a->proc = proc;
    a->block = cfg[proc].entry;
    a->ip = 0;
    for (int i = 0; i < u.procs[proc].nparams; i++) {
        wr(a, i, args[i]);
    }
}

static void do_call(int pi, int blk)
{
    struct act *a = &acts[top];
    const struct stmt *st = &u.stmts[blocks[pi][blk].term];
    const char *name = u.procs[st->proc].name;
    unsigned long args[MAX_PARAMS];
    int ret = succ_of(pi, blk);

    for (int i = 0; i < st->nargs; i++) {
        args[i] = eval(a, st->args[i]);
    }
    fprintf(dump, "  call %s(", name);
    for (int i = 0; i < st->nargs; i++) {
        fprintf(dump, "%s0x%lx", i ? ", " : "", args[i]);
    }
    fprintf(dump, ") from activation %d\n", top);
    if (u.procs[st->proc].prim) {
        unsigned long result = primitive(st->proc, args);
        if (st->nres > 0) {
            wr(a, st->res[0], result);
        }
        a->block = ret;
        a->ip = 0;
        return;
    }
    push_activation(st->proc, args);
    acts[top].ret_block = ret;
    acts[top].nret = st->nres;
    for (int i = 0; i < st->nres; i++) {
        acts[top].ret_var[i] = st->res[i];
    }
    fprintf(dump, "  activation %d %s starts at block %d\n", top, name, cfg[st->proc].entry);
}

static void do_jump(int pi, int blk)
{
    struct act *a = &acts[top];
    const struct stmt *st = &u.stmts[blocks[pi][blk].term];
    unsigned long args[MAX_PARAMS];

    for (int i = 0; i < st->nargs; i++) {
        args[i] = eval(a, st->args[i]);
    }
    fprintf(dump, "  jump %s(", u.procs[st->proc].name);
    for (int i = 0; i < st->nargs; i++) {
        fprintf(dump, "%s0x%lx", i ? ", " : "", args[i]);
    }
    fprintf(dump, "): activation %d is replaced (tail call)\n", top);
    memset(a->reg, 0, sizeof a->reg);
    memset(a->slot, 0, sizeof a->slot);
    a->proc = st->proc;
    a->block = cfg[st->proc].entry;
    a->ip = 0;
    for (int i = 0; i < u.procs[st->proc].nparams; i++) {
        wr(a, i, args[i]);
    }
}

static void do_return(int pi, int blk)
{
    const struct stmt *st = &u.stmts[blocks[pi][blk].term];
    struct act *a = &acts[top];
    unsigned long values[MAX_PARAMS];

    for (int i = 0; i < st->nargs; i++) {
        values[i] = eval(a, st->args[i]);
    }
    fprintf(dump, "  return from %s:", u.procs[a->proc].name);
    for (int i = 0; i < st->nargs; i++) {
        fprintf(dump, " 0x%lx", values[i]);
    }
    fprintf(dump, "\n");
    if (top == 0) {
        program_done = 1;
        top = -1;
        return;
    }
    struct act *caller = &acts[top - 1];
    for (int i = 0; i < a->nret; i++) {
        wr(caller, a->ret_var[i], values[i]);
    }
    caller->block = a->ret_block;
    caller->ip = 0;
    top--;
}

static void do_cut(int pi, int blk)
{
    struct act *a = &acts[top];
    const struct stmt *st = &u.stmts[blocks[pi][blk].term];
    unsigned long k = eval(a, st->expr);
    int target = (int)((k - CONT_BASE) / CONT_STRIDE);
    int c = (int)((k - CONT_BASE) % CONT_STRIDE);
    unsigned long args[MAX_PARAMS];

    for (int i = 0; i < st->nargs; i++) {
        args[i] = eval(a, st->args[i]);
    }
    fprintf(dump, "  cut to continuation %d of activation %d:", c, target);
    for (int i = 0; i < st->nargs; i++) {
        fprintf(dump, " 0x%lx", args[i]);
    }
    fprintf(dump, "\n");
    while (top > target) {
        fprintf(dump, "    destroy activation %d %s\n", top, u.procs[acts[top].proc].name);
        top--;
    }
    const struct cblock *cb = &blocks[acts[target].proc][cfg[acts[target].proc].cont_block[c]];
    const struct stmt *cs = &u.stmts[cb->cont_stmt];
    for (int i = 0; i < cs->nparams; i++) {
        wr(&acts[target], cs->params[i], args[i]);
    }
    acts[target].block = block_id(acts[target].proc, cb);
    acts[target].ip = 0;
    fprintf(dump, "    resume %s at continuation block %d\n", u.procs[acts[target].proc].name,
            acts[target].block);
}

static void stage_run(const char *example)
{
    const unsigned long nothing[MAX_PARAMS] = {0};

    dump = stderr;
    fprintf(dump, "== stage_run: activations, calls, collections and cut to of %s ==\n",
            example);
    memset(mem, 0, sizeof mem);
    memset(cells, 0, sizeof cells);
    memset(acts, 0, sizeof acts);
    top = -1;
    program_done = 0;
    for (int d = 0; d < u.ndata; d++) {
        memcpy(&mem[data_addr(d)], u.data[d].text, strlen(u.data[d].text) + 1);
    }

    int main_proc = 0;
    while (!(u.procs[main_proc].prim == 0 && strcmp(u.procs[main_proc].name, "main") == 0)) {
        main_proc++;
    }
    push_activation(main_proc, nothing);
    fprintf(dump, "  activation 0 %s starts at block %d\n", u.procs[main_proc].name,
            cfg[main_proc].entry);
    while (!program_done) {
        struct act *a = &acts[top];
        const struct cblock *b = &blocks[a->proc][a->block];
        if (a->ip < b->neffects) {
            const struct stmt *st = &u.stmts[b->effect[a->ip]];
            a->ip++;
            if (st->k == S_ASSIGN) {
                wr(a, st->var, eval(a, st->expr));
            } else {
                mem_put32(eval(a, st->addr), eval(a, st->expr));
            }
            continue;
        }
        if (b->term == -2) {
            a->block = b->succ[0];
            a->ip = 0;
            continue;
        }
        const struct stmt *st = &u.stmts[b->term];
        switch (st->k) { // GCOVR_EXCL_BR_LINE: only transfers terminate a block
        case S_GOTO:
            a->block = b->succ[0];
            a->ip = 0;
            break;
        case S_IF:
            a->block = eval(a, st->expr) != 0 ? b->succ[0] : b->succ[1];
            a->ip = 0;
            break;
        case S_CALL:
            do_call(a->proc, a->block);
            break;
        case S_JUMP:
            do_jump(a->proc, a->block);
            break;
        case S_RETURN:
            do_return(a->proc, a->block);
            break;
        case S_CUT:
            do_cut(a->proc, a->block);
            break;
        }
    }
    fprintf(dump, "  program finished\n");
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }
    build_example(argv[1]);
    stage_program(argv[1]);
    stage_cfg(argv[1]);
    stage_frame(argv[1]);
    stage_run(argv[1]);
    return 0;
}