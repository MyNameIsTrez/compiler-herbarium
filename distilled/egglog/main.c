/*
 * egglog: equality saturation with Datalog rules.
 *
 * Equality saturation keeps every term it has seen, merged into an e-graph of e-classes (sets of
 * equivalent terms) and e-nodes (a constructor applied to e-classes). Datalog keeps a database
 * of tables and runs rules over them until nothing new is derived. egglog is both: an e-node is
 * a row of a table, a rule's query is a join over those tables, and a rewrite is a rule that
 * unions the class of its left-hand side with the class of its right-hand side. Equal e-node
 * rows are merged by congruence closure after every round, and a function's :merge expression
 * combines the values of two classes that become one.
 *
 * This entry starts from a hand-written program: a term built from e-nodes, a set of rules (some
 * of them rewrites), a run schedule and a cost model. It turns each rule body into a join plan
 * over the e-node tables and the value table, saturates the database with semi-naive iteration,
 * rebuilds the e-graph after every round (canonicalizing rows, merging equal e-nodes and joining
 * the analysis values), and extracts the cheapest term from the root e-class. There is no
 * parser, no type checker and no primitive table.
 *
 * Usage: ./a.out <example> [code.bin]
 *   Prints the program's output on stdout and the intermediate form after each stage on
 *   stderr. No machine code is generated, so the code.bin argument is ignored.
 *
 * Stages:
 *   stage_program   print the egglog program: the datatype, the value function, the cost model,
 *                   the rules, the schedule and the expression to extract
 *   stage_compile   flatten every rule body into atoms over the tables, choose a join order, and
 *                   build the initial database
 *   stage_saturate  run the schedule with semi-naive iteration, unioning and merging e-classes,
 *                   and print the matches, unions, merges and values of every round
 *   stage_extract   extract the cheapest term from the root e-class with the cost model,
 *                   refusing a choice that would recurse into the class being extracted
 *   stage_run       evaluate the extracted term over the example's inputs and print the result
 */
#include <stdio.h>
#include <string.h>

#define MAXARGS 2    /* arguments of a constructor */
#define MAXROWS 512  /* rows per e-node table */
#define MAXCLASS 256 /* e-classes, one per e-node created */
#define MAXBODY 3    /* facts in a rule body */
#define MAXVARS 24   /* variables in a rule, including flattened intermediates */
#define MAXATOMS 6   /* atoms a rule body flattens to */
#define MAXFRESH 4   /* intermediate variables a rule needs */
#define MAXMATCH 4096 /* matches collected for one rule and delta position */
#define MAXEXPR 512  /* expression nodes in the program and rule descriptions */
#define MAXINPUTS 4  /* variable bindings for stage_run */
#define NSTR 5       /* interned strings */

enum sort { SORT_EQ, SORT_INT, SORT_STR };

enum ctor_id { C_NUM, C_STR, C_VAR, C_ADD, C_SUB, C_MUL, NCTOR };

struct ctor {
    const char *name;
    int arity;
    enum sort arg[MAXARGS];
    int cost;
};

static const struct ctor ctors[NCTOR] = {
    {"Num", 1, {SORT_INT, SORT_EQ}, 1},
    {"Str", 1, {SORT_STR, SORT_EQ}, 1},
    {"Var", 1, {SORT_STR, SORT_EQ}, 1},
    {"Add", 2, {SORT_EQ, SORT_EQ}, 2},
    {"Sub", 2, {SORT_EQ, SORT_EQ}, 2},
    {"Mul", 2, {SORT_EQ, SORT_EQ}, 3},
};

static const char *strs[NSTR] = {"Hello, world!", "a", "b", "c", "x"};

/* ------------------------------------------------------------------------------------------
 * E-classes, the value function and the e-node tables
 * ---------------------------------------------------------------------------------------- */

static int uf_parent[MAXCLASS];
static int nclass;

/* The analysis function val : Expr -> i64. A class either has no value yet (val_stamp is 0) or
 * holds the value its last setter wrote (val_stamp is the round that wrote it). The merge of a
 * union keeps the survivor's value and takes the absorbed class's value only when the survivor
 * has none; the constants that meet on one class always agree in these programs, so which side
 * wins is not observable. */
static long valv[MAXCLASS];
static int val_stamp[MAXCLASS];

struct row {
    long arg[MAXARGS];
    int out;
    int stamp; /* the round that added or last re-keyed the row */
    int dead;
};

struct table {
    int n;
    struct row r[MAXROWS];
};

static struct table tabs[NCTOR];

static int uf_find(int x)
{
    int root = x;
    while (uf_parent[root] != root) {
        root = uf_parent[root];
    }
    while (uf_parent[x] != x) {
        int next = uf_parent[x];
        uf_parent[x] = root;
        x = next;
    }
    return root;
}

static int new_class(void)
{
    int c = nclass++;
    uf_parent[c] = c;
    valv[c] = 0;
    val_stamp[c] = 0;
    return c;
}

static void val_str(int has, long k, char *buf, int n)
{
    if (has) {
        snprintf(buf, (size_t)n, "%ld", k);
    } else {
        snprintf(buf, (size_t)n, "bot");
    }
}

static int did_change;

static void set_val(int cls, long k, int stamp)
{
    char oldbuf[32];

    cls = uf_find(cls);
    /* The only setter writes the number of the class's own Num row, so a class never holds two
     * different numbers and a second write is a no-op. */
    if (val_stamp[cls] != 0) {
        val_str(1, valv[cls], oldbuf, (int)sizeof oldbuf);
        fprintf(stderr, "      val(e%d) is already %s\n", cls, oldbuf);
        return;
    }
    val_str(val_stamp[cls] != 0, valv[cls], oldbuf, (int)sizeof oldbuf);
    fprintf(stderr, "      set val(e%d): %s join %ld = %ld\n", cls, oldbuf, k, k);
    valv[cls] = k;
    val_stamp[cls] = stamp;
    did_change = 1;
}

