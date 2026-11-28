/*
 * ravi: a cut-down copy of Ravi, the typed Lua.
 *
 * Real Ravi keeps Lua's bytecode but adds a second family of opcodes for values whose type the
 * compiler knows: ADDII, ADDFF, MOVEI and so on. The parser records a bitmask of possible types
 * for every expression and every local, and the code generator picks the typed opcode when an
 * operand's mask is a single type and the inherited generic opcode otherwise. Both families run
 * in the one dispatch loop, with no guard and no second tier: a typed instruction trusts the type
 * map, and the checker has rejected the programs where that trust would be wrong.
 *
 * Usage: ./a.out <example> [code.bin]
 *   Prints the program's output on stdout and the intermediate form after each stage on the
 *   standard error stream. An interpreter generates no machine code, so the code.bin argument is
 *   ignored.
 *
 * Stages:
 *   stage_ast       build and print the typed abstract syntax tree of the example
 *   stage_typemap   infer a type mask for every local and every expression, bottom up
 *   stage_check     reject a store whose masks are disjoint, insert a widening conversion
 *   stage_bytecode  emit typed and generic opcodes, with a T or G tag on every instruction
 *   stage_run       run both families in one dispatch loop and print the counters
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------------------------------
 * Type masks, from src/lobject.h of Ravi
 *
 * Ravi keeps one bit per Lua type in a ravi_type_map and treats an unknown type as every bit.
 * This entry keeps the bits the examples need. "number" is Ravi's name for the float type.
 * ---------------------------------------------------------------------------------------- */

#define TM_NIL (1u << 0)
#define TM_BOOL (1u << 1)
#define TM_INT (1u << 2)
#define TM_FLT (1u << 3)
#define TM_STR (1u << 4)
#define TM_NUM (TM_INT | TM_FLT)
#define TM_ANY (TM_NIL | TM_BOOL | TM_INT | TM_FLT | TM_STR)

static const struct {
    unsigned mask;
    const char *name;
} type_names[] = {
    {TM_NIL, "nil"}, {TM_BOOL, "boolean"}, {TM_INT, "integer"}, {TM_FLT, "number"}, {TM_STR, "string"},
};

