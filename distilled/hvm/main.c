/*
 * hvm: a cut-down version of HVM, the Higher-order Virtual Machine.
 *
 * A program is an interaction net: a heap of nodes, each with one principal port and a few
 * auxiliary ports, joined by wires. Nodes are APP, LAM, DUP, SUP, OP2, ERA, NUM, STR, FUN and
 * REF. Reduction is a small set of local rewrites. Each one looks at the two nodes at the ends
 * of a single wire, and replaces them with a few new nodes and wires; no rule looks further
 * than that, and the order the rules run in does not change the result. There is no garbage
 * collector: a node is freed when a rule consumes it and, when a rule discards a term, the
 * term is freed by walking it once.
 *
 * HVM's runtime writes every node into a flat array of 64-bit words whose low bits are a
 * pointer tag, and its parallel reducer runs these rules from a redex bag and a visit stack.
 * This entry keeps the graph, the rules, the bag and the stack, and runs them on one thread.
 *
 * Usage: ./a.out <example> [code.bin]
 *   Prints the program's output on stdout and the intermediate form after each stage on
 *   stderr. Nothing is generated, so the code.bin argument is ignored.
 *
 * Stages:
 *   stage_net       build the net of the example and print its nodes, ports and wires, with
 *                   each DUP carrying its label, and the initial redex bag
 *   stage_reduce    reduce the net to normal form, printing every rewrite, the nodes it
 *                   consumed and created, the size of the visit stack and the redex bag
 *   stage_normal    print the normal-form net, its node count and the maximum redex bag
 *   stage_readback  read the normal form back to a term and print it
 *   stage_run       print the program's output, then the counters: rewrites, nodes allocated,
 *                   nodes freed and the maximum redex bag
 */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* ------------------------------------------------------------------------------------------
 * The net: nodes, ports and wires
 * ---------------------------------------------------------------------------------------- */

#define MAX_NODES 2048
#define MAX_PORTS 4
#define MAX_SLOTS (MAX_NODES * MAX_PORTS)
#define MAX_STR   64

enum node_kind { K_ROOT, K_APP, K_LAM, K_DUP, K_SUP, K_ERA, K_NUM, K_STR, K_OP2, K_FUN, K_REF };
enum oper      { OP_ADD, OP_SUB, OP_MUL, OP_LTN };
enum fun_id    { FUN_PRINT, FUN_IF };

/* A DUP faces one of these node shapes. The value of the class picks the rule. */
enum dup_class { DUP_NONE, DUP_LAM, DUP_SUP, DUP_VAL, DUP_NODE };

/* Port 0 is the principal port; the rest are auxiliary. FUN and REF are given their port
 * count when they are allocated, since a function's arity is part of the node. */
static const int port_count[] = { 1, 3, 3, 3, 3, 1, 1, 1, 3, 0, 0 };
static const char *const kind_name[] = {
    "ROOT", "APP", "LAM", "DUP", "SUP", "ERA", "NUM", "STR", "OP2", "FUN", "REF"
};
static const char *const port_role[][MAX_PORTS] = {
    { "root" },
    { "out", "fun", "arg" },
    { "out", "var", "body" },
    { "in", "out0", "out1" },
    { "out", "val0", "val1" },
    { "out" },
    { "out" },
    { "out" },
    { "out", "lhs", "rhs" },
    { "out", "arg0", "arg1", "arg2" },
    { "out", "arg0", "arg1", "arg2" }
};

/* The kinds that are values, and the rule each DUP input selects. Both are looked up by
 * kind, which keeps the rules free of long comparisons. */
static const int is_value_kind[] = { 0, 0, 1, 0, 1, 1, 1, 1, 0, 0, 0 };
static const int dup_class_of[] = {
    DUP_NONE, DUP_NODE, DUP_LAM,  DUP_NONE, DUP_SUP, DUP_NONE,
    DUP_VAL,  DUP_VAL,  DUP_NODE, DUP_NODE, DUP_NONE
};

static int  kind[MAX_NODES];
static int  alive[MAX_NODES];
static int  label[MAX_NODES];
static int  oper_of[MAX_NODES];
static int  fun_of[MAX_NODES];
static long value[MAX_NODES];
static char text[MAX_NODES][MAX_STR];
static int  nports[MAX_NODES];
static int  next_node;
static int  root_slot;

/* A wire is a union-find class of port slots. Node 0 is the root pseudo-node, whose only
 * port is the wire the program's result flows out of. */
static int uf[MAX_SLOTS];

static int allocated;
static int freed;
static long rewrites;

static void did_produce(int n);

static int slot_of(int node, int port) {
    return node * MAX_PORTS + port;
}

static int uf_find(int x) {
    while (uf[x] != x) {
        uf[x] = uf[uf[x]];
        x = uf[x];
    }
    return x;
}