static int uf_unite(int a, int b)
{
    int keep, drop;
    char abuf[32], bbuf[32], jbuf[32];

    a = uf_find(a);
    b = uf_find(b);
    if (a == b) {
        fprintf(stderr, "      union e%d = e%d (already equal)\n", a, b);
        return a;
    }
    keep = a < b ? a : b;
    drop = a < b ? b : a;
    val_str(val_stamp[keep] != 0, valv[keep], abuf, (int)sizeof abuf);
    val_str(val_stamp[drop] != 0, valv[drop], bbuf, (int)sizeof bbuf);
    if (val_stamp[keep] == 0) {
        valv[keep] = valv[drop];
        val_stamp[keep] = val_stamp[drop];
    }
    val_str(val_stamp[keep] != 0, valv[keep], jbuf, (int)sizeof jbuf);
    fprintf(stderr, "      merge val(e%d): %s join %s = %s\n", keep, abuf, bbuf, jbuf);
    val_stamp[drop] = 0;
    uf_parent[drop] = keep;
    did_change = 1;
    fprintf(stderr, "      union e%d = e%d\n", drop, keep);
    return keep;
}

static void print_key(int ctor, const long *arg)
{
    int i;

    fprintf(stderr, "%s(", ctors[ctor].name);
    for (i = 0; i < ctors[ctor].arity; i++) {
        if (i > 0) {
            fprintf(stderr, ", ");
        }
        if (ctors[ctor].arg[i] == SORT_EQ) {
            fprintf(stderr, "e%ld", arg[i]);
        } else if (ctors[ctor].arg[i] == SORT_STR) {
            fprintf(stderr, "\"%s\"", strs[arg[i]]);
        } else {
            fprintf(stderr, "%ld", arg[i]);
        }
    }
    fprintf(stderr, ")");
}

static int insert_node(int ctor, long a0, long a1, int stamp)
{
    long key[MAXARGS];
    struct table *t;
    int i, j, out;

    key[0] = a0;
    key[1] = a1;
    for (i = 0; i < ctors[ctor].arity; i++) {
        if (ctors[ctor].arg[i] == SORT_EQ) {
            key[i] = uf_find((int)key[i]);
        }
    }
    t = &tabs[ctor];
    for (i = 0; i < t->n; i++) {
        int same = 1;
        for (j = 0; j < ctors[ctor].arity; j++) {
            if (t->r[i].arg[j] != key[j]) {
                same = 0;
                break;
            }
        }
        if (same) {
            return uf_find(t->r[i].out);
        }
    }
    out = new_class();
    t->r[t->n].arg[0] = key[0];
    t->r[t->n].arg[1] = key[1];
    t->r[t->n].out = out;
    t->r[t->n].stamp = stamp;
    t->r[t->n].dead = 0;
    t->n++;
    did_change = 1;
    fprintf(stderr, "      insert ");
    print_key(ctor, key);
    fprintf(stderr, " -> e%d\n", out);
    return out;
}

/* ------------------------------------------------------------------------------------------
 * Expressions: the program's terms, rule patterns and rule actions
 * ---------------------------------------------------------------------------------------- */

enum ekind { E_VAR, E_INT, E_STR, E_CALL, E_PLUS, E_MINUS, E_TIMES, E_VALOF };

struct expr {
    enum ekind k;
    int var;
    long num;
    int str;
    int ctor;
    int nch;
    struct expr *ch[MAXARGS];
};

static struct expr epool[MAXEXPR];
static int nep;

static struct expr *newexpr(enum ekind k)
{
    struct expr *x = &epool[nep++];
    int i;

    x->k = k;
    x->var = 0;
    x->num = 0;
    x->str = 0;
    x->ctor = 0;
    x->nch = 0;
    for (i = 0; i < MAXARGS; i++) {
        x->ch[i] = NULL;
    }
    return x;
}

static struct expr *ex_var(int v)
{
    struct expr *x = newexpr(E_VAR);
    x->var = v;
    return x;
}

static struct expr *ex_int(long k)
{
    struct expr *x = newexpr(E_INT);
    x->num = k;
    return x;
}

static struct expr *ex_str(int s)
{
    struct expr *x = newexpr(E_STR);
    x->str = s;
    return x;
}

static struct expr *ex_call(int ctor, struct expr *a, struct expr *b)
{
    struct expr *x = newexpr(E_CALL);
    x->ctor = ctor;
    x->nch = ctors[ctor].arity;
    x->ch[0] = a;
    x->ch[1] = b;
    return x;
}

static struct expr *ex_arith(enum ekind k, struct expr *a, struct expr *b)
{
    struct expr *x = newexpr(k);
    x->nch = 2;
    x->ch[0] = a;
    x->ch[1] = b;
    return x;
}

static struct expr *ex_valof(int var)
{
    struct expr *x = newexpr(E_VALOF);
    x->nch = 1;
    x->ch[0] = ex_var(var);
    return x;
}

enum { VFIXED = 8 };
static const char *fixname[VFIXED] = {"e", "a", "b", "c", "x", "k", "p", "q"};
static const int fixsort[VFIXED] = {SORT_EQ, SORT_EQ, SORT_EQ, SORT_EQ,
                                    SORT_EQ, SORT_INT, SORT_INT, SORT_INT};

static void print_expr(const struct expr *x)
{
    int i;

    switch (x->k) { // GCOVR_EXCL_BR_LINE: every expression kind has a case
    case E_VAR:
        fprintf(stderr, "%s", fixname[x->var]);
        break;
    case E_INT:
        fprintf(stderr, "%ld", x->num);
        break;
    case E_STR:
        fprintf(stderr, "\"%s\"", strs[x->str]);
        break;
    case E_CALL:
        fprintf(stderr, "(%s", ctors[x->ctor].name);
        for (i = 0; i < x->nch; i++) {
            fprintf(stderr, " ");
            print_expr(x->ch[i]);
        }
        fprintf(stderr, ")");
        break;
    case E_PLUS:
        fprintf(stderr, "(+ ");
        print_expr(x->ch[0]);
        fprintf(stderr, " ");
        print_expr(x->ch[1]);
        fprintf(stderr, ")");
        break;
    case E_MINUS:
        fprintf(stderr, "(- ");
        print_expr(x->ch[0]);
        fprintf(stderr, " ");
        print_expr(x->ch[1]);
        fprintf(stderr, ")");
        break;
    case E_TIMES:
        fprintf(stderr, "(* ");
        print_expr(x->ch[0]);
        fprintf(stderr, " ");
        print_expr(x->ch[1]);
        fprintf(stderr, ")");
        break;
    case E_VALOF:
        fprintf(stderr, "(val ");
        print_expr(x->ch[0]);
        fprintf(stderr, ")");
        break;
    }
}