/* The name of a mask, in the order of raviY_typemap_string. */
static void mask_name(unsigned mask, char *buf, size_t size)
{
    size_t used = 0;
    if (mask == TM_ANY) {
        snprintf(buf, size, "any");
        return;
    }
    buf[0] = '\0';
    for (size_t i = 0; i < sizeof type_names / sizeof type_names[0]; i++) {
        if ((mask & type_names[i].mask) != 0) {
            used += (size_t)snprintf(buf + used, size - used, "%s%s", used == 0 ? "" : "|",
                                    type_names[i].name);
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * The typed AST. Ravi is a single-pass compiler, so in the real source this tree does not
 * exist: the parser builds expression descriptors that carry the mask and the code generator
 * consumes them immediately. The entry keeps the tree so that the typemap can be its own stage.
 * ---------------------------------------------------------------------------------------- */

enum expr_kind { E_INT, E_FLT, E_STR, E_LOCAL, E_BIN, E_CALL, E_NIL };
enum bin_op { B_ADD, B_SUB, B_MUL, B_DIV, B_LT };
enum stmt_kind { S_LOCAL, S_ASSIGN, S_IF, S_WHILE, S_FOR, S_RETURN, S_EXPR };

struct expr {
    enum expr_kind kind;
    unsigned mask; /* filled in by stage_typemap */
    long long ival;
    double fval;
    const char *sval;
    int local; /* E_LOCAL */
    int bop;   /* E_BIN */
    int func;  /* E_CALL: index into the program, or -1 for print */
    struct expr *a;
    struct expr *b;
    struct expr *args[4];
    int nargs;
};

struct stmt {
    enum stmt_kind kind;
    int local;       /* S_LOCAL, S_ASSIGN and S_FOR: index into the function's locals */
    struct expr *e;  /* initializer, assigned value, condition, return value or loop start */
    struct expr *limit; /* S_FOR: the limit, with the step always the constant 1 */
    struct stmt *body;  /* S_IF then arm, S_WHILE body, S_FOR body */
    struct stmt *els;   /* S_IF else arm */
    unsigned conv;      /* stage_check: a widening conversion before the store, or 0 */
    struct stmt *next;
};

#define MAX_LOCALS 32
#define MAX_FUNCS 4
#define MAX_EXPRS 1024
#define MAX_STMTS 512

struct local {
    const char *name;
    unsigned annot; /* declared mask, TM_ANY when the declaration has no annotation */
    unsigned mask;  /* after stage_typemap */
    int reg;        /* assigned by stage_bytecode */
};

#define MAX_CODE 1024
#define MAX_CONSTS 64

struct ins {
    unsigned char op;
    unsigned char a;
    unsigned char b;
    unsigned char c;
    int k; /* constant index, immediate or absolute jump target */
};

struct func {
    const char *name;
    unsigned ret; /* return annotation, TM_ANY when there is none */
    int nparams;
    struct local locals[MAX_LOCALS];
    int nlocals;
    struct stmt *body;
    /* filled in by stage_bytecode */
    int nregs;
    struct ins code[MAX_CODE];
    int ncode;
    long long cint[MAX_CONSTS];
    int nint;
    double cflt[MAX_CONSTS];
    int nflt;
    const char *cstr[MAX_CONSTS];
    int nstr;
};

struct program {
    const char *name;
    struct func funcs[MAX_FUNCS];
    int nfuncs;
    int main;
    int show_reject; /* print the rejected store that stage_check diagnoses */
};

static struct expr exprs[MAX_EXPRS];
static int nexprs;
static struct stmt stmts[MAX_STMTS];
static int nstmts;

static struct expr *new_expr(enum expr_kind kind)
{
    struct expr *e = &exprs[nexprs++];
    memset(e, 0, sizeof *e);
    e->kind = kind;
    return e;
}

static struct stmt *new_stmt(enum stmt_kind kind)
{
    struct stmt *s = &stmts[nstmts++];
    memset(s, 0, sizeof *s);
    s->kind = kind;
    return s;
}

static struct expr *mk_int(long long v)
{
    struct expr *e = new_expr(E_INT);
    e->ival = v;
    return e;
}

static struct expr *mk_flt(double v)
{
    struct expr *e = new_expr(E_FLT);
    e->fval = v;
    return e;
}

static struct expr *mk_str(const char *s)
{
    struct expr *e = new_expr(E_STR);
    e->sval = s;
    return e;
}

static struct expr *mk_nil(void)
{
    return new_expr(E_NIL);
}

static struct expr *mk_local(int idx)
{
    struct expr *e = new_expr(E_LOCAL);
    e->local = idx;
    return e;
}

static struct expr *mk_bin(int bop, struct expr *a, struct expr *b)
{
    struct expr *e = new_expr(E_BIN);
    e->bop = bop;
    e->a = a;
    e->b = b;
    return e;
}

static struct expr *mk_call(int fid, struct expr *arg)
{
    struct expr *e = new_expr(E_CALL);
    e->func = fid;
    if (arg != NULL) {
        e->args[0] = arg;
        e->nargs = 1;
    }
    return e;
}

static int add_local(struct func *f, const char *name, unsigned annot)
{
    struct local *l = &f->locals[f->nlocals];
    l->name = name;
    l->annot = annot;
    l->mask = annot;
    l->reg = -1;
    return f->nlocals++;
}

static struct func *add_func(struct program *p, const char *name)
{
    struct func *f = &p->funcs[p->nfuncs++];
    memset(f, 0, sizeof *f);
    f->name = name;
    f->ret = TM_ANY;
    return f;
}

static struct stmt *tail(struct stmt *head)
{
    while (head->next != NULL) {
        head = head->next;
    }
    return head;
}

static void append(struct stmt **head, struct stmt *s)
{
    if (*head == NULL) {
        *head = s;
    } else {
        tail(*head)->next = s;
    }
}
static struct stmt *st_local(int idx, struct expr *init)
{
    struct stmt *s = new_stmt(S_LOCAL);
    s->local = idx;
    s->e = init;
    return s;
}

static struct stmt *st_assign(int idx, struct expr *val)
{
    struct stmt *s = new_stmt(S_ASSIGN);
    s->local = idx;
    s->e = val;
    return s;
}

static struct stmt *st_if(struct expr *cond, struct stmt *body, struct stmt *els)
{
    struct stmt *s = new_stmt(S_IF);
    s->e = cond;
    s->body = body;
    s->els = els;
    return s;
}

static struct stmt *st_while(struct expr *cond, struct stmt *body)
{
    struct stmt *s = new_stmt(S_WHILE);
    s->e = cond;
    s->body = body;
    return s;
}

static struct stmt *st_for(int idx, struct expr *init, struct expr *limit, struct stmt *body)
{
    struct stmt *s = new_stmt(S_FOR);
    s->local = idx;
    s->e = init;
    s->limit = limit;
    s->body = body;
    return s;
}

static struct stmt *st_return(struct expr *val)
{
    struct stmt *s = new_stmt(S_RETURN);
    s->e = val;
    return s;
}

static struct stmt *st_expr(struct expr *val)
{
    struct stmt *s = new_stmt(S_EXPR);
    s->e = val;
    return s;
}

/* ------------------------------------------------------------------------------------------
 * The examples. Each one is the hardcoded translation of its examples/<name>/program.lua,
 * with the type annotations a Ravi programmer would write. The annotations are not in the Lua
 * file, because real lua5.4 has to run it to produce expected.txt.
 * ---------------------------------------------------------------------------------------- */

/* print("Hello, world!") */
static void build_hello(struct program *p)
{
    struct func *f = add_func(p, "main");
    p->main = 0;
    append(&f->body, st_expr(mk_call(-1, mk_str("Hello, world!"))));
}

/* print((2 + 3) * 4 - 6) */
static void build_arithmetic(struct program *p)
{
    struct func *f = add_func(p, "main");
    p->main = 0;
    struct expr *sum = mk_bin(B_ADD, mk_int(2), mk_int(3));
    struct expr *prod = mk_bin(B_MUL, sum, mk_int(4));
    struct expr *diff = mk_bin(B_SUB, prod, mk_int(6));
    append(&f->body, st_expr(mk_call(-1, diff)));
}

/* local a: integer = 3; local b: integer = 5; if a < b then print(b) else print(a) end */
static void build_branch(struct program *p)
{
    struct func *f = add_func(p, "main");
    p->main = 0;
    int a = add_local(f, "a", TM_INT);
    int b = add_local(f, "b", TM_INT);
    append(&f->body, st_local(a, mk_int(3)));
    append(&f->body, st_local(b, mk_int(5)));
    struct expr *cond = mk_bin(B_LT, mk_local(a), mk_local(b));
    struct stmt *then_arm = st_expr(mk_call(-1, mk_local(b)));
    struct stmt *else_arm = st_expr(mk_call(-1, mk_local(a)));
    append(&f->body, st_if(cond, then_arm, else_arm));
}

/* local sum = 0; local i = 1; while i < 11 do sum = sum + i; i = i + 1 end; print(sum) */
static void build_loop(struct program *p)
{
    struct func *f = add_func(p, "main");
    p->main = 0;
    int sum = add_local(f, "sum", TM_ANY);
    int i = add_local(f, "i", TM_ANY);
    append(&f->body, st_local(sum, mk_int(0)));
    append(&f->body, st_local(i, mk_int(1)));
    struct stmt *body = NULL;
    append(&body, st_assign(sum, mk_bin(B_ADD, mk_local(sum), mk_local(i))));
    append(&body, st_assign(i, mk_bin(B_ADD, mk_local(i), mk_int(1))));
    append(&f->body, st_while(mk_bin(B_LT, mk_local(i), mk_int(11)), body));
    append(&f->body, st_expr(mk_call(-1, mk_local(sum))));
}

/* local function fact(n: integer): integer ... end; print(fact(5)) */
static void build_call(struct program *p)
{
    struct func *fact = add_func(p, "fact");
    fact->ret = TM_INT;
    int n = add_local(fact, "n", TM_INT);
    fact->nparams = 1;
    struct stmt *base = st_return(mk_int(1));
    append(&fact->body, st_if(mk_bin(B_LT, mk_local(n), mk_int(2)), base, NULL));
    struct expr *arg = mk_bin(B_SUB, mk_local(n), mk_int(1));
    struct expr *rec = mk_call(0, arg);
    append(&fact->body, st_return(mk_bin(B_MUL, mk_local(n), rec)));

    struct func *main_fn = add_func(p, "main");
    p->main = 1;
    append(&main_fn->body, st_expr(mk_call(-1, mk_call(0, mk_int(5)))));
}

/* local sum: integer = 0; for i = 1, 10 do sum = sum + i end; print(sum) */
static void build_typedloop(struct program *p)
{
    struct func *f = add_func(p, "main");
    p->main = 0;
    int sum = add_local(f, "sum", TM_INT);
    int i = add_local(f, "i", TM_ANY); /* fornum gives it the bounds' type in stage_typemap */
    append(&f->body, st_local(sum, mk_int(0)));
    struct stmt *body = st_assign(sum, mk_bin(B_ADD, mk_local(sum), mk_local(i)));
    append(&f->body, st_for(i, mk_int(1), mk_int(10), body));
    append(&f->body, st_expr(mk_call(-1, mk_local(sum))));
}

/* Mixed types in one function: an any result is narrowed at the store, and the same +
 * operator is typed in one place and generic in another. The float for loop has no typed
 * form in this entry, so it runs on the generic FORPREP and FORLOOP. */
static void build_mixed(struct program *p)
{
    struct func *f = add_func(p, "f");
    f->ret = TM_INT;
    int n = add_local(f, "n", TM_ANY);
    f->nparams = 1;
    int a = add_local(f, "a", TM_INT);
    int b = add_local(f, "b", TM_INT);
    int h = add_local(f, "h", TM_FLT);
    int g = add_local(f, "g", TM_FLT);
    int z = add_local(f, "z", TM_FLT);
    int j = add_local(f, "j", TM_FLT);
    int k = add_local(f, "k", TM_FLT);
    int m = add_local(f, "m", TM_FLT);
    int p2 = add_local(f, "p", TM_ANY);
    int c = add_local(f, "c", TM_ANY);
    int r = add_local(f, "r", TM_ANY);
    int t = add_local(f, "t", TM_ANY);
    int w = add_local(f, "w", TM_INT);
    int d = add_local(f, "d", TM_NUM);
    int x = add_local(f, "x", TM_ANY); /* fornum gives it the bounds' type */
    int y = add_local(f, "y", TM_ANY); /* unequal bounds also leave it any */
    int nn = add_local(f, "nn", TM_ANY);
    int ss = add_local(f, "ss", TM_ANY);

    append(&f->body, st_local(nn, mk_nil()));
    append(&f->body, st_local(a, mk_bin(B_ADD, mk_local(n), mk_int(1))));
    append(&f->body, st_local(b, mk_bin(B_ADD, mk_local(a), mk_int(2))));
    append(&f->body, st_local(h, mk_bin(B_DIV, mk_local(n), mk_int(2))));
    append(&f->body, st_local(g, mk_bin(B_ADD, mk_local(h), mk_flt(1.0))));
    append(&f->body, st_local(z, mk_flt(0.0)));
    append(&f->body, st_local(j, mk_bin(B_DIV, mk_local(a), mk_int(2))));
    append(&f->body, st_local(k, mk_bin(B_MUL, mk_local(h), mk_flt(2.0))));
    append(&f->body, st_local(m, mk_bin(B_SUB, mk_local(k), mk_flt(1.0))));
    append(&f->body, st_local(p2, mk_bin(B_ADD, mk_local(h), mk_local(n))));
    append(&f->body, st_local(c, mk_bin(B_MUL, mk_local(n), mk_int(2))));
    append(&f->body, st_local(r, mk_bin(B_SUB, mk_local(n), mk_int(1))));
    append(&f->body, st_local(t, mk_bin(B_MUL, mk_local(h), mk_local(n))));
    append(&f->body, st_local(ss, mk_bin(B_SUB, mk_local(h), mk_int(1))));
    append(&f->body, st_local(w, mk_local(p2)));
    append(&f->body, st_local(d, mk_local(ss)));
    append(&f->body, st_if(mk_local(nn), NULL, NULL));
    append(&f->body, st_if(mk_local(n), NULL, NULL));
    append(&f->body, st_if(mk_bin(B_LT, mk_local(n), mk_int(0)),
                           st_expr(mk_call(-1, mk_int(1))), NULL));
    append(&f->body, st_if(mk_bin(B_LT, mk_local(n), mk_int(3)),
                           st_assign(b, mk_bin(B_ADD, mk_local(b), mk_int(1))), NULL));
    append(&f->body, st_if(mk_bin(B_LT, mk_local(m), mk_flt(4.0)),
                           st_assign(b, mk_bin(B_ADD, mk_local(b), mk_int(1))), NULL));
    struct stmt *loop = st_assign(b, mk_bin(B_ADD, mk_local(b), mk_int(1)));
    append(&f->body, st_for(x, mk_flt(1.0), mk_flt(3.0), loop));
    struct stmt *loop2 = st_assign(b, mk_bin(B_ADD, mk_local(b), mk_int(1)));
    append(&f->body, st_for(y, mk_int(1), mk_flt(2.5), loop2));
    append(&f->body, st_expr(mk_call(-1, mk_local(a))));
    append(&f->body, st_expr(mk_call(-1, mk_local(m))));
    append(&f->body, st_expr(mk_call(-1, mk_local(p2))));
    append(&f->body, st_expr(mk_call(-1, mk_local(r))));
    append(&f->body, st_expr(mk_call(-1, mk_local(t))));
    append(&f->body, st_expr(mk_call(-1, mk_local(z))));
    append(&f->body, st_expr(mk_call(-1, mk_local(j))));
    append(&f->body, st_expr(mk_call(-1, mk_local(c))));
    append(&f->body, st_expr(mk_call(-1, mk_bin(B_LT, mk_local(n), mk_int(3)))));
    append(&f->body, st_expr(mk_call(-1, mk_bin(B_LT, mk_local(n), mk_int(0)))));
    append(&f->body, st_expr(mk_call(-1, mk_bin(B_LT, mk_local(n), mk_int(6)))));
    append(&f->body, st_expr(mk_call(-1, mk_bin(B_ADD, mk_local(n), mk_flt(1.0)))));
    append(&f->body, st_expr(mk_call(-1, mk_local(nn))));
    append(&f->body, st_expr(mk_call(-1, mk_bin(B_ADD, mk_local(t), mk_local(a)))));
    append(&f->body, st_expr(mk_call(-1, mk_bin(B_SUB, mk_local(a), mk_int(1)))));
    append(&f->body, st_expr(mk_call(-1, mk_bin(B_MUL, mk_local(a), mk_int(3)))));
    append(&f->body, st_expr(mk_call(-1, mk_bin(B_DIV, mk_local(h), mk_flt(2.0)))));
    append(&f->body, st_expr(mk_call(-1, mk_local(ss))));
    append(&f->body, st_return(mk_local(b)));

    struct func *nop = add_func(p, "nop");
    nop->ret = TM_NIL;
    append(&nop->body, st_return(NULL));

    struct func *main_fn = add_func(p, "main");
    p->main = 2;
    append(&main_fn->body, st_expr(mk_call(-1, mk_call(0, mk_int(5)))));
    append(&main_fn->body, st_expr(mk_call(1, NULL)));
    append(&main_fn->body, st_expr(mk_call(-1, mk_str("a"))));
    append(&main_fn->body, st_expr(mk_call(-1, mk_str("a"))));
    append(&main_fn->body, st_expr(mk_call(-1, mk_str("b"))));
    append(&main_fn->body, st_expr(mk_call(-1, NULL)));
}

struct example {
    const char *name;
    void (*build)(struct program *);
    int show_reject;
};

static const struct example examples[] = {
    {"hello", build_hello, 0},       {"arithmetic", build_arithmetic, 0},
    {"branch", build_branch, 0},     {"loop", build_loop, 0},
    {"call", build_call, 0},         {"typedloop", build_typedloop, 0},
    {"mixed", build_mixed, 1},
};

/* ------------------------------------------------------------------------------------------
 * stage_ast: the typed tree, in a Lua-like syntax with the annotations spelled out
 * ---------------------------------------------------------------------------------------- */

static const char *op_text(int bop)
{
    switch (bop) {
    case B_ADD:
        return "+";
    case B_SUB:
        return "-";
    case B_MUL:
        return "*";
    case B_DIV:
        return "/";
    default:
        return "<";
    }
}

static const char *annot_text(unsigned mask, char *buf, size_t size)
{
    mask_name(mask, buf, size);
    return buf;
}

static void indent(int depth)
{
    for (int i = 0; i < depth; i++) {
        fputs("  ", stderr);
    }
}

static void print_expr_src(const struct program *p, const struct func *f, const struct expr *e)
{
    switch (e->kind) {
    case E_INT:
        fprintf(stderr, "%lld", e->ival);
        break;
    case E_FLT:
        fprintf(stderr, "%.1f", e->fval);
        break;
    case E_STR:
        fprintf(stderr, "\"%s\"", e->sval);
        break;
    case E_LOCAL:
        fprintf(stderr, "%s", f->locals[e->local].name);
        break;
    case E_BIN:
        fprintf(stderr, "(");
        print_expr_src(p, f, e->a);
        fprintf(stderr, " %s ", op_text(e->bop));
        print_expr_src(p, f, e->b);
        fprintf(stderr, ")");
        break;
    case E_CALL:
        fprintf(stderr, "%s(", e->func < 0 ? "print" : p->funcs[e->func].name);
        if (e->nargs != 0) {
            print_expr_src(p, f, e->args[0]);
        }
        fputs(")", stderr);
        break;
    default: /* E_NIL */
        fputs("nil", stderr);
        break;
    }
}

static void print_stmt_src(const struct program *p, const struct func *f, const struct stmt *s,
                           int depth);

static void print_arm(const struct program *p, const struct func *f, struct stmt *s, int depth)
{
    for (; s != NULL; s = s->next) {
        print_stmt_src(p, f, s, depth);
    }
}

static void print_stmt_src(const struct program *p, const struct func *f, const struct stmt *s,
                           int depth)
{
    char buf[64];
    indent(depth);
    switch (s->kind) {
    case S_LOCAL:
        fprintf(stderr, "local %s", f->locals[s->local].name);
        if (f->locals[s->local].annot != TM_ANY) {
            fprintf(stderr, ": %s", annot_text(f->locals[s->local].annot, buf, sizeof buf));
        }
        fputs(" = ", stderr);
        print_expr_src(p, f, s->e);
        fputs("\n", stderr);
        break;
    case S_ASSIGN:
        fprintf(stderr, "%s = ", f->locals[s->local].name);
        print_expr_src(p, f, s->e);
        fputs("\n", stderr);
        break;
    case S_IF:
        fputs("if ", stderr);
        print_expr_src(p, f, s->e);
        fputs(" then\n", stderr);
        print_arm(p, f, s->body, depth + 1);
        if (s->els != NULL) {
            indent(depth);
            fputs("else\n", stderr);
            print_arm(p, f, s->els, depth + 1);
        }
        indent(depth);
        fputs("end\n", stderr);
        break;
    case S_WHILE:
        fputs("while ", stderr);
        print_expr_src(p, f, s->e);
        fputs(" do\n", stderr);
        print_arm(p, f, s->body, depth + 1);
        indent(depth);
        fputs("end\n", stderr);
        break;
    case S_FOR:
        fprintf(stderr, "for %s = ", f->locals[s->local].name);
        print_expr_src(p, f, s->e);
        fputs(", ", stderr);
        print_expr_src(p, f, s->limit);
        fputs(" do\n", stderr);
        print_arm(p, f, s->body, depth + 1);
        indent(depth);
        fputs("end\n", stderr);
        break;
    case S_RETURN:
        fputs("return", stderr);
        if (s->e != NULL) {
            fputc(' ', stderr);
            print_expr_src(p, f, s->e);
        }
        fputc('\n', stderr);
        break;
    default:
        print_expr_src(p, f, s->e);
        fputc('\n', stderr);
        break;
    }
}

static void stage_ast(const struct program *p)
{
    char buf[64];
    fprintf(stderr, "== stage_ast: the typed tree of %s ==\n", p->name);
    for (int i = 0; i < p->nfuncs; i++) {
        const struct func *f = &p->funcs[i];
        fprintf(stderr, "function %s(", f->name);
        if (f->nparams != 0) {
            fprintf(stderr, "%s", f->locals[0].name);
            if (f->locals[0].annot != TM_ANY) {
                fprintf(stderr, ": %s", annot_text(f->locals[0].annot, buf, sizeof buf));
            }
        }
        fputc(')', stderr);
        if (f->ret != TM_ANY) {
            fprintf(stderr, ": %s", annot_text(f->ret, buf, sizeof buf));
        }
        fputc('\n', stderr);
        print_arm(p, f, f->body, 1);
        fputs("end\n", stderr);
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_typemap: the bitmask of possible types of every local and every expression.
 *
 * Ravi's parser writes the mask into each expdesc as it builds it, so the inference is bottom
 * up inside the parser. Locals get their declared annotation; an unannotated local stays any,
 * because Ravi does not infer a type for it from its initializer. A numeric for gives its four
 * control variables the type of the bounds when all the bounds have the same one (fornum).
 * ---------------------------------------------------------------------------------------- */

static unsigned result_mask(int bop, unsigned m1, unsigned m2)
{
    int both_int = (m1 == TM_INT) && (m2 == TM_INT);
    if (bop == B_LT) {
        return TM_BOOL;
    }
    if (bop == B_DIV) {
        return both_int ? TM_FLT : TM_ANY;
    }
    if (both_int) {
        return TM_INT;
    }
    if (m1 == TM_FLT && m2 == TM_FLT) {
        return TM_FLT;
    }
    return TM_ANY;
}

static unsigned for_type(unsigned init, unsigned limit)
{
    if (limit != init) {
        return TM_ANY;
    }
    return init;
}

static void infer_expr(const struct func *f, struct expr *e)
{
    switch (e->kind) {
    case E_INT:
        e->mask = TM_INT;
        break;
    case E_FLT:
        e->mask = TM_FLT;
        break;
    case E_STR:
        e->mask = TM_STR;
        break;
    case E_LOCAL:
        e->mask = f->locals[e->local].mask;
        break;
    case E_BIN:
        infer_expr(f, e->a);
        infer_expr(f, e->b);
        e->mask = result_mask(e->bop, e->a->mask, e->b->mask);
        break;
    case E_CALL:
        if (e->nargs != 0) {
            infer_expr(f, e->args[0]);
        }
        e->mask = e->func < 0 ? TM_NIL : TM_ANY;
        break;
    default: /* E_NIL */
        e->mask = TM_NIL;
        break;
    }
}

static void infer_stmt(struct func *f, struct stmt *s)
{
    for (; s != NULL; s = s->next) {
        // GCOVR_EXCL_BR_START: every stmt_kind has a case, so the default edge cannot run
        switch (s->kind) {
        // GCOVR_EXCL_BR_STOP
        case S_LOCAL:
        case S_ASSIGN:
            infer_expr(f, s->e);
            break;
        case S_IF:
            infer_expr(f, s->e);
            infer_stmt(f, s->body);
            infer_stmt(f, s->els);
            break;
        case S_WHILE:
            infer_expr(f, s->e);
            infer_stmt(f, s->body);
            break;
        case S_FOR:
            infer_expr(f, s->e);
            infer_expr(f, s->limit);
            f->locals[s->local].mask = for_type(s->e->mask, s->limit->mask);
            infer_stmt(f, s->body);
            break;
        case S_RETURN:
        case S_EXPR:
            if (s->e != NULL) {
                infer_expr(f, s->e);
            }
            break;
        }
    }
}

static const struct program *typing_program;

static const char *call_name(int func)
{
    return typing_program->funcs[func].name;
}

static void print_stmt_typemap(const struct func *f, const struct stmt *s, int depth);

static void print_expr_typemap(const struct func *f, const struct expr *e, int depth)
{
    char buf[64];
    indent(depth);
    switch (e->kind) {
    case E_INT:
        fprintf(stderr, "%lld", e->ival);
        break;
    case E_FLT:
        fprintf(stderr, "%.1f", e->fval);
        break;
    case E_STR:
        fprintf(stderr, "\"%s\"", e->sval);
        break;
    case E_LOCAL:
        fprintf(stderr, "%s", f->locals[e->local].name);
        break;
    case E_BIN:
        fprintf(stderr, "(%s)", op_text(e->bop));
        break;
    case E_CALL:
        fprintf(stderr, "call %s", e->func < 0 ? "print" : call_name(e->func));
        break;
    default: /* E_NIL */
        fputs("nil", stderr);
        break;
    }
    fprintf(stderr, " : %s\n", annot_text(e->mask, buf, sizeof buf));
    if (e->kind == E_BIN) {
        print_expr_typemap(f, e->a, depth + 1);
    }
    if (e->kind == E_BIN) {
        print_expr_typemap(f, e->b, depth + 1);
    }
    if (e->nargs != 0) {
        print_expr_typemap(f, e->args[0], depth + 1);
    }
}

static void print_arm_typemap(const struct func *f, struct stmt *s, int depth)
{
    for (; s != NULL; s = s->next) {
        print_stmt_typemap(f, s, depth);
    }
}

static void print_stmt_typemap(const struct func *f, const struct stmt *s, int depth)
{
    char buf[64];
    indent(depth);
    switch (s->kind) {
    case S_LOCAL:
        fprintf(stderr, "local %s : %s\n", f->locals[s->local].name,
                annot_text(f->locals[s->local].mask, buf, sizeof buf));
        print_expr_typemap(f, s->e, depth + 1);
        break;
    case S_ASSIGN:
        fprintf(stderr, "%s = ...\n", f->locals[s->local].name);
        print_expr_typemap(f, s->e, depth + 1);
        break;
    case S_IF:
        fputs("if ...\n", stderr);
        print_expr_typemap(f, s->e, depth + 1);
        fputs("then\n", stderr);
        print_arm_typemap(f, s->body, depth + 1);
        if (s->els != NULL) {
            indent(depth);
            fputs("else\n", stderr);
            print_arm_typemap(f, s->els, depth + 1);
        }
        break;
    case S_WHILE:
        fputs("while ...\n", stderr);
        print_expr_typemap(f, s->e, depth + 1);
        fputs("body\n", stderr);
        print_arm_typemap(f, s->body, depth + 1);
        break;
    case S_FOR:
        fprintf(stderr, "for %s : %s (from the bounds)\n", f->locals[s->local].name,
                annot_text(f->locals[s->local].mask, buf, sizeof buf));
        print_expr_typemap(f, s->e, depth + 1);
        print_expr_typemap(f, s->limit, depth + 1);
        fputs("body\n", stderr);
        print_arm_typemap(f, s->body, depth + 1);
        break;
    case S_RETURN:
        fputs("return ...\n", stderr);
        if (s->e != NULL) {
            print_expr_typemap(f, s->e, depth + 1);
        }
        break;
    default:
        fputs("call ...\n", stderr);
        print_expr_typemap(f, s->e, depth + 1);
        break;
    }
}

static void stage_typemap(struct program *p)
{
    char buf[64];
    fprintf(stderr, "== stage_typemap: a mask for every local and expression, bottom up ==\n");
    for (int i = 0; i < p->nfuncs; i++) {
        struct func *f = &p->funcs[i];
        for (int j = 0; j < f->nlocals; j++) {
            f->locals[j].mask = f->locals[j].annot;
        }
        infer_stmt(f, f->body);
        typing_program = p;
        fprintf(stderr, "function %s\n", f->name);
        for (int j = 0; j < f->nparams; j++) {
            fprintf(stderr, "  param %s : %s\n", f->locals[j].name,
                    annot_text(f->locals[j].mask, buf, sizeof buf));
        }
        print_arm_typemap(f, f->body, 1);
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_check: the store check of check_valid_store, and the operand check that goes with it.
 *
 * A store into an annotated local accepts an expression of exactly that type. An expression
 * whose mask is wider (any) gets a conversion instruction, exactly as check_valid_store emits
 * OP_RAVI_TOINT or OP_RAVI_TOFLT. Masks that share no bit are rejected. The examples are all
 * well typed, so the rejection is shown on a small program built for it at the end of the
 * stage, the way the borrow checker entry shows a program its analysis turns down.
 * ---------------------------------------------------------------------------------------- */

static int rejected_stores;

static void check_store(struct func *f, struct stmt *s, int local)
{
    char from[64];
    char to[64];
    unsigned target = f->locals[local].annot;
    if (target == TM_ANY) {
        return;
    }
    if (s->e->mask == target) {
        return;
    }
    if (s->e->mask == TM_ANY) {
        s->conv = target;
        fprintf(stderr, "  %s: local %s: insert TO%s\n", f->name, f->locals[local].name,
                target == TM_INT ? "INT" : "FLT");
        return;
    }
    mask_name(s->e->mask, from, sizeof from);
    mask_name(target, to, sizeof to);
    fprintf(stderr, "  %s: local %s: rejected, %s cannot be stored in %s\n", f->name,
            f->locals[local].name, from, to);
    rejected_stores++;
}

static void check_expr(struct func *f, struct expr *e);

static void check_operands(const struct func *f, const struct expr *e)
{
    char buf[64];
    if (e->kind != E_BIN || e->bop == B_LT) {
        return;
    }
    int bad = ((e->a->mask & TM_NUM) == 0) + ((e->b->mask & TM_NUM) == 0);
    if (bad != 0) {
        mask_name(e->a->mask & TM_NUM ? e->b->mask : e->a->mask, buf, sizeof buf);
        fprintf(stderr, "  %s: arithmetic on a %s operand is rejected\n", f->name, buf);
        rejected_stores++;
    }
}

static void check_expr(struct func *f, struct expr *e)
{
    switch (e->kind) {
    case E_BIN:
        check_expr(f, e->a);
        check_expr(f, e->b);
        break;
    case E_CALL:
        if (e->nargs != 0) {
            check_expr(f, e->args[0]);
        }
        break;
    default:
        break;
    }
    check_operands(f, e);
}

static void check_stmt(struct func *f, struct stmt *s)
{
    for (; s != NULL; s = s->next) {
        // GCOVR_EXCL_BR_START: every stmt_kind has a case, so the default edge cannot run
        switch (s->kind) {
        // GCOVR_EXCL_BR_STOP
        case S_LOCAL:
        case S_ASSIGN:
            check_expr(f, s->e);
            check_store(f, s, s->local);
            break;
        case S_IF:
            check_expr(f, s->e);
            check_stmt(f, s->body);
            check_stmt(f, s->els);
            break;
        case S_WHILE:
            check_expr(f, s->e);
            check_stmt(f, s->body);
            break;
        case S_FOR:
            check_expr(f, s->e);
            check_expr(f, s->limit);
            check_stmt(f, s->body);
            break;
        case S_RETURN:
        case S_EXPR:
            if (s->e != NULL) {
                check_expr(f, s->e);
            }
            break;
        }
    }
}

static void stage_check(struct program *p)
{
    fprintf(stderr, "== stage_check: stores and widening conversions ==\n");
    for (int i = 0; i < p->nfuncs; i++) {
        check_stmt(&p->funcs[i], p->funcs[i].body);
    }

    if (p->show_reject != 0) {
        struct func demo;
        memset(&demo, 0, sizeof demo);
        demo.name = "rejected";
        int n = add_local(&demo, "n", TM_INT);
        fprintf(stderr, "== stage_check: a program this checker rejects ==\n");
        struct expr *one = mk_str("one");
        one->mask = TM_STR;
        struct expr *two = mk_str("two");
        two->mask = TM_STR;
        struct expr *sum = mk_bin(B_ADD, one, two);
        sum->mask = TM_ANY;
        check_expr(&demo, sum);
        struct expr *one_num = mk_int(1);
        one_num->mask = TM_INT;
        struct expr *mixed = mk_bin(B_ADD, one_num, two);
        mixed->mask = TM_ANY;
        check_expr(&demo, mixed);
        struct expr *word = mk_str("no");
        word->mask = TM_STR;
        struct stmt *store = st_assign(n, word);
        check_store(&demo, store, n);
        fprintf(stderr, "  rejected stores: %d, so no bytecode is emitted for this program\n",
                rejected_stores);
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_bytecode: one instruction set with two families
 *
 * The typed opcodes are the ones Ravi adds in src/lopcodes.h: an integer and a float variant of
 * every arithmetic and comparison, a typed move, the conversions, and the typed numeric for
 * with step 1. The generic opcodes are the inherited Lua 5.3 ones. A typed instruction does not
 * check its operands: the type map has already proved them.
 * ---------------------------------------------------------------------------------------- */

enum opcode {
    OP_LOADI,
    OP_LOADF,
    OP_LOADS,
    OP_LOADIZ,
    OP_LOADFZ,
    OP_LOADNIL,
    OP_MOVE,
    OP_MOVEI,
    OP_MOVEF,
    OP_TOINT,
    OP_TOFLT,
    OP_ADD,
    OP_SUB,
    OP_MUL,
    OP_DIV,
    OP_LT,
    OP_ADDII,
    OP_SUBII,
    OP_MULII,
    OP_DIVII,
    OP_ADDFF,
    OP_SUBFF,
    OP_MULFF,
    OP_DIVFF,
    OP_LT_II,
    OP_LT_FF,
    OP_FORPREP,
    OP_FORLOOP,
    OP_FORPREP_I1,
    OP_FORLOOP_I1,
    OP_JMP,
    OP_JMPIFNOT,
    OP_CALL,
    OP_RETURN,
    OP_RETURN0,
    OP_COUNT
};

static const struct {
    const char *name;
    char family; /* 'T' typed, 'G' generic or shared core */
    int numeric; /* a generic numeric opcode, the ones a typed family replaces */
} opinfo[OP_COUNT] = {
    [OP_LOADI] = {"LOADI", 'G', 0},       [OP_LOADF] = {"LOADF", 'G', 0},
    [OP_LOADS] = {"LOADS", 'G', 0},       [OP_LOADIZ] = {"LOADIZ", 'T', 0},
    [OP_LOADFZ] = {"LOADFZ", 'T', 0},     [OP_LOADNIL] = {"LOADNIL", 'G', 0},
    [OP_MOVE] = {"MOVE", 'G', 0},         [OP_MOVEI] = {"MOVEI", 'T', 0},
    [OP_MOVEF] = {"MOVEF", 'T', 0},       [OP_TOINT] = {"TOINT", 'T', 0},
    [OP_TOFLT] = {"TOFLT", 'T', 0},       [OP_ADD] = {"ADD", 'G', 1},
    [OP_SUB] = {"SUB", 'G', 1},           [OP_MUL] = {"MUL", 'G', 1},
    [OP_DIV] = {"DIV", 'G', 1},           [OP_LT] = {"LT", 'G', 1},
    [OP_ADDII] = {"ADDII", 'T', 1},       [OP_SUBII] = {"SUBII", 'T', 1},
    [OP_MULII] = {"MULII", 'T', 1},       [OP_DIVII] = {"DIVII", 'T', 1},
    [OP_ADDFF] = {"ADDFF", 'T', 1},       [OP_SUBFF] = {"SUBFF", 'T', 1},
    [OP_MULFF] = {"MULFF", 'T', 1},       [OP_DIVFF] = {"DIVFF", 'T', 1},
    [OP_LT_II] = {"LT_II", 'T', 1},       [OP_LT_FF] = {"LT_FF", 'T', 1},
    [OP_FORPREP] = {"FORPREP", 'G', 1},   [OP_FORLOOP] = {"FORLOOP", 'G', 1},
    [OP_FORPREP_I1] = {"FORPREP_I1", 'T', 1},
    [OP_FORLOOP_I1] = {"FORLOOP_I1", 'T', 1},
    [OP_JMP] = {"JMP", 'G', 0},           [OP_JMPIFNOT] = {"JMPIFNOT", 'G', 0},
    [OP_CALL] = {"CALL", 'G', 0},         [OP_RETURN] = {"RETURN", 'G', 0},
    [OP_RETURN0] = {"RETURN0", 'G', 0},
};

static const enum opcode gen_ops[5] = {OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_LT};
static const enum opcode ii_ops[5] = {OP_ADDII, OP_SUBII, OP_MULII, OP_DIVII, OP_LT_II};
static const enum opcode ff_ops[5] = {OP_ADDFF, OP_SUBFF, OP_MULFF, OP_DIVFF, OP_LT_FF};

struct gen {
    struct func *f;
    int freereg;
};

static int add_int(struct func *f, long long v)
{
    for (int i = 0; i < f->nint; i++) {
        if (f->cint[i] == v) {
            return i;
        }
    }
    f->cint[f->nint] = v;
    return f->nint++;
}

static int add_flt(struct func *f, double v)
{
    for (int i = 0; i < f->nflt; i++) {
        if (f->cflt[i] == v) {
            return i;
        }
    }
    f->cflt[f->nflt] = v;
    return f->nflt++;
}

static int add_str(struct func *f, const char *v)
{
    for (int i = 0; i < f->nstr; i++) {
        if (strcmp(f->cstr[i], v) == 0) {
            return i;
        }
    }
    f->cstr[f->nstr] = v;
    return f->nstr++;
}

static int alloc_regs(struct gen *g, int n)
{
    int r = g->freereg;
    g->freereg += n;
    if (g->freereg > g->f->nregs) {
        g->f->nregs = g->freereg;
    }
    return r;
}

static int alloc_reg(struct gen *g)
{
    return alloc_regs(g, 1);
}

static int emit(struct gen *g, enum opcode op, int a, int b, int c, int k)
{
    struct ins *i = &g->f->code[g->f->ncode];
    i->op = (unsigned char)op;
    i->a = (unsigned char)a;
    i->b = (unsigned char)b;
    i->c = (unsigned char)c;
    i->k = k;
    return g->f->ncode++;
}

static enum opcode typed_binop(int bop, unsigned m1, unsigned m2)
{
    if (m1 == TM_INT && m2 == TM_INT) {
        return ii_ops[bop];
    }
    if (m1 == TM_FLT && m2 == TM_FLT) {
        return ff_ops[bop];
    }
    return gen_ops[bop];
}

static void store_local(struct gen *g, int idx, int src)
{
    int dst = g->f->locals[idx].reg;
    unsigned mask = g->f->locals[idx].mask;
    enum opcode op = OP_MOVE;
    if (mask == TM_INT) {
        op = OP_MOVEI;
    } else if (mask == TM_FLT) {
        op = OP_MOVEF;
    }
    emit(g, op, dst, src, 0, 0);
}

static int gen_expr(struct gen *g, struct expr *e)
{
    int r;
    switch (e->kind) {
    case E_INT:
        r = alloc_reg(g);
        if (e->ival == 0) {
            emit(g, OP_LOADIZ, r, 0, 0, 0);
        } else {
            emit(g, OP_LOADI, r, 0, 0, add_int(g->f, e->ival));
        }
        return r;
    case E_FLT:
        r = alloc_reg(g);
        if (e->fval == 0.0) {
            emit(g, OP_LOADFZ, r, 0, 0, 0);
        } else {
            emit(g, OP_LOADF, r, 0, 0, add_flt(g->f, e->fval));
        }
        return r;
    case E_STR:
        r = alloc_reg(g);
        emit(g, OP_LOADS, r, 0, 0, add_str(g->f, e->sval));
        return r;
    case E_LOCAL:
        return g->f->locals[e->local].reg;
    case E_BIN: {
        int ra = gen_expr(g, e->a);
        int rb = gen_expr(g, e->b);
        r = alloc_reg(g);
        emit(g, typed_binop(e->bop, e->a->mask, e->b->mask), r, ra, rb, 0);
        return r;
    }
    case E_CALL: {
        int arg = 0;
        if (e->nargs != 0) {
            arg = gen_expr(g, e->args[0]);
        }
        r = alloc_reg(g);
        emit(g, OP_CALL, arg, e->nargs, r, e->func);
        return r;
    }
    default: /* E_NIL */
        r = alloc_reg(g);
        emit(g, OP_LOADNIL, r, 0, 0, 0);
        return r;
    }
}

static void gen_stmt(struct gen *g, struct stmt *s);
static void gen_arm(struct gen *g, struct stmt *s);

static void gen_if(struct gen *g, struct stmt *s)
{
    int base = g->freereg;
    int cond = gen_expr(g, s->e);
    int jf = emit(g, OP_JMPIFNOT, cond, 0, 0, 0);
    g->freereg = base;
    gen_arm(g, s->body);
    if (s->els != NULL) {
        int j = emit(g, OP_JMP, 0, 0, 0, 0);
        g->f->code[jf].k = g->f->ncode;
        g->freereg = base;
        gen_arm(g, s->els);
        g->f->code[j].k = g->f->ncode;
    } else {
        g->f->code[jf].k = g->f->ncode;
    }
    g->freereg = base;
}

static void gen_while(struct gen *g, struct stmt *s)
{
    int base = g->freereg;
    int top = g->f->ncode;
    int cond = gen_expr(g, s->e);
    int jf = emit(g, OP_JMPIFNOT, cond, 0, 0, 0);
    g->freereg = base;
    gen_arm(g, s->body);
    g->freereg = base;
    emit(g, OP_JMP, 0, 0, 0, top);
    g->f->code[jf].k = g->f->ncode;
}

static void gen_for(struct gen *g, struct stmt *s)
{
    int base = g->freereg;
    int limit = gen_expr(g, s->limit);
    int init = gen_expr(g, s->e);
    int var = g->f->locals[s->local].reg;
    int typed = g->f->locals[s->local].mask == TM_INT;
    store_local(g, s->local, init);
    g->freereg = limit + 1;
    int prep = emit(g, typed ? OP_FORPREP_I1 : OP_FORPREP, var, limit, 0, 0);
    int body = g->f->ncode;
    gen_arm(g, s->body);
    g->f->code[prep].k = g->f->ncode;
    emit(g, typed ? OP_FORLOOP_I1 : OP_FORLOOP, var, limit, 0, body);
    g->freereg = base;
}

static void gen_stmt(struct gen *g, struct stmt *s)
{
    int base = g->freereg;
    int r;
    switch (s->kind) {
    case S_LOCAL:
    case S_ASSIGN:
        r = gen_expr(g, s->e);
        if (s->conv != 0) {
            int w = alloc_reg(g);
            emit(g, s->conv == TM_INT ? OP_TOINT : OP_TOFLT, w, r, 0, 0);
            r = w;
        }
        store_local(g, s->local, r);
        g->freereg = base;
        break;
    case S_IF:
        gen_if(g, s);
        break;
    case S_WHILE:
        gen_while(g, s);
        break;
    case S_FOR:
        gen_for(g, s);
        break;
    case S_RETURN:
        if (s->e != NULL) {
            r = gen_expr(g, s->e);
            emit(g, OP_RETURN, r, 1, 0, 0);
        } else {
            emit(g, OP_RETURN0, 0, 0, 0, 0);
        }
        g->freereg = base;
        break;
    default:
        (void)gen_expr(g, s->e);
        g->freereg = base;
        break;
    }
}

static void gen_arm(struct gen *g, struct stmt *s)
{
    for (; s != NULL; s = s->next) {
        gen_stmt(g, s);
    }
}

static void generate(struct func *f)
{
    struct gen g;
    memset(&g, 0, sizeof g);
    g.f = f;
    for (int i = 0; i < f->nlocals; i++) {
        f->locals[i].reg = i;
    }
    g.freereg = f->nlocals;
    gen_arm(&g, f->body);
    emit(&g, OP_RETURN0, 0, 0, 0, 0);
}

static void print_consts(const struct func *f)
{
    for (int i = 0; i < f->nint; i++) {
        fprintf(stderr, "    int const %d = %lld\n", i, f->cint[i]);
    }
    for (int i = 0; i < f->nflt; i++) {
        fprintf(stderr, "    number const %d = %.1f\n", i, f->cflt[i]);
    }
    for (int i = 0; i < f->nstr; i++) {
        fprintf(stderr, "    string const %d = \"%s\"\n", i, f->cstr[i]);
    }
}

static void stage_bytecode(struct program *p)
{
    fprintf(stderr, "== stage_bytecode: typed (T) and generic (G) opcodes ==\n");
    for (int i = 0; i < p->nfuncs; i++) {
        struct func *f = &p->funcs[i];
        generate(f);
        fprintf(stderr, "function %s: %d locals, %d registers\n", f->name, f->nlocals, f->nregs);
        for (int pc = 0; pc < f->ncode; pc++) {
            const struct ins *ins = &f->code[pc];
            fprintf(stderr, "  %3d  %c  %-11s %3u %3u %3u  %4d\n", pc,
                    opinfo[ins->op].family, opinfo[ins->op].name, ins->a, ins->b, ins->c,
                    ins->k);
        }
        print_consts(f);
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_run: one dispatch loop over both families
 *
 * A typed instruction reads its operands without a tag check, which is what Ravi does: the
 * type map proved the operand types and check_valid_store inserted the conversions. The
 * generic instructions are Lua's, so they look at the tags and follow Lua's arithmetic:
 * integer + integer stays an integer, and / always produces a number.
 * ---------------------------------------------------------------------------------------- */

enum vtag { V_NIL, V_BOOL, V_INT, V_FLT, V_STR };

struct value {
    enum vtag tag;
    long long i;
    double f;
    const char *s;
};

#define MAX_FRAMES 32
#define MAX_REGS 64

struct frame {
    int fidx;
    int pc;
    int retreg;
    struct value regs[MAX_REGS];
};

static struct frame frames[MAX_FRAMES];

static long long typed_run;
static long long generic_run;
static long long conv_run;
static long long generic_numeric_run;

static struct value val_int(long long i)
{
    struct value v;
    v.tag = V_INT;
    v.i = i;
    v.f = 0.0;
    v.s = NULL;
    return v;
}

static struct value val_flt(double f)
{
    struct value v;
    v.tag = V_FLT;
    v.i = 0;
    v.f = f;
    v.s = NULL;
    return v;
}

static struct value val_nil(void)
{
    struct value v;
    v.tag = V_NIL;
    v.i = 0;
    v.f = 0.0;
    v.s = NULL;
    return v;
}

static double as_num(struct value v)
{
    return v.tag == V_INT ? (double)v.i : v.f;
}

static int truthy(struct value v)
{
    return v.tag != V_NIL && !(v.tag == V_BOOL && v.i == 0);
}

static void print_value(struct value v)
{
    char buf[48];
    switch (v.tag) {
    case V_INT:
        printf("%lld\n", v.i);
        break;
    case V_FLT:
        snprintf(buf, sizeof buf, "%.14g", v.f);
        if (strpbrk(buf, ".eE") == NULL) {
            printf("%s.0\n", buf);
        } else {
            printf("%s\n", buf);
        }
        break;
    case V_STR:
        printf("%s\n", v.s);
        break;
    case V_BOOL:
        printf("%s\n", v.i != 0 ? "true" : "false");
        break;
    default:
        printf("nil\n");
        break;
    }
}

/* Lua's arithmetic on two numbers: an operation that is not a division keeps integers when
 * both operands are integers, and everything else is done as a number. */
static struct value arith(char op, struct value a, struct value b)
{
    int both_int = a.tag == V_INT && b.tag == V_INT;
    if (op == '/') {
        return val_flt(as_num(a) / as_num(b));
    }
    if (both_int) {
        if (op == '+') {
            return val_int(a.i + b.i);
        }
        if (op == '-') {
            return val_int(a.i - b.i);
        }
        return val_int(a.i * b.i);
    }
    if (op == '+') {
        return val_flt(as_num(a) + as_num(b));
    }
    if (op == '-') {
        return val_flt(as_num(a) - as_num(b));
    }
    return val_flt(as_num(a) * as_num(b));
}

static void push_frame(int fidx, int retreg, int has_arg, struct value arg, int *depth)
{
    struct frame *fr = &frames[*depth];
    memset(fr, 0, sizeof *fr);
    for (int i = 0; i < MAX_REGS; i++) {
        fr->regs[i] = val_nil();
    }
    fr->fidx = fidx;
    fr->pc = 0;
    fr->retreg = retreg;
    if (has_arg != 0) {
        fr->regs[0] = arg;
    }
    (*depth)++;
}

static void return_from(int depth, struct value result)
{
    depth--;
    if (depth > 0) {
        struct frame *caller = &frames[depth - 1];
        struct frame *callee = &frames[depth];
        caller->regs[callee->retreg] = result;
    }
}

static void run_program(struct program *p)
{
    int depth = 0;
    push_frame(p->main, 0, 0, val_nil(), &depth);
    while (depth > 0) {
        struct frame *fr = &frames[depth - 1];
        const struct func *f = &p->funcs[fr->fidx];
        const struct ins *ins = &f->code[fr->pc++];
        struct value *R = fr->regs;
        if (opinfo[ins->op].family == 'T') {
            typed_run++;
        } else {
            generic_run++;
            if (opinfo[ins->op].numeric != 0) {
                generic_numeric_run++;
            }
        }
        switch (ins->op) {
        case OP_LOADI:
            R[ins->a] = val_int(f->cint[ins->k]);
            break;
        case OP_LOADIZ:
            R[ins->a] = val_int(0);
            break;
        case OP_LOADF:
            R[ins->a] = val_flt(f->cflt[ins->k]);
            break;
        case OP_LOADFZ:
            R[ins->a] = val_flt(0.0);
            break;
        case OP_LOADNIL:
            R[ins->a] = val_nil();
            break;
        case OP_LOADS:
            R[ins->a].tag = V_STR;
            R[ins->a].s = f->cstr[ins->k];
            break;
        case OP_MOVE:
            R[ins->a] = R[ins->b];
            break;
        case OP_MOVEI:
            R[ins->a] = val_int(R[ins->b].i);
            break;
        case OP_MOVEF:
            R[ins->a] = val_flt(R[ins->b].f);
            break;
        case OP_TOINT:
            conv_run++;
            R[ins->a] = val_int(R[ins->b].tag == V_INT ? R[ins->b].i : (long long)R[ins->b].f);
            break;
        case OP_TOFLT:
            conv_run++;
            R[ins->a] = val_flt(as_num(R[ins->b]));
            break;
        case OP_ADD:
            R[ins->a] = arith('+', R[ins->b], R[ins->c]);
            break;
        case OP_SUB:
            R[ins->a] = arith('-', R[ins->b], R[ins->c]);
            break;
        case OP_MUL:
            R[ins->a] = arith('*', R[ins->b], R[ins->c]);
            break;
        case OP_DIV:
            R[ins->a] = arith('/', R[ins->b], R[ins->c]);
            break;
        case OP_LT:
            R[ins->a] = val_int(as_num(R[ins->b]) < as_num(R[ins->c]));
            R[ins->a].tag = V_BOOL;
            break;
        case OP_ADDII:
            R[ins->a] = val_int(R[ins->b].i + R[ins->c].i);
            break;
        case OP_SUBII:
            R[ins->a] = val_int(R[ins->b].i - R[ins->c].i);
            break;
        case OP_MULII:
            R[ins->a] = val_int(R[ins->b].i * R[ins->c].i);
            break;
        case OP_DIVII:
            R[ins->a] = val_flt((double)R[ins->b].i / (double)R[ins->c].i);
            break;
        case OP_ADDFF:
            R[ins->a] = val_flt(R[ins->b].f + R[ins->c].f);
            break;
        case OP_SUBFF:
            R[ins->a] = val_flt(R[ins->b].f - R[ins->c].f);
            break;
        case OP_MULFF:
            R[ins->a] = val_flt(R[ins->b].f * R[ins->c].f);
            break;
        case OP_DIVFF:
            R[ins->a] = val_flt(R[ins->b].f / R[ins->c].f);
            break;
        case OP_LT_II:
            R[ins->a] = val_int(R[ins->b].i < R[ins->c].i);
            R[ins->a].tag = V_BOOL;
            break;
        case OP_LT_FF:
            R[ins->a] = val_int(R[ins->b].f < R[ins->c].f);
            R[ins->a].tag = V_BOOL;
            break;
        case OP_FORPREP_I1:
            R[ins->a].i -= 1;
            fr->pc = ins->k;
            break;
        case OP_FORLOOP_I1:
            R[ins->a].i += 1;
            if (R[ins->a].i <= R[ins->b].i) {
                fr->pc = ins->k;
            }
            break;
        case OP_FORPREP:
            R[ins->a] = val_flt(as_num(R[ins->a]) - 1.0);
            fr->pc = ins->k;
            break;
        case OP_FORLOOP:
            R[ins->a] = val_flt(as_num(R[ins->a]) + 1.0);
            if (as_num(R[ins->a]) <= as_num(R[ins->b])) {
                fr->pc = ins->k;
            }
            break;
        case OP_JMP:
            fr->pc = ins->k;
            break;
        case OP_JMPIFNOT:
            if (!truthy(R[ins->a])) {
                fr->pc = ins->k;
            }
            break;
        case OP_CALL:
            if (ins->k < 0) {
                if (ins->b != 0) {
                    print_value(R[ins->a]);
                } else {
                    putchar('\n'); /* print() with no arguments writes an empty line */
                }
                R[ins->c] = val_nil();
                break;
            }
            push_frame(ins->k, ins->c, ins->b, R[ins->a], &depth);
            break;
        case OP_RETURN:
            return_from(depth, R[ins->a]);
            depth--;
            break;
        default:
            return_from(depth, val_nil());
            depth--;
            break;
        }
    }
}

static void stage_run(struct program *p)
{
    fprintf(stderr, "== stage_run: typed and generic opcodes in one dispatch loop ==\n");
    run_program(p);
    fflush(stdout);
    fprintf(stderr, "   executed: %lld typed, %lld generic, %lld conversions, "
                    "%lld generic numeric operations\n",
            typed_run, generic_run, conv_run, generic_numeric_run);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }
    const struct example *chosen = NULL;
    for (size_t i = 0; i < sizeof examples / sizeof examples[0]; i++) {
        if (strcmp(examples[i].name, argv[1]) == 0) {
            chosen = &examples[i];
        }
    }
    if (chosen == NULL) {
        fprintf(stderr, "unknown example: %s\n", argv[1]);
        return 2;
    }
    struct program p;
    memset(&p, 0, sizeof p);
    p.name = chosen->name;
    p.show_reject = chosen->show_reject;
    chosen->build(&p);
    stage_ast(&p);
    stage_typemap(&p);
    stage_check(&p);
    stage_bytecode(&p);
    stage_run(&p);
    return 0;
}