static int uf_join(int a, int b) {
    int ra = uf_find(a);
    int rb = uf_find(b);
    uf[rb] = ra;
    return ra;
}

static int wire(int node, int port) {
    return uf_find(slot_of(node, port));
}

/* Nodes are created in order and never move, so a node is its own id. Dead nodes are skipped
 * by every scan, and their slots stay in the union-find so a wire keeps its identity. */
static int new_node_ports(int k, int ports) {
    int n = next_node;
    int p;
    next_node += 1;
    kind[n] = k;
    alive[n] = 1;
    label[n] = 0;
    oper_of[n] = 0;
    fun_of[n] = 0;
    value[n] = 0;
    text[n][0] = '\0';
    nports[n] = ports;
    for (p = 0; p < MAX_PORTS; p += 1) {
        uf[slot_of(n, p)] = slot_of(n, p);
    }
    allocated += 1;
    did_produce(n);
    return n;
}

static int new_node(int k) {
    return new_node_ports(k, port_count[k]);
}

static void kill_node(int n) {
    alive[n] = 0;
    freed += 1;
}

/* The live node whose principal port is on this wire, unless it is exclude. Node 0 is never
 * returned: its port is the wire itself, and every scan starts at node 1. */
static int principal_on(int w, int exclude) {
    int n;
    for (n = 1; n < next_node; n += 1) {
        if (n == exclude || !alive[n]) {
            continue;
        }
        if (uf_find(slot_of(n, 0)) == w) {
            return n;
        }
    }
    return 0;
}

/* A number sitting on a wire, if any. */
static int num_on(int w, long *out) {
    int n = principal_on(w, 0);
    if (kind[n] == K_NUM) {
        *out = value[n];
        return 1;
    }
    return 0;
}

static int is_value(int n) {
    return is_value_kind[kind[n]];
}

/* ------------------------------------------------------------------------------------------
 * Printing a net
 * ---------------------------------------------------------------------------------------- */

static int wire_id[MAX_SLOTS];
static int wire_count;

static void assign_wire_ids(void) {
    int n;
    int p;
    wire_count = 1;
    memset(wire_id, 0, sizeof(wire_id));
    for (n = 0; n < next_node; n += 1) {
        if (!alive[n]) {
            continue;
        }
        for (p = 0; p < nports[n]; p += 1) {
            int r = uf_find(slot_of(n, p));
            if (wire_id[r] == 0) {
                wire_id[r] = wire_count;
                wire_count += 1;
            }
        }
    }
}

static int id_of_wire(int node, int port) {
    return wire_id[uf_find(slot_of(node, port))];
}

static const char *endpoint_name(int n, int p) {
    static char buf[32];
    if (n == 0) {
        return "root";
    }
    snprintf(buf, sizeof(buf), "n%d.%s", n, port_role[kind[n]][p]);
    return buf;
}

static void dump_node(int n) {
    int p;
    fprintf(stderr, "  n%-3d %-4s", n, kind_name[kind[n]]);
    if (label[n] != 0) {
        fprintf(stderr, "#%d", label[n]);
    } else if (kind[n] == K_NUM) {
        fprintf(stderr, " %ld", value[n]);
    } else if (kind[n] == K_STR) {
        fprintf(stderr, " \"%s\"", text[n]);
    } else if (kind[n] == K_OP2) {
        static const char *const ops[] = { "+", "-", "*", "<" };
        fprintf(stderr, " %s", ops[oper_of[n]]);
    } else if (kind[n] == K_FUN) {
        static const char *const funs[] = { "print", "if" };
        fprintf(stderr, " %s/%d", funs[fun_of[n]], nports[n] - 1);
    } else if (kind[n] == K_REF) {
        fprintf(stderr, " def%d", fun_of[n]);
    }
    for (p = 0; p < nports[n]; p += 1) {
        fprintf(stderr, "  %s=w%d", port_role[kind[n]][p], id_of_wire(n, p));
    }
    fprintf(stderr, "\n");
}

static void dump_net(const char *title) {
    int n;
    int p;
    int w;
    fprintf(stderr, "net: %s, %d live nodes\n", title, allocated - freed - 1);
    assign_wire_ids();
    for (n = 0; n < next_node; n += 1) {
        if (alive[n]) {
            dump_node(n);
        }
    }
    fprintf(stderr, "wires:\n");
    for (w = 1; w < wire_count; w += 1) {
        int first = 1;
        fprintf(stderr, "  w%-3d:", w);
        for (n = 0; n < next_node; n += 1) {
            if (!alive[n]) {
                continue;
            }
            for (p = 0; p < nports[n]; p += 1) {
                if (id_of_wire(n, p) != w) {
                    continue;
                }
                if (!first) {
                    fprintf(stderr, ",");
                }
                fprintf(stderr, " %s", endpoint_name(n, p));
                first = 0;
            }
        }
        fprintf(stderr, "\n");
    }
}
/* ------------------------------------------------------------------------------------------
 * The term the examples are written in. The builder turns it into a net; it stands in for
 * HVM's `term_to_core` in `runtime/base/program.rs`, which encodes a term as a net.
 * ---------------------------------------------------------------------------------------- */