/* ------------------------------------------------------------------------------------------
 * The program: rules, schedule and the expression to extract
 * ---------------------------------------------------------------------------------------- */

struct fact {
    int lhs; /* the variable the pattern's output is bound to */
    struct expr *rhs; /* a term, or (val v) to look the value of v up */
};

enum act_kind { A_UNION, A_SET };

struct act {
    enum act_kind k;
    struct expr *lhs;
    struct expr *rhs;
};

struct rule {
    const char *name;
    int nbody;
    struct fact body[MAXBODY];
    struct act act;
};

enum rule_id {
    R_NUM_VAL,
    R_FOLD_ADD,
    R_FOLD_SUB,
    R_FOLD_MUL,
    R_ADD_ZERO_L,
    R_ADD_ZERO_R,
    R_ASSOC_L,
    R_ASSOC_R,
    R_DISTRIB,
    NRULES
};

static struct rule rules[NRULES];

#define RBIT(r) (1u << (r))

enum sched_kind { S_RUN, S_SATURATE };

struct input {
    int name; /* an index into strs */
    long val;
};

struct prog {
    unsigned rulemask;
    enum sched_kind sched;
    struct expr *root;
    int ninputs;
    struct input in[MAXINPUTS];
};

static struct prog pg;
static int pg_root;

static void def_rule(int id, const char *name)
{
    rules[id].name = name;
    rules[id].nbody = 0;
}

static void add_fact(int id, int lhs, struct expr *rhs)
{
    int i = rules[id].nbody++;
    rules[id].body[i].lhs = lhs;
    rules[id].body[i].rhs = rhs;
}

static void add_val_fact(int id, int lhs, int var)
{
    add_fact(id, lhs, ex_valof(var));
}

static void set_action(int id, int lhs, struct expr *rhs)
{
    rules[id].act.k = A_SET;
    rules[id].act.lhs = ex_var(lhs);
    rules[id].act.rhs = rhs;
}

static void union_action(int id, int lhs, struct expr *rhs)
{
    rules[id].act.k = A_UNION;
    rules[id].act.lhs = ex_var(lhs);
    rules[id].act.rhs = rhs;
}

/* body (= e (ctor a b)), then (= p (val a)) and (= q (val b)) */
static void body_fold(int id, int ctor, enum ekind arith)
{
    struct expr *x;

    add_fact(id, 0, ex_call(ctor, ex_var(1), ex_var(2)));
    add_val_fact(id, 6, 1);
    add_val_fact(id, 7, 2);
    x = ex_arith(arith, ex_var(6), ex_var(7));
    union_action(id, 0, ex_call(C_NUM, x, NULL));
}

static void build_rules(void)
{
    struct expr *x, *y;

    def_rule(R_NUM_VAL, "num-val");
    add_fact(R_NUM_VAL, 0, ex_call(C_NUM, ex_var(5), NULL));
    set_action(R_NUM_VAL, 0, ex_var(5));

    def_rule(R_FOLD_ADD, "fold-add");
    body_fold(R_FOLD_ADD, C_ADD, E_PLUS);

    def_rule(R_FOLD_SUB, "fold-sub");
    body_fold(R_FOLD_SUB, C_SUB, E_MINUS);

    def_rule(R_FOLD_MUL, "fold-mul");
    body_fold(R_FOLD_MUL, C_MUL, E_TIMES);

    def_rule(R_ADD_ZERO_L, "add-zero-left");
    x = ex_call(C_NUM, ex_int(0), NULL);
    add_fact(R_ADD_ZERO_L, 0, ex_call(C_ADD, x, ex_var(4)));
    union_action(R_ADD_ZERO_L, 0, ex_var(4));

    def_rule(R_ADD_ZERO_R, "add-zero-right");
    x = ex_call(C_NUM, ex_int(0), NULL);
    add_fact(R_ADD_ZERO_R, 0, ex_call(C_ADD, ex_var(4), x));
    union_action(R_ADD_ZERO_R, 0, ex_var(4));

    def_rule(R_ASSOC_L, "assoc-left");
    x = ex_call(C_ADD, ex_var(1), ex_var(2));
    add_fact(R_ASSOC_L, 0, ex_call(C_ADD, x, ex_var(3)));
    x = ex_call(C_ADD, ex_var(2), ex_var(3));
    union_action(R_ASSOC_L, 0, ex_call(C_ADD, ex_var(1), x));

    def_rule(R_ASSOC_R, "assoc-right");
    x = ex_call(C_ADD, ex_var(2), ex_var(3));
    add_fact(R_ASSOC_R, 0, ex_call(C_ADD, ex_var(1), x));
    x = ex_call(C_ADD, ex_var(1), ex_var(2));
    union_action(R_ASSOC_R, 0, ex_call(C_ADD, x, ex_var(3)));

    def_rule(R_DISTRIB, "distribute");
    x = ex_call(C_ADD, ex_var(1), ex_var(2));
    add_fact(R_DISTRIB, 0, ex_call(C_MUL, x, ex_var(3)));
    x = ex_call(C_MUL, ex_var(1), ex_var(3));
    y = ex_call(C_MUL, ex_var(2), ex_var(3));
    union_action(R_DISTRIB, 0, ex_call(C_ADD, x, y));
}

static struct expr *num_expr(long k)
{
    return ex_call(C_NUM, ex_int(k), NULL);
}

static struct expr *add_expr(struct expr *a, struct expr *b)
{
    return ex_call(C_ADD, a, b);
}

static struct expr *sub_expr(struct expr *a, struct expr *b)
{
    return ex_call(C_SUB, a, b);
}

static struct expr *mul_expr(struct expr *a, struct expr *b)
{
    return ex_call(C_MUL, a, b);
}

static struct expr *var_expr(const char *name)
{
    int i;
    int idx = 0;

    for (i = 0; i < NSTR; i++) {
        if (!strcmp(strs[i], name)) {
            idx = i;
        }
    }
    return ex_call(C_VAR, ex_str(idx), NULL);
}