enum term_kind { T_NUM, T_STR, T_VAR, T_LAM, T_APP, T_OP2, T_DUP, T_PRINT, T_IF, T_CALL };

struct term {
    int kind;
    int op;
    int var;
    int label;
    int def;
    long num;
    const char *str;
    struct term *a;
    struct term *b;
    struct term *c;
};

/* A named recursive function. Its body is instantiated afresh at every call, the way HVM
 * unrolls a reference. A call inside a body names its own definition with def -1. */
struct def {
    int param;
    struct term *body;
};

static struct def defs[4];
static int ndefs;
static int current_def;

static int fresh_var = 1;
static int fresh_label = 1;

/* Binders in scope. Each entry holds the wires its variable's uses are handed, in the order
 * the net builder reaches them. */
struct env {
    int var;
    int used;
    int count;
    int wire[32];
};

struct env_stack {
    struct env entry[64];
    int depth;
};

static int new_var(void) {
    int v = fresh_var;
    fresh_var += 1;
    return v;
}

static int new_label(void) {
    int l = fresh_label;
    fresh_label += 1;
    return l;
}

static struct term *mk(int k) {
    struct term *t = calloc(1, sizeof(*t));
    t->kind = k;
    return t;
}

static struct term *t_num(long v) {
    struct term *t = mk(T_NUM);
    t->num = v;
    return t;
}

static struct term *t_str(const char *s) {
    struct term *t = mk(T_STR);
    t->str = s;
    return t;
}

static struct term *t_var(int v) {
    struct term *t = mk(T_VAR);
    t->var = v;
    return t;
}

static struct term *t_lam(int v, struct term *body) {
    struct term *t = mk(T_LAM);
    t->var = v;
    t->a = body;
    return t;
}

static struct term *t_app(struct term *f, struct term *x) {
    struct term *t = mk(T_APP);
    t->a = f;
    t->b = x;
    return t;
}

static struct term *t_op(int op, struct term *a, struct term *b) {
    struct term *t = mk(T_OP2);
    t->op = op;
    t->a = a;
    t->b = b;
    return t;
}

static struct term *t_dup(int lab, int v0, int v1, struct term *e, struct term *body) {
    struct term *t = mk(T_DUP);
    t->label = lab;
    t->var = v0;
    t->op = v1;
    t->a = e;
    t->b = body;
    return t;
}

static struct term *t_print(struct term *a) {
    struct term *t = mk(T_PRINT);
    t->a = a;
    return t;
}

static struct term *t_if(struct term *c, struct term *a, struct term *b) {
    struct term *t = mk(T_IF);
    t->a = c;
    t->b = a;
    t->c = b;
    return t;
}

static struct term *t_call(int id, struct term *a) {
    struct term *t = mk(T_CALL);
    t->def = id;
    t->a = a;
    return t;
}

static void free_term(struct term *t) {
    if (t == NULL) {
        return;
    }
    free_term(t->a);
    free_term(t->b);
    free_term(t->c);
    free(t);
}

static void free_defs(void) {
    int i;
    for (i = 0; i < ndefs; i += 1) {
        free_term(defs[i].body);
    }
}

/* How many times a variable is used. Variables are unique, so the bound ones inside a nested
 * binder can be counted with everything else. */
static int count_uses(struct term *t, int var) {
    if (t == NULL) {
        return 0;
    }
    if (t->kind == T_VAR) {
        return t->var == var;
    }
    return count_uses(t->a, var) + count_uses(t->b, var) + count_uses(t->c, var);
}

static int take_wire(struct env_stack *e, int var) {
    int i;
    for (i = e->depth - 1; i >= 0; i -= 1) { // GCOVR_EXCL_BR_LINE: every variable is bound
        if (e->entry[i].var == var) {
            int w = e->entry[i].wire[e->entry[i].used];
            e->entry[i].used += 1;
            return w;
        }
    }
    return -1; /* GCOVR_EXCL_LINE: every variable in an example is bound, so this cannot run */
}

static void push_env(struct env_stack *e, int var, int count, const int *wires) {
    struct env *en = &e->entry[e->depth];
    int i;
    en->var = var;
    en->used = 0;
    en->count = count;
    for (i = 0; i < count; i += 1) {
        en->wire[i] = wires[i];
    }
    e->depth += 1;
}

/* Hand out n wires for n uses of one binder, splitting with a binary tree of DUP nodes whose
 * labels differ, so the copies never meet again. */
static void split_supply(int n, int source, int *wires, int *count) {
    if (n == 1) {
        wires[*count] = source;
        *count += 1;
        return;
    }
    {
        int left = (n + 1) / 2;
        int d = new_node(K_DUP);
        label[d] = new_label();
        uf_join(slot_of(d, 0), source);
        split_supply(left, wire(d, 1), wires, count);
        split_supply(n - left, wire(d, 2), wires, count);
    }
}

static void build(struct env_stack *e, struct term *t, int out);

static void build_lam(struct env_stack *e, struct term *lam, int out) {
    int n = new_node(K_LAM);
    int uses = count_uses(lam->a, lam->var);
    int wires[32];
    int count = 0;
    int saved = e->depth;
    uf_join(slot_of(n, 0), out);
    if (uses == 0) {
        int era = new_node(K_ERA);
        uf_join(slot_of(era, 0), wire(n, 1));
    } else {
        split_supply(uses, wire(n, 1), wires, &count);
        push_env(e, lam->var, count, wires);
    }
    build(e, lam->a, wire(n, 2));
    e->depth = saved;
}

static void build(struct env_stack *e, struct term *t, int out) {
    int n;
    switch (t->kind) { // GCOVR_EXCL_BR_LINE: every term kind has a case
    case T_NUM:
        n = new_node(K_NUM);
        value[n] = t->num;
        uf_join(slot_of(n, 0), out);
        return;
    case T_STR:
        n = new_node(K_STR);
        snprintf(text[n], MAX_STR, "%s", t->str);
        uf_join(slot_of(n, 0), out);
        return;
    case T_VAR: {
        int w = take_wire(e, t->var);
        uf_join(w, out);
        return;
    }
    case T_LAM:
        build_lam(e, t, out);
        return;
    case T_APP:
        n = new_node(K_APP);
        uf_join(slot_of(n, 0), out);
        build(e, t->a, wire(n, 1));
        build(e, t->b, wire(n, 2));
        return;
    case T_OP2:
        n = new_node(K_OP2);
        oper_of[n] = t->op;
        uf_join(slot_of(n, 0), out);
        build(e, t->a, wire(n, 1));
        build(e, t->b, wire(n, 2));
        return;
    case T_DUP: {
        int saved = e->depth;
        n = new_node(K_DUP);
        label[n] = t->label;
        build(e, t->a, wire(n, 0));
        int w0 = wire(n, 1);
        int w1 = wire(n, 2);
        push_env(e, t->var, 1, &w0);
        push_env(e, t->op, 1, &w1);
        build(e, t->b, out);
        e->depth = saved;
        return;
    }
    case T_PRINT:
        n = new_node_ports(K_FUN, 2);
        fun_of[n] = FUN_PRINT;
        uf_join(slot_of(n, 0), out);
        build(e, t->a, wire(n, 1));
        return;
    case T_IF: {
        int saved = e->depth;
        n = new_node_ports(K_FUN, 4);
        fun_of[n] = FUN_IF;
        uf_join(slot_of(n, 0), out);
        build(e, t->a, wire(n, 1));
        build(e, t->b, wire(n, 2));
        build(e, t->c, wire(n, 3));
        e->depth = saved;
        return;
    }
    case T_CALL: {
        int id = t->def < 0 ? current_def : t->def;
        n = new_node_ports(K_REF, 2);
        fun_of[n] = id;
        uf_join(slot_of(n, 0), out);
        build(e, t->a, wire(n, 1));
        return;
    }
    }
}

/* ------------------------------------------------------------------------------------------
 * Freeing an erased term. HVM calls this collect: walk the term once and free its nodes. A
 * wire with no producer is an open end (a DUP output or a lambda binder), so an ERA is put
 * there and meets whatever arrives later.
 * ---------------------------------------------------------------------------------------- */

static void collect_node(int n);

static void collect_wire(int w, int exclude) {
    int n = principal_on(w, exclude);
    if (n != 0) {
        collect_node(n);
        return;
    }
    {
        int era = new_node(K_ERA);
        uf_join(slot_of(era, 0), w);
    }
}

static void collect_node(int n) {
    int p;
    switch (kind[n]) {
    case K_NUM:
    case K_STR:
    case K_ERA:
        kill_node(n);
        return;
    case K_APP:
    case K_OP2:
    case K_SUP:
        collect_wire(wire(n, 1), n);
        collect_wire(wire(n, 2), n);
        kill_node(n);
        return;
    case K_FUN:
        for (p = 1; p < nports[n]; p += 1) {
            collect_wire(wire(n, p), n);
        }
        kill_node(n);
        return;
    default:
        kill_node(n);
        return;
    }
}

/* ------------------------------------------------------------------------------------------
 * The rules. Each one looks at one wire and rewrites the two nodes at its ends. apply_* only
 * run when ready() has said the redex can fire, so they do not test the shape again.
 * ---------------------------------------------------------------------------------------- */