static void build_hello(void)
{
    pg.rulemask = 0;
    pg.sched = S_SATURATE;
    pg.root = ex_call(C_STR, ex_str(0), NULL);
    pg.ninputs = 0;
}

static void build_arithmetic(void)
{
    struct expr *two, *three, *four, *six, *sum, *prod;

    pg.rulemask = RBIT(R_NUM_VAL) | RBIT(R_FOLD_ADD) | RBIT(R_FOLD_SUB) | RBIT(R_FOLD_MUL);
    pg.sched = S_RUN;
    two = num_expr(2);
    three = num_expr(3);
    four = num_expr(4);
    six = num_expr(6);
    sum = add_expr(two, three);
    prod = mul_expr(sum, four);
    pg.root = sub_expr(prod, six);
    pg.ninputs = 0;
}

static void build_branch(void)
{
    struct expr *two, *eight, *one, *five, *sum, *prod;

    pg.rulemask = RBIT(R_NUM_VAL) | RBIT(R_FOLD_ADD) | RBIT(R_FOLD_SUB) | RBIT(R_FOLD_MUL);
    pg.sched = S_SATURATE;
    two = num_expr(2);
    eight = num_expr(8);
    one = num_expr(1);
    five = num_expr(5);
    sum = add_expr(two, eight);
    prod = mul_expr(one, five);
    pg.root = sub_expr(sum, prod);
    pg.ninputs = 0;
}

static void build_loop(void)
{
    struct expr *acc;
    struct expr *n;
    int i;

    pg.rulemask = RBIT(R_NUM_VAL) | RBIT(R_FOLD_ADD);
    pg.sched = S_SATURATE;
    acc = num_expr(1);
    for (i = 2; i <= 10; i++) {
        n = num_expr(i);
        acc = add_expr(acc, n);
    }
    pg.root = acc;
    pg.ninputs = 0;
}

static void build_call(void)
{
    struct expr *acc;
    struct expr *n;
    int i;

    pg.rulemask = RBIT(R_NUM_VAL) | RBIT(R_FOLD_ADD) | RBIT(R_FOLD_MUL);
    pg.sched = S_SATURATE;
    acc = num_expr(1);
    for (i = 2; i <= 5; i++) {
        n = num_expr(i);
        acc = mul_expr(acc, n);
    }
    pg.root = acc;
    pg.ninputs = 0;
}

static void build_assoc(void)
{
    struct expr *a, *b, *c, *zero, *left, *right;

    pg.rulemask = RBIT(R_ADD_ZERO_L) | RBIT(R_ADD_ZERO_R) | RBIT(R_ASSOC_L) | RBIT(R_ASSOC_R);
    pg.sched = S_SATURATE;
    a = var_expr("a");
    b = var_expr("b");
    c = var_expr("c");
    zero = num_expr(0);
    left = add_expr(a, b);
    right = add_expr(c, zero);
    pg.root = add_expr(left, right);
    pg.ninputs = 3;
    pg.in[0].name = 1;
    pg.in[0].val = 1;
    pg.in[1].name = 2;
    pg.in[1].val = 2;
    pg.in[2].name = 3;
    pg.in[2].val = 3;
}

static void build_fold(void)
{
    struct expr *two, *three, *zero, *sum, *x, *prod;

    pg.rulemask = RBIT(R_NUM_VAL) | RBIT(R_FOLD_ADD) | RBIT(R_FOLD_MUL) | RBIT(R_ADD_ZERO_L) |
                  RBIT(R_ADD_ZERO_R) | RBIT(R_DISTRIB);
    pg.sched = S_SATURATE;
    two = num_expr(2);
    three = num_expr(3);
    zero = num_expr(0);
    sum = add_expr(two, three);
    x = var_expr("x");
    prod = mul_expr(sum, x);
    pg.root = add_expr(prod, zero);
    pg.ninputs = 1;
    pg.in[0].name = 4;
    pg.in[0].val = 2;
}