static int consumed[MAX_NODES];
static int nconsumed;
static int produced[MAX_NODES];
static int nproduced;

static void did_consume(int n) {
    consumed[nconsumed] = n;
    nconsumed += 1;
}

static void did_produce(int n) {
    produced[nproduced] = n;
    nproduced += 1;
}

static int copy_node(int n) {
    int c = new_node_ports(kind[n], nports[n]);
    label[c] = label[n];
    oper_of[c] = oper_of[n];
    fun_of[c] = fun_of[n];
    value[c] = value[n];
    memcpy(text[c], text[n], MAX_STR);
    return c;
}

/* (λx(body) a) becomes body with x <- a. */
static const char *apply_app(int n) {
    int f = principal_on(wire(n, 1), n);
    int out = wire(n, 0);
    int binder = wire(f, 1);
    int body = wire(f, 2);
    int arg = wire(n, 2);
    did_consume(n);
    did_consume(f);
    kill_node(n);
    kill_node(f);
    uf_join(out, body);
    uf_join(binder, arg);
    return "APP-LAM";
}

static const char *apply_dup(int n) {
    int e = principal_on(wire(n, 0), n);
    int left = wire(n, 1);
    int right = wire(n, 2);
    switch (dup_class_of[kind[e]]) {
    case DUP_LAM: {
        int lab = label[n];
        int binder = wire(e, 1);
        int body = wire(e, 2);
        int d = new_node(K_DUP);
        int l0 = new_node(K_LAM);
        int l1 = new_node(K_LAM);
        int s = new_node(K_SUP);
        label[d] = lab;
        label[s] = lab;
        uf_join(slot_of(d, 0), body);
        uf_join(slot_of(l0, 2), slot_of(d, 1));
        uf_join(slot_of(l1, 2), slot_of(d, 2));
        uf_join(slot_of(s, 0), binder);
        uf_join(slot_of(s, 1), slot_of(l0, 1));
        uf_join(slot_of(s, 2), slot_of(l1, 1));
        uf_join(left, slot_of(l0, 0));
        uf_join(right, slot_of(l1, 0));
        did_consume(n);
        did_consume(e);
        kill_node(n);
        kill_node(e);
        return "DUP-LAM";
    }
    case DUP_NODE: {
        int lab = label[n];
        int e0 = copy_node(e);
        int e1 = copy_node(e);
        int p;
        for (p = 1; p < nports[e]; p += 1) {
            int d = new_node(K_DUP);
            label[d] = lab;
            uf_join(slot_of(d, 0), wire(e, p));
            uf_join(slot_of(e0, p), slot_of(d, 1));
            uf_join(slot_of(e1, p), slot_of(d, 2));
        }
        uf_join(left, slot_of(e0, 0));
        uf_join(right, slot_of(e1, 0));
        did_consume(n);
        did_consume(e);
        kill_node(n);
        kill_node(e);
        return "DUP-NODE";
    }
    case DUP_SUP: {
        uf_join(left, wire(e, 1));
        uf_join(right, wire(e, 2));
        did_consume(n);
        did_consume(e);
        kill_node(n);
        kill_node(e);
        return "DUP-SUP";
    }
    default: {
        int e0 = copy_node(e);
        int e1 = copy_node(e);
        uf_join(left, slot_of(e0, 0));
        uf_join(right, slot_of(e1, 0));
        did_consume(n);
        did_consume(e);
        kill_node(n);
        kill_node(e);
        return "DUP-VAL";
    }
    }
}

static const char *apply_op2(int n) {
    long c = 0;
    int na = principal_on(wire(n, 1), n);
    int nb = principal_on(wire(n, 2), n);
    long av = value[na];
    long bv = value[nb];
    int out = wire(n, 0);
    int r;
    switch (oper_of[n]) { // GCOVR_EXCL_BR_LINE: every operator has a case
    case OP_ADD: c = av + bv; break;
    case OP_SUB: c = av - bv; break;
    case OP_MUL: c = av * bv; break;
    case OP_LTN: c = av < bv; break;
    }
    r = new_node(K_NUM);
    value[r] = c;
    uf_join(slot_of(r, 0), out);
    did_consume(n);
    did_consume(na);
    did_consume(nb);
    kill_node(n);
    kill_node(na);
    kill_node(nb);
    return "OP2-NUM";
}

/* if v then a else b: the chosen branch is linked out, the other is erased. */
static const char *apply_fun(int n) {
    long v;
    int out = wire(n, 0);
    int chosen;
    int other;
    num_on(wire(n, 1), &v);
    if (v != 0) {
        chosen = wire(n, 2);
        other = wire(n, 3);
    } else {
        chosen = wire(n, 3);
        other = wire(n, 2);
    }
    collect_wire(other, n);
    did_consume(n);
    kill_node(n);
    uf_join(out, chosen);
    return "FUN-IF";
}