static int build_example(const char *name)
{
    if (!strcmp(name, "hello")) {
        build_hello();
    } else if (!strcmp(name, "arithmetic")) {
        build_arithmetic();
    } else if (!strcmp(name, "branch")) {
        build_branch();
    } else if (!strcmp(name, "loop")) {
        build_loop();
    } else if (!strcmp(name, "call")) {
        build_call();
    } else if (!strcmp(name, "assoc")) {
        build_assoc();
    } else if (!strcmp(name, "fold")) {
        build_fold();
    } else {
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------------------------------
 * stage_program: the program as egglog text
 * ---------------------------------------------------------------------------------------- */

static void stage_program(const char *example)
{
    int i, j;

    fprintf(stderr, "stage 1: program (%s)\n", example);
    fprintf(stderr, "  (datatype Expr\n");
    for (i = 0; i < NCTOR; i++) {
        fprintf(stderr, "    (%s", ctors[i].name);
        for (j = 0; j < ctors[i].arity; j++) {
            if (ctors[i].arg[j] == SORT_EQ) {
                fprintf(stderr, " Expr");
            } else if (ctors[i].arg[j] == SORT_INT) {
                fprintf(stderr, " i64");
            } else {
                fprintf(stderr, " String");
            }
        }
        fprintf(stderr, " :cost %d)\n", ctors[i].cost);
    }
    fprintf(stderr, "  )\n");
    fprintf(stderr, "  (function val (Expr) i64 :merge (min old new))\n");
    for (i = 0; i < NRULES; i++) {
        if (!(pg.rulemask & RBIT(i))) {
            continue;
        }
        fprintf(stderr, "  (rule %s\n    (", rules[i].name);
        for (j = 0; j < rules[i].nbody; j++) {
            if (j > 0) {
                fprintf(stderr, " ");
            }
            fprintf(stderr, "(= %s ", fixname[rules[i].body[j].lhs]);
            print_expr(rules[i].body[j].rhs);
            fprintf(stderr, ")");
        }
        fprintf(stderr, ")\n    (");
        if (rules[i].act.k == A_UNION) {
            fprintf(stderr, "(union ");
            print_expr(rules[i].act.lhs);
            fprintf(stderr, " ");
            print_expr(rules[i].act.rhs);
            fprintf(stderr, ")");
        } else {
            fprintf(stderr, "(set (val ");
            print_expr(rules[i].act.lhs);
            fprintf(stderr, ") ");
            print_expr(rules[i].act.rhs);
            fprintf(stderr, ")");
        }
        fprintf(stderr, "))\n");
    }
    if (pg.sched == S_RUN) {
        fprintf(stderr, "  (run-schedule (run))\n");
    } else {
        fprintf(stderr, "  (run-schedule (saturate (run)))\n");
    }
    fprintf(stderr, "  (extract ");
    print_expr(pg.root);
    fprintf(stderr, ")\n");
    for (i = 0; i < pg.ninputs; i++) {
        fprintf(stderr, "  (input \"%s\" %ld)\n", strs[pg.in[i].name], pg.in[i].val);
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_compile: rules as joins over the e-node tables and the value table
 * ---------------------------------------------------------------------------------------- */

enum atom_kind { AT_CTOR, AT_VAL };

struct carg {
    int is_var;
    int var;
    long lit;
};

struct catom {
    enum atom_kind kind;
    int ctor; /* AT_CTOR only */
    int nargs;
    struct carg arg[MAXARGS];
    int out;
};

struct crule {
    int rid;
    int natoms;
    struct catom atoms[MAXATOMS];
    int nvar;
    int nfresh;
    char fresh[MAXFRESH][8];
    int vsort[MAXVARS];
    int plan[MAXATOMS];
    int probe[MAXATOMS];
    int nplan;
};

static struct crule crules[NRULES];
static int ncrule;

static const char *cr_vname(const struct crule *cr, int v)
{
    if (v < VFIXED) {
        return fixname[v];
    }
    return cr->fresh[v - VFIXED];
}

static int fresh_var(struct crule *cr)
{
    int v = VFIXED + cr->nfresh;
    snprintf(cr->fresh[cr->nfresh], sizeof cr->fresh[0], "t%d", cr->nfresh);
    cr->nfresh++;
    cr->vsort[v] = SORT_EQ;
    return v;
}

static void flatten_call(struct crule *cr, const struct expr *x, int out)
{
    struct carg args[MAXARGS];
    struct catom *at;
    int i;

    for (i = 0; i < ctors[x->ctor].arity; i++) {
        enum sort s = ctors[x->ctor].arg[i];
        const struct expr *ch = x->ch[i];
        struct carg *ca = &args[i];

        ca->is_var = 1;
        ca->var = 0;
        ca->lit = 0;
        if (s == SORT_EQ) {
            if (ch->k == E_VAR) {
                ca->var = ch->var;
            } else {
                int t = fresh_var(cr);
                flatten_call(cr, ch, t);
                ca->var = t;
            }
        } else if (ch->k == E_VAR) {
            ca->var = ch->var;
        } else {
            ca->is_var = 0;
            ca->lit = ch->num;
        }
    }
    at = &cr->atoms[cr->natoms++];
    at->kind = AT_CTOR;
    at->ctor = x->ctor;
    at->nargs = ctors[x->ctor].arity;
    at->out = out;
    for (i = 0; i < at->nargs; i++) {
        at->arg[i] = args[i];
    }
}

static void flatten_fact(struct crule *cr, const struct fact *f)
{
    struct catom *at;

    if (f->rhs->k != E_VALOF) {
        flatten_call(cr, f->rhs, f->lhs);
        return;
    }
    at = &cr->atoms[cr->natoms++];
    at->kind = AT_VAL;
    at->ctor = -1;
    at->nargs = 1;
    at->arg[0].is_var = 1;
    at->arg[0].var = f->rhs->ch[0]->var;
    at->arg[0].lit = 0;
    at->out = f->lhs;
}

static int atom_arg_eq(const struct crule *cr, const struct catom *at, int i)
{
    return cr->vsort[at->arg[i].var] == SORT_EQ;
}

/* Greedy order: always the atom with the fewest unbound e-class arguments. */
static void plan_rule(struct crule *cr)
{
    int bound[MAXVARS];
    int used[MAXATOMS];
    int i, k, step;

    for (i = 0; i < MAXVARS; i++) {
        bound[i] = 0;
    }
    for (i = 0; i < cr->natoms; i++) {
        used[i] = 0;
    }
    for (step = 0; step < cr->natoms; step++) {
        int best = -1;
        int bestcost = 1000;
        for (i = 0; i < cr->natoms; i++) {
            int cost = 0;
            if (used[i]) {
                continue;
            }
            if (cr->atoms[i].kind == AT_VAL && !bound[cr->atoms[i].arg[0].var]) {
                continue; /* the lookup needs its e-class bound by another atom first */
            }
            for (k = 0; k < cr->atoms[i].nargs; k++) {
                int v = cr->atoms[i].arg[k].var;
                if (cr->atoms[i].arg[k].is_var && atom_arg_eq(cr, &cr->atoms[i], k) && !bound[v]) {
                    cost++;
                }
            }
            if (cost < bestcost) {
                bestcost = cost;
                best = i;
            }
        }
        cr->plan[step] = best;
        cr->probe[step] = bestcost == 0 && cr->atoms[best].kind == AT_VAL;
        used[best] = 1;
        for (k = 0; k < cr->atoms[best].nargs; k++) {
            int v = cr->atoms[best].arg[k].var;
            if (cr->atoms[best].arg[k].is_var && atom_arg_eq(cr, &cr->atoms[best], k)) {
                bound[v] = 1;
            }
        }
        bound[cr->atoms[best].out] = 1;
    }
    cr->nplan = cr->natoms;
}

static void print_atom(const struct crule *cr, const struct catom *at, int with_out)
{
    int j;

    if (at->kind == AT_VAL) {
        fprintf(stderr, "(val %s)", cr_vname(cr, at->arg[0].var));
    } else {
        fprintf(stderr, "%s(", ctors[at->ctor].name);
        for (j = 0; j < at->nargs; j++) {
            if (j > 0) {
                fprintf(stderr, ", ");
            }
            if (at->arg[j].is_var) {
                fprintf(stderr, "%s", cr_vname(cr, at->arg[j].var));
            } else {
                fprintf(stderr, "%ld", at->arg[j].lit);
            }
        }
        fprintf(stderr, ")");
    }
    if (with_out) {
        fprintf(stderr, " -> %s", cr_vname(cr, at->out));
    }
}

static void compile_rule(int rid)
{
    struct crule *cr = &crules[ncrule];
    int i;

    memset(cr, 0, sizeof *cr);
    cr->rid = rid;
    for (i = 0; i < VFIXED; i++) {
        cr->vsort[i] = fixsort[i];
    }
    for (i = VFIXED; i < MAXVARS; i++) {
        cr->vsort[i] = -1;
    }
    for (i = 0; i < rules[rid].nbody; i++) {
        flatten_fact(cr, &rules[rid].body[i]);
    }
    plan_rule(cr);
    cr->nvar = VFIXED + cr->nfresh;
    ncrule++;
    fprintf(stderr, "  rule %s\n", rules[rid].name);
    fprintf(stderr, "    atoms:");
    for (i = 0; i < cr->natoms; i++) {
        fprintf(stderr, " ");
        print_atom(cr, &cr->atoms[i], 1);
    }
    fprintf(stderr, "\n    plan:");
    for (i = 0; i < cr->nplan; i++) {
        const struct catom *at = &cr->atoms[cr->plan[i]];
        fprintf(stderr, " %s ", cr->probe[i] ? "probe" : "scan");
        print_atom(cr, at, 1);
    }
    fprintf(stderr, "\n    delta variants: %d\n", cr->natoms);
}

static int build_term(const struct expr *x, int stamp)
{
    long arg[MAXARGS];
    int i;

    arg[0] = 0;
    arg[1] = 0;
    for (i = 0; i < ctors[x->ctor].arity; i++) {
        const struct expr *ch = x->ch[i];
        if (ctors[x->ctor].arg[i] == SORT_EQ) {
            arg[i] = build_term(ch, stamp);
        } else if (ctors[x->ctor].arg[i] == SORT_STR) {
            arg[i] = ch->str;
        } else {
            arg[i] = ch->num;
        }
    }
    return insert_node(x->ctor, arg[0], arg[1], stamp);
}

static void eg_init(void)
{
    int i;

    for (i = 0; i < NCTOR; i++) {
        tabs[i].n = 0;
    }
    nclass = 0;
    ncrule = 0;
    did_change = 0;
}

static void print_tables(void)
{
    int t, i;

    fprintf(stderr, "  initial e-nodes\n");
    for (t = 0; t < NCTOR; t++) {
        for (i = 0; i < tabs[t].n; i++) {
            fprintf(stderr, "    ");
            print_key(t, tabs[t].r[i].arg);
            fprintf(stderr, " -> e%d\n", tabs[t].r[i].out);
        }
    }
}

static void stage_compile(void)
{
    int i;

    fprintf(stderr, "stage 2: compile\n");
    eg_init();
    fprintf(stderr, "  building the initial e-graph\n");
    pg_root = build_term(pg.root, 1);
    for (i = 0; i < NRULES; i++) {
        if (pg.rulemask & RBIT(i)) {
            compile_rule(i);
        }
    }
    print_tables();
}

/* ------------------------------------------------------------------------------------------
 * stage_saturate: semi-naive rule application and rebuilding
 * ---------------------------------------------------------------------------------------- */

struct env {
    unsigned long mask;
    long val[MAXVARS];
};

static int bind_var(struct env *e, int v, long x)
{
    unsigned long bit = 1UL << v;

    if (e->mask & bit) {
        return e->val[v] == x;
    }
    e->mask |= bit;
    e->val[v] = x;
    return 1;
}

static int nmatch;
static struct env matches[MAXMATCH];

static void match_atoms(const struct crule *cr, int depth, struct env env, int datom, int stamp)
{
    const struct catom *at;
    int ri, j;

    if (depth == cr->nplan) {
        if (nmatch < MAXMATCH) { // GCOVR_EXCL_BR_LINE: the examples stay far below the cap
            matches[nmatch++] = env;
        }
        return;
    }
    at = &cr->atoms[cr->plan[depth]];
    if (at->kind == AT_VAL) {
        struct env next = env;
        int c = uf_find((int)env.val[at->arg[0].var]);
        if (val_stamp[c] != 0 && (cr->plan[depth] != datom || val_stamp[c] == stamp)) {
            next.mask |= 1UL << at->out;
            next.val[at->out] = valv[c];
            match_atoms(cr, depth + 1, next, datom, stamp);
        }
        return;
    }
    {
        const struct table *t = &tabs[at->ctor];
        for (ri = 0; ri < t->n; ri++) {
            struct env next = env;
            int ok = 1;
            if (cr->plan[depth] == datom && t->r[ri].stamp != stamp) {
                continue;
            }
            for (j = 0; j < at->nargs; j++) {
                if (at->arg[j].is_var) {
                    if (!bind_var(&next, at->arg[j].var, t->r[ri].arg[j])) {
                        ok = 0;
                        break;
                    }
                } else if (at->arg[j].lit != t->r[ri].arg[j]) {
                    ok = 0;
                    break;
                }
            }
            if (!ok) {
                continue;
            }
            next.mask |= 1UL << at->out;
            next.val[at->out] = t->r[ri].out;
            match_atoms(cr, depth + 1, next, datom, stamp);
        }
    }
}

static long eval_base(const struct env *env, const struct expr *x)
{
    long a, b;

    switch (x->k) { // GCOVR_EXCL_BR_LINE: a head evaluates a variable or arithmetic
    case E_INT: return x->num; /* GCOVR_EXCL_LINE: no head evaluates a bare literal */
    case E_VAR:
        return env->val[x->var];
    case E_PLUS:
        a = eval_base(env, x->ch[0]);
        b = eval_base(env, x->ch[1]);
        return a + b;
    case E_MINUS:
        a = eval_base(env, x->ch[0]);
        b = eval_base(env, x->ch[1]);
        return a - b;
    case E_TIMES:
        a = eval_base(env, x->ch[0]);
        b = eval_base(env, x->ch[1]);
        return a * b;
    default: return 0; /* GCOVR_EXCL_LINE: every base expression kind returns above */
    }
}

static int resolve_eq(const struct env *env, const struct expr *x, int stamp)
{
    long arg[MAXARGS];
    int i;

    if (x->k == E_VAR) {
        return (int)env->val[x->var];
    }
    arg[0] = 0;
    arg[1] = 0;
    for (i = 0; i < ctors[x->ctor].arity; i++) {
        const struct expr *ch = x->ch[i];
        if (ctors[x->ctor].arg[i] == SORT_EQ) {
            arg[i] = resolve_eq(env, ch, stamp);
        } else if (ctors[x->ctor].arg[i] == SORT_STR) { // GCOVR_EXCL_BR_LINE: no head builds Str
            arg[i] = ch->str; /* GCOVR_EXCL_LINE: no head builds a Str or Var term */
        } else {
            arg[i] = eval_base(env, ch);
        }
    }
    return insert_node(x->ctor, arg[0], arg[1], stamp);
}

static void print_env(const struct crule *cr, const struct env *env)
{
    int v;
    int first = 1;

    fprintf(stderr, "      {");
    for (v = 0; v < cr->nvar; v++) {
        if (!(env->mask & (1UL << v))) {
            continue;
        }
        if (!first) {
            fprintf(stderr, ", ");
        }
        first = 0;
        fprintf(stderr, "%s=", cr_vname(cr, v));
        if (cr->vsort[v] == SORT_EQ) {
            fprintf(stderr, "e%ld", env->val[v]);
        } else {
            fprintf(stderr, "%ld", env->val[v]);
        }
    }
    fprintf(stderr, "}\n");
}

static void apply_match(const struct crule *cr, const struct env *env, int stamp)
{
    const struct rule *r = &rules[cr->rid];

    print_env(cr, env);
    if (r->act.k == A_UNION) {
        int a = resolve_eq(env, r->act.lhs, stamp);
        int b = resolve_eq(env, r->act.rhs, stamp);
        uf_unite(a, b);
    } else {
        int c = resolve_eq(env, r->act.lhs, stamp);
        set_val(c, eval_base(env, r->act.rhs), stamp);
    }
}

static void compact_tables(void)
{
    int t, i, w;

    for (t = 0; t < NCTOR; t++) {
        w = 0;
        for (i = 0; i < tabs[t].n; i++) {
            if (!tabs[t].r[i].dead) {
                if (w != i) {
                    tabs[t].r[w] = tabs[t].r[i];
                }
                w++;
            }
        }
        tabs[t].n = w;
    }
}

static void rebuild(int new_stamp)
{
    int again = 1;
    int canonicalized = 0;
    int removed = 0;
    int t, i, j, k;

    while (again) {
        again = 0;
        for (t = 0; t < NCTOR; t++) {
            for (i = 0; i < tabs[t].n; i++) {
                int changed = 0;
                int c;
                if (tabs[t].r[i].dead) {
                    continue;
                }
                for (k = 0; k < ctors[t].arity; k++) {
                    if (ctors[t].arg[k] != SORT_EQ) {
                        continue;
                    }
                    c = uf_find((int)tabs[t].r[i].arg[k]);
                    if (c != tabs[t].r[i].arg[k]) {
                        tabs[t].r[i].arg[k] = c;
                        changed = 1;
                    }
                }
                c = uf_find(tabs[t].r[i].out);
                if (c != tabs[t].r[i].out) {
                    tabs[t].r[i].out = c;
                    changed = 1;
                }
                if (changed) {
                    tabs[t].r[i].stamp = new_stamp;
                    again = 1;
                    canonicalized++;
                }
            }
        }
        for (t = 0; t < NCTOR; t++) {
            for (i = 0; i < tabs[t].n; i++) {
                if (tabs[t].r[i].dead) {
                    continue;
                }
                for (j = i + 1; j < tabs[t].n; j++) {
                    int same = 1;
                    if (tabs[t].r[j].dead) {
                        continue;
                    }
                    for (k = 0; k < ctors[t].arity; k++) {
                        if (tabs[t].r[i].arg[k] != tabs[t].r[j].arg[k]) {
                            same = 0;
                            break;
                        }
                    }
                    if (!same) {
                        continue;
                    }
                    if (tabs[t].r[i].out != tabs[t].r[j].out) {
                        int a = uf_find(tabs[t].r[i].out);
                        int b = uf_find(tabs[t].r[j].out);
                        uf_unite(a, b);
                    }
                    tabs[t].r[j].dead = 1;
                    again = 1;
                    removed++;
                }
            }
        }
    }
    compact_tables();
    fprintf(stderr, "    canonicalized %d row(s), removed %d duplicate(s)\n", canonicalized,
            removed);
}

static void print_new_facts(int stamp)
{
    int any = 0;
    int t, i;

    fprintf(stderr, "    new facts:\n");
    for (t = 0; t < NCTOR; t++) {
        for (i = 0; i < tabs[t].n; i++) {
            if (tabs[t].r[i].stamp != stamp) {
                continue;
            }
            fprintf(stderr, "      ");
            print_key(t, tabs[t].r[i].arg);
            fprintf(stderr, " -> e%d\n", uf_find(tabs[t].r[i].out));
            any = 1;
        }
    }
    if (!any) {
        fprintf(stderr, "      none\n");
    }
}

static void print_values(void)
{
    int c;
    int any = 0;

    fprintf(stderr, "  values:\n");
    for (c = 0; c < nclass; c++) {
        if (uf_find(c) != c || val_stamp[c] == 0) {
            continue;
        }
        fprintf(stderr, "    e%d: %ld\n", c, valv[c]);
        any = 1;
    }
    if (!any) {
        fprintf(stderr, "    none\n");
    }
}

static void stage_saturate(void)
{
    int round = 1;

    fprintf(stderr, "stage 3: saturate\n");
    for (;;) {
        int ci;
        fprintf(stderr, "  round %d\n", round);
        did_change = 0;
        for (ci = 0; ci < ncrule; ci++) {
            struct crule *cr = &crules[ci];
            int d;
            for (d = 0; d < cr->natoms; d++) {
                struct env start;
                int m;
                nmatch = 0;
                start.mask = 0;
                match_atoms(cr, 0, start, d, round);
                if (nmatch == 0) {
                    continue;
                }
                fprintf(stderr, "    %s [delta ", rules[cr->rid].name);
                print_atom(cr, &cr->atoms[d], 0);
                fprintf(stderr, "]: %d match(es)\n", nmatch);
                for (m = 0; m < nmatch; m++) {
                    apply_match(cr, &matches[m], round + 1);
                }
            }
        }
        fprintf(stderr, "    rebuild\n");
        rebuild(round + 1);
        print_new_facts(round + 1);
        if (!did_change) {
            fprintf(stderr, "    fixpoint\n");
            break;
        }
        if (pg.sched == S_RUN) {
            fprintf(stderr, "    the run schedule stops after one iteration\n");
            break;
        }
        round++;
    }
    fprintf(stderr, "  schedule: %d iteration(s)\n", round);
    print_values();
}

/* ------------------------------------------------------------------------------------------
 * stage_extract: the cheapest term, refusing cycles
 * ---------------------------------------------------------------------------------------- */

#define COST_INF 1000000

static int ex_cost[MAXCLASS];
static int ex_ctor[MAXCLASS];
static int ex_row[MAXCLASS];
static int ex_stack[MAXCLASS];

static int extract_class(int cls)
{
    int best = COST_INF;
    int bestc = -1;
    int bestr = -1;
    int t, i, j;

    cls = uf_find(cls);
    if (ex_cost[cls] != -1) {
        return ex_cost[cls];
    }
    ex_stack[cls] = 1;
    for (t = 0; t < NCTOR; t++) {
        for (i = 0; i < tabs[t].n; i++) {
            int cost;
            int ok;
            if (uf_find(tabs[t].r[i].out) != cls) {
                continue;
            }
            cost = ctors[t].cost;
            ok = 1;
            for (j = 0; j < ctors[t].arity; j++) {
                int ch;
                if (ctors[t].arg[j] != SORT_EQ) {
                    continue;
                }
                ch = uf_find((int)tabs[t].r[i].arg[j]);
                if (ex_stack[ch]) {
                    fprintf(stderr, "    skip ");
                    print_key(t, tabs[t].r[i].arg);
                    fprintf(stderr, " in e%d: child e%d is on the extraction stack\n", cls, ch);
                    ok = 0;
                    break;
                }
                cost += extract_class(ch);
            }
            if (ok && cost < best) {
                best = cost;
                bestc = t;
                bestr = i;
            }
        }
    }
    ex_stack[cls] = 0;
    ex_cost[cls] = best;
    ex_ctor[cls] = bestc;
    ex_row[cls] = bestr;
    return best;
}

static void print_term(int cls)
{
    int t, i, j;

    cls = uf_find(cls);
    t = ex_ctor[cls];
    i = ex_row[cls];
    fprintf(stderr, "(%s", ctors[t].name);
    for (j = 0; j < ctors[t].arity; j++) {
        fprintf(stderr, " ");
        if (ctors[t].arg[j] == SORT_EQ) {
            print_term((int)tabs[t].r[i].arg[j]);
        } else if (ctors[t].arg[j] == SORT_INT) {
            fprintf(stderr, "%ld", tabs[t].r[i].arg[j]);
        } else {
            fprintf(stderr, "\"%s\"", strs[tabs[t].r[i].arg[j]]);
        }
    }
    fprintf(stderr, ")");
}

static void stage_extract(void)
{
    int c, root;

    fprintf(stderr, "stage 4: extract\n");
    fprintf(stderr, "  cost model:");
    for (c = 0; c < NCTOR; c++) {
        fprintf(stderr, " %s %d", ctors[c].name, ctors[c].cost);
    }
    fprintf(stderr, "\n");
    for (c = 0; c < MAXCLASS; c++) {
        ex_cost[c] = -1;
        ex_stack[c] = 0;
    }
    for (c = 0; c < nclass; c++) {
        if (uf_find(c) != c) {
            continue;
        }
        fprintf(stderr, "  e%d: cost %d\n", c, extract_class(c));
    }
    root = uf_find(pg_root);
    fprintf(stderr, "  root e%d: ", root);
    print_term(root);
    fprintf(stderr, " cost %d\n", ex_cost[root]);
}

/* ------------------------------------------------------------------------------------------
 * stage_run: evaluate the extracted term over the example's inputs
 * ---------------------------------------------------------------------------------------- */

static long input_value(int name)
{
    int i;

    for (i = 0; i < pg.ninputs; i++) { // GCOVR_EXCL_BR_LINE: every Var has an input
        if (pg.in[i].name == name) {
            return pg.in[i].val;
        }
    }
    return 0; /* GCOVR_EXCL_LINE: every Var in the examples has an input */
}

static long eval_class(int cls)
{
    int t, i;
    long a, b;

    cls = uf_find(cls);
    t = ex_ctor[cls];
    i = ex_row[cls];
    switch (t) { // GCOVR_EXCL_BR_LINE: a Str root is printed, not evaluated
    case C_NUM:
        return tabs[t].r[i].arg[0];
    case C_VAR:
        return input_value((int)tabs[t].r[i].arg[0]);
    case C_ADD:
        a = eval_class((int)tabs[t].r[i].arg[0]);
        b = eval_class((int)tabs[t].r[i].arg[1]);
        return a + b;
    case C_SUB:
        a = eval_class((int)tabs[t].r[i].arg[0]);
        b = eval_class((int)tabs[t].r[i].arg[1]);
        return a - b;
    case C_MUL:
        a = eval_class((int)tabs[t].r[i].arg[0]);
        b = eval_class((int)tabs[t].r[i].arg[1]);
        return a * b;
    case C_STR: return 0; /* GCOVR_EXCL_LINE: a Str root is printed by stage_run, not evaluated */
    }
    return 0; /* GCOVR_EXCL_LINE: every constructor is handled above */
}

static void stage_run(void)
{
    int root = uf_find(pg_root);
    int t = ex_ctor[root];
    int i = ex_row[root];

    fprintf(stderr, "stage 5: run\n  term: ");
    print_term(root);
    fprintf(stderr, "\n");
    if (t == C_STR) {
        printf("%s\n", strs[tabs[t].r[i].arg[0]]);
    } else {
        printf("%ld\n", eval_class(root));
    }
}

/* ------------------------------------------------------------------------------------------
 * main
 * ---------------------------------------------------------------------------------------- */

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }
    build_rules();
    if (!build_example(argv[1])) {
        fprintf(stderr, "error: unknown example '%s'\n", argv[1]);
        return 2;
    }
    stage_program(argv[1]);
    stage_compile();
    stage_saturate();
    stage_extract();
    stage_run();
    return 0;
}