/* An ERA faces a value that nothing will use: free that value. */
static const char *apply_era(int n) {
    int partner = principal_on(wire(n, 0), n);
    collect_node(partner);
    did_consume(n);
    did_consume(partner);
    kill_node(n);
    return "ERA-X";
}

/* A reference is a call to a named function: build its body afresh at the call site. */
static const char *apply_ref(int n) {
    int id = fun_of[n];
    int out = wire(n, 0);
    int saved = current_def;
    int uses = count_uses(defs[id].body, defs[id].param);
    int wires[32];
    int count = 0;
    struct env_stack e;
    memset(&e, 0, sizeof(e));
    split_supply(uses, wire(n, 1), wires, &count);
    push_env(&e, defs[id].param, count, wires);
    current_def = id;
    did_consume(n);
    kill_node(n);
    build(&e, defs[id].body, out);
    current_def = saved;
    return "REF-DEF";
}

static const char *(*const rule_of[])(int) = {
    [K_APP] = apply_app,
    [K_DUP] = apply_dup,
    [K_OP2] = apply_op2,
    [K_FUN] = apply_fun,
    [K_ERA] = apply_era,
    [K_REF] = apply_ref
};

/* Whether the node has a redex it can fire now. */
static int ready(int n) {
    long v;
    int p;
    switch (kind[n]) {
    case K_APP:
        return kind[principal_on(wire(n, 1), n)] == K_LAM;
    case K_DUP:
        return dup_class_of[kind[principal_on(wire(n, 0), n)]] != DUP_NONE;
    case K_OP2:
        return num_on(wire(n, 1), &v) & num_on(wire(n, 2), &v);
    case K_FUN:
        if (fun_of[n] == FUN_IF) {
            return num_on(wire(n, 1), &v);
        }
        return 0;
    case K_ERA:
        return principal_on(wire(n, 0), n) != 0;
    case K_REF:
        for (p = 1; p < nports[n]; p += 1) {
            if (!is_value(principal_on(wire(n, p), n))) {
                return 0;
            }
        }
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------------------------------
 * The stages: a visit stack and a bag of redexes, as in HVM's sequential reducer.
 * ---------------------------------------------------------------------------------------- */

static int bag[MAX_NODES];
static int inbag[MAX_NODES];
static int bag_head;
static int bag_count;
static int maxbag;
static int vq[MAX_NODES];
static int queued[MAX_NODES];
static int vq_head;
static int vq_tail;
static int pending[MAX_NODES];
static int touched[MAX_SLOTS];

static void reset_reduce_state(void) {
    memset(inbag, 0, sizeof(inbag));
    memset(queued, 0, sizeof(queued));
    bag_head = 0;
    bag_count = 0;
    vq_head = 0;
    vq_tail = 0;
}

static void push_visit(int n) {
    if (n == 0 || queued[n]) { // GCOVR_EXCL_BR_LINE: no caller queues node 0
        return;
    }
    vq[vq_tail] = n;
    vq_tail += 1;
    queued[n] = 1;
}

static void bag_push(int n) {
    bag[bag_head + bag_count] = n;
    bag_count += 1;
    inbag[n] = 1;
    if (bag_count > maxbag) {
        maxbag = bag_count;
    }
}

/* The DUP that owns an output wire, so a wire with no producer still leads to the node that
 * will eventually produce on it. */
static int binding_on(int w, int exclude) {
    int n;
    int p;
    for (n = 1; n < next_node; n += 1) { // GCOVR_EXCL_BR_LINE: an open wire is a DUP output
        if (n == exclude || !alive[n] || kind[n] != K_DUP) {
            continue;
        }
        for (p = 1; p <= 2; p += 1) {
            if (uf_find(slot_of(n, p)) == w) {
                return n;
            }
        }
    }
    return 0; /* GCOVR_EXCL_LINE: an open wire in these examples is always a DUP output */
}

/* A wire has a node at each end. Reduce the node that faces this one first, and if the wire
 * is still empty (its other end is a DUP output), the DUP that will fill it. */
static void visit_wire(int w, int from) {
    int n = principal_on(w, from);
    if (n != 0) {
        push_visit(n);
        return;
    }
    push_visit(binding_on(w, from));
}

static void visit_children(int n) {
    long v;
    switch (kind[n]) {
    case K_APP:
        visit_wire(wire(n, 1), n);
        if (principal_on(wire(n, 1), n) == 0) {
            visit_wire(wire(n, 2), n);
        }
        return;
    case K_DUP:
        visit_wire(wire(n, 0), n);
        return;
    case K_OP2:
        if (!num_on(wire(n, 1), &v)) {
            visit_wire(wire(n, 1), n);
        }
        if (!num_on(wire(n, 2), &v)) {
            visit_wire(wire(n, 2), n);
        }
        return;
    case K_FUN:
        if (fun_of[n] == FUN_IF) {
            visit_wire(wire(n, 1), n);
        } else if (!is_value(principal_on(wire(n, 1), n))) {
            visit_wire(wire(n, 1), n);
        }
        return;
    }
}

/* Visit a node: if it can fire, put it in the bag; otherwise look at its children. Nodes that
 * cannot fire yet are re-visited while the pass around them makes progress. */
static void drain_visits(void) {
    int npending;
    int added;
    int n;
    do {
        added = 0;
        npending = 0;
        while (vq_head < vq_tail) {
            n = vq[vq_head];
            vq_head += 1;
            queued[n] = 0;
            if (!alive[n]) {
                continue;
            }
            if (ready(n)) {
                if (!inbag[n]) {
                    bag_push(n);
                    added = 1;
                }
            } else {
                pending[npending] = n;
                npending += 1;
                visit_children(n);
            }
        }
        vq_head = 0;
        vq_tail = 0;
        for (n = 0; n < npending; n += 1) {
            push_visit(pending[n]);
        }
    } while (added);
}

/* After a rewrite, every node on a wire the rewrite touched is visited again. */
static void push_affected(void) {
    int i;
    int p;
    int n;
    for (i = 0; i < nconsumed; i += 1) {
        int c = consumed[i];
        for (p = 0; p < nports[c]; p += 1) {
            touched[uf_find(slot_of(c, p))] = 1;
        }
    }
    for (i = 0; i < nproduced; i += 1) {
        int c = produced[i];
        for (p = 0; p < nports[c]; p += 1) {
            touched[uf_find(slot_of(c, p))] = 1;
        }
    }
    for (n = 0; n < next_node; n += 1) {
        if (!alive[n]) {
            continue;
        }
        for (p = 0; p < nports[n]; p += 1) {
            if (touched[uf_find(slot_of(n, p))]) {
                push_visit(n);
                break;
            }
        }
    }
    for (i = 0; i < nconsumed; i += 1) {
        int c = consumed[i];
        for (p = 0; p < nports[c]; p += 1) {
            touched[uf_find(slot_of(c, p))] = 0;
        }
    }
    for (i = 0; i < nproduced; i += 1) {
        int c = produced[i];
        for (p = 0; p < nports[c]; p += 1) {
            touched[uf_find(slot_of(c, p))] = 0;
        }
    }
}

static void print_nodes(const char *tag, const int *list, int count) {
    int i;
    fprintf(stderr, "  %s:", tag);
    if (count == 0) {
        fprintf(stderr, " -");
    }
    for (i = 0; i < count; i += 1) {
        fprintf(stderr, " n%d", list[i]);
    }
    fprintf(stderr, "\n");
}

static void print_waiting(void) {
    int i;
    fprintf(stderr, "  visit stack:");
    for (i = vq_head; i < vq_tail; i += 1) {
        fprintf(stderr, " n%d", vq[i]);
    }
    fprintf(stderr, "\n");
}

static void print_bag(void) {
    int i;
    fprintf(stderr, "  redex bag:");
    if (bag_count == 0) {
        fprintf(stderr, " empty");
    }
    for (i = 0; i < bag_count; i += 1) {
        fprintf(stderr, " n%d", bag[bag_head + i]);
    }
    fprintf(stderr, "\n");
}

static void reduce_all(void) {
    int n;
    int rule_number = 0;
    reset_reduce_state();
    push_visit(principal_on(uf_find(root_slot), 0));
    drain_visits();
    while (bag_count > 0) {
        const char *rule;
        n = bag[bag_head];
        bag_head += 1;
        bag_count -= 1;
        inbag[n] = 0;
        nconsumed = 0;
        nproduced = 0;
        rule = rule_of[kind[n]](n);
        rewrites += 1;
        rule_number += 1;
        push_affected();
        fprintf(stderr, "rewrite %d: %s at n%d\n", rule_number, rule, n);
        if (rule_number == 1) {
            fprintf(stderr, "  (the first rewrite shows the counters; later ones show only the rule)\n");
        }
        print_nodes("consumed", consumed, nconsumed);
        print_nodes("created", produced, nproduced);
        print_waiting();
        print_bag();
        drain_visits();
    }
}

/* ------------------------------------------------------------------------------------------
 * Readback: the normal forms these examples reach are (print v) with v a number or a string,
 * so that is the shape the reader handles.
 * ---------------------------------------------------------------------------------------- */

static void render_value(char *buf, size_t cap, int w) {
    int n = principal_on(w, 0);
    if (kind[n] == K_NUM) {
        snprintf(buf, cap, "%ld", value[n]);
    } else {
        snprintf(buf, cap, "\"%s\"", text[n]);
    }
}

static void stage_net(const char *example) {
    fprintf(stderr, "== stage_net: the net of %s ==\n", example);
    dump_net("initial");
    fprintf(stderr, "root wire: w%d\n", id_of_wire(0, 0));
    fprintf(stderr, "initial redex bag:\n");
    push_visit(principal_on(uf_find(root_slot), 0));
    drain_visits();
    print_bag();
    fprintf(stderr, "  visit stack: empty\n");
}

static void stage_reduce(void) {
    fprintf(stderr, "== stage_reduce: local rewrites to normal form ==\n");
    reduce_all();
}

static void stage_normal(void) {
    fprintf(stderr, "== stage_normal: the normal-form net ==\n");
    dump_net("normal form");
    fprintf(stderr, "node count: %d\n", allocated - freed - 1);
    fprintf(stderr, "maximum redex bag: %d\n", maxbag);
}

static void stage_readback(void) {
    char buf[MAX_STR];
    int n = principal_on(uf_find(root_slot), 0);
    fprintf(stderr, "== stage_readback: the normal form as a term ==\n");
    render_value(buf, sizeof(buf), wire(n, 1));
    fprintf(stderr, "(print %s)\n", buf);
}

static void stage_run(void) {
    int n = principal_on(uf_find(root_slot), 0);
    int v = principal_on(wire(n, 1), n);
    fprintf(stderr, "== stage_run: print the result and count ==\n");
    if (kind[v] == K_NUM) {
        printf("%ld\n", value[v]);
    } else {
        printf("%s\n", text[v]);
    }
    fprintf(stderr, "rewrites: %ld\n", rewrites);
    fprintf(stderr, "nodes allocated: %d\n", allocated);
    fprintf(stderr, "nodes freed: %d\n", freed);
    fprintf(stderr, "maximum redex bag: %d\n", maxbag);
}

/* ------------------------------------------------------------------------------------------
 * The examples. The five that are not specific to this entry have the same program.lua as the
 * clang entry; the two here show annihilation and sharing.
 * ---------------------------------------------------------------------------------------- */

static struct term *fact_body(int n) {
    struct term *test = t_op(OP_LTN, t_var(n), t_num(2));
    struct term *one = t_num(1);
    struct term *recur = t_op(OP_MUL, t_var(n), t_call(-1, t_op(OP_SUB, t_var(n), t_num(1))));
    return t_if(test, one, recur);
}

static struct term *sum_body(int n) {
    struct term *test = t_op(OP_LTN, t_var(n), t_num(1));
    struct term *zero = t_num(0);
    struct term *recur = t_op(OP_ADD, t_var(n), t_call(-1, t_op(OP_SUB, t_var(n), t_num(1))));
    return t_if(test, zero, recur);
}

static struct term *example_term(const char *name) {
    if (strcmp(name, "hello") == 0) {
        return t_print(t_app(t_lam(new_var(), t_str("Hello, world!")), t_num(0)));
    }
    if (strcmp(name, "arithmetic") == 0) {
        return t_print(t_op(OP_SUB, t_op(OP_MUL, t_op(OP_ADD, t_num(2), t_num(3)), t_num(4)), t_num(6)));
    }
    if (strcmp(name, "branch") == 0) {
        return t_print(t_if(t_op(OP_LTN, t_num(3), t_num(5)), t_num(5), t_num(3)));
    }
    if (strcmp(name, "call") == 0) {
        int n = new_var();
        ndefs = 1;
        defs[0].param = n;
        defs[0].body = fact_body(n);
        return t_print(t_call(0, t_num(5)));
    }
    if (strcmp(name, "loop") == 0) {
        int n = new_var();
        ndefs = 1;
        defs[0].param = n;
        defs[0].body = sum_body(n);
        return t_print(t_call(0, t_num(10)));
    }
    if (strcmp(name, "annihilate") == 0) {
        int x = new_var();
        int y = new_var();
        return t_print(t_app(t_app(t_lam(x, t_app(t_var(x), t_var(x))), t_lam(y, t_var(y))), t_num(42)));
    }
    if (strcmp(name, "share") == 0) {
        int a = new_var();
        int b = new_var();
        return t_print(t_dup(new_label(), a, b,
                             t_op(OP_MUL, t_op(OP_ADD, t_num(2), t_num(3)), t_num(4)),
                             t_op(OP_ADD, t_var(a), t_var(b))));
    }
    return NULL;
}

static int build_program(const char *name) {
    struct term *t = example_term(name);
    struct env_stack e;
    int root;
    if (t == NULL) {
        return 0;
    }
    memset(&e, 0, sizeof(e));
    root = new_node(K_ROOT);
    root_slot = slot_of(root, 0);
    build(&e, t, wire(root, 0));
    free_term(t);
    return 1;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }
    if (!build_program(argv[1])) {
        fprintf(stderr, "unknown example: %s\n", argv[1]);
        return 2;
    }
    stage_net(argv[1]);
    stage_reduce();
    stage_normal();
    stage_readback();
    stage_run();
    free_defs();
    return 0;
}
