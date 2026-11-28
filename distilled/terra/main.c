// compiler-herbarium: distilled/terra
//
// Terra's multistage compilation. Level 0 is a tiny metaprogram (the
// "Lua" side); level 1 is the Terra term it builds. A quote captures a
// level-1 term together with the naming environment of the level-0 code
// around it. An escape is level-0 code inside the quote: it runs while the
// generator runs, and its value is spliced into the term. Binders are then
// renamed to fresh symbols, so a level-0 name and a same-named level-1
// binder stay distinct. Only after that is the specialized term
// typechecked, once per specialization, and the typed term is lowered and
// run.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    MAX_NODES = 1024,
    MAX_L0_STMTS = 128,
    MAX_L0_EXPRS = 256,
    MAX_L0_FUNCS = 4,
    MAX_SLOTS = 16,
    MAX_SYMBOLS = 256,
    MAX_SCOPE = 64,
    MAX_FUNCS = 8,
    MAX_INSNS = 512,
    MAX_REGS = 64,
    MAX_ESC = 32,
    MAX_CACHE = 8,
    MAX_PAIRS = 128,
    MAX_NAMES = 8,
    MAX_INST = 4,
    MAX_ENTRY_CALLS = 4,
    MAX_PARAMS = 4
};

// The typechecker's types. A spliced level-0 value enters as an untyped
// luaobject node and leaves the check as an int cast.
enum { TY_NONE, TY_INT, TY_VOID, TY_BOOL, TY_PAIR, TY_STR };

// Level-1 term nodes. The first group is the untyped term that a quote
// produces; the second group is added while specializing or typechecking;
// the rest exists after typechecking.
enum {
    N_NUM, N_STR, N_NAME, N_ESCAPE, N_ESCIDENT,
    N_BIN, N_CMP, N_CALL, N_VAR, N_SET, N_WHILE, N_IF,
    N_RET, N_PRINT, N_PRINTS, N_FUNC, N_PARAM,
    N_LUAOBJ, N_CONSTRUCT_U, N_SELECT_U,
    N_CAST, N_CONST, N_CONSTRUCT, N_SELECT
};

enum { OP_ADD, OP_SUB, OP_MUL, OP_LT };
enum { ESC_INT, ESC_IDENT };

typedef struct {
    int kind;
    int type;
    int op;
    long num;
    int a, b, c;
    int next;
    int symbol;
    const char *name;
    int esc;
    int field;
    int ret;
    int nparams;
    int params[MAX_PARAMS];
    int body;
} Node;

typedef struct {
    Node nodes[MAX_NODES];
    int n;
} Arena;

static FILE *dump_out;

static Arena tpl;
static Arena inst[MAX_INST];
static Arena entry;
static Arena *cur;
static int tpl_func;
static int entry_func;
static int spec_func[MAX_INST];
static int last_func;

static const char *symbol_name[MAX_SYMBOLS];
static int nsymbols;

static int new_symbol(const char *name)
{
    int id = nsymbols;
    symbol_name[id] = name;
    nsymbols = nsymbols + 1;
    return id;
}

// ---------------------------------------------------------------------------
// The level-0 language: integer arithmetic, calls and one loop. A generator
// is ordinary Lua-shaped code; its only side effect is emit, which records a
// value that a quote will splice.
// ---------------------------------------------------------------------------

enum { X_NUM, X_SLOT, X_ADD, X_SUB, X_MUL, X_LT };

typedef struct {
    int op;
    long imm;
    int a, b;
} L0Expr;

enum { S_SET, S_WHILE, S_IF, S_EMIT, S_CALL };

typedef struct {
    int op;
    int a, b, c;
    int next;
    int kind;
    const char *text;
} L0Stmt;

typedef struct {
    const char *name;
    int nparams;
    int nslots;
    const char *slotname[MAX_SLOTS];
    int body;
} L0Func;

static L0Expr l0x[MAX_L0_EXPRS];
static int l0nx;
static L0Stmt l0s[MAX_L0_STMTS];
static int l0ns;
static L0Func l0f[MAX_L0_FUNCS];
static int l0nf;

typedef struct {
    long slot[MAX_SLOTS];
} L0Frame;

typedef struct {
    int kind;
    long value;
    const char *text;
    int nenv;
    const char *envname[MAX_SLOTS];
    long envval[MAX_SLOTS];
} EscVal;

static EscVal escs[MAX_ESC];
static int nesc;
static EscVal spec_esc[MAX_INST][MAX_ESC];
static int spec_nesc[MAX_INST];

static const char *name_tab[MAX_NAMES];

static int x_node(int op, long imm, int a, int b)
{
    L0Expr *e = &l0x[l0nx];

    e->op = op;
    e->imm = imm;
    e->a = a;
    e->b = b;
    l0nx = l0nx + 1;
    return l0nx - 1;
}

static int x_num(long v)
{
    return x_node(X_NUM, v, -1, -1);
}

static int x_slot(int s)
{
    return x_node(X_SLOT, 0, s, -1);
}

static int x_bin(int op, int a, int b)
{
    return x_node(op, 0, a, b);
}

static int s_node(int op, int a, int b, int c, int kind, const char *text)
{
    L0Stmt *st = &l0s[l0ns];

    st->op = op;
    st->a = a;
    st->b = b;
    st->c = c;
    st->next = -1;
    st->kind = kind;
    st->text = text;
    l0ns = l0ns + 1;
    return l0ns - 1;
}

// Appends one statement to a list. The list is built left to right, so the
// head is never the empty list.
static int s_cat(int list, int stmt)
{
    int i = list;

    while (l0s[i].next >= 0) {
        i = l0s[i].next;
    }
    l0s[i].next = stmt;
    return list;
}

static int s_set(int slot, int e)
{
    return s_node(S_SET, slot, e, -1, 0, NULL);
}

static int s_emit(int kind, const char *text, int e)
{
    return s_node(S_EMIT, e, -1, -1, kind, text);
}

static int s_call(int f, int a, int b)
{
    return s_node(S_CALL, f, a, b, 0, NULL);
}

static int s_while(int cond, int body)
{
    return s_node(S_WHILE, cond, body, -1, 0, NULL);
}

static int s_if(int cond, int then_body, int else_body)
{
    return s_node(S_IF, cond, then_body, else_body, 0, NULL);
}

static long l0_eval(int fi, int ei, L0Frame *fr);
static void l0_exec(int fi, int head, L0Frame *fr);

static void l0_call(int fi, const long *args, int nargs)
{
    L0Frame fr;
    int i;

    for (i = 0; i < MAX_SLOTS; i++) {
        fr.slot[i] = 0;
    }
    for (i = 0; i < nargs; i++) {
        fr.slot[i] = args[i];
    }
    l0_exec(fi, l0f[fi].body, &fr);
}

static long l0_eval(int fi, int ei, L0Frame *fr)
{
    L0Expr *e = &l0x[ei];

    switch (e->op) {
    case X_NUM:
        return e->imm;
    case X_SLOT:
        return fr->slot[e->a];
    case X_ADD: {
        long a = l0_eval(fi, e->a, fr);
        long b = l0_eval(fi, e->b, fr);

        return a + b;
    }
    case X_SUB: {
        long a = l0_eval(fi, e->a, fr);
        long b = l0_eval(fi, e->b, fr);

        return a - b;
    }
    case X_MUL: {
        long a = l0_eval(fi, e->a, fr);
        long b = l0_eval(fi, e->b, fr);

        return a * b;
    }
    default: {
        long a = l0_eval(fi, e->a, fr);
        long b = l0_eval(fi, e->b, fr);

        return a < b;
    }
    }
}

static void l0_exec(int fi, int head, L0Frame *fr)
{
    int i;
    int j;

    for (i = head; i >= 0; i = l0s[i].next) {
        L0Stmt *s = &l0s[i];

        switch (s->op) {
        case S_SET:
            fr->slot[s->a] = l0_eval(fi, s->b, fr);
            break;
        case S_WHILE:
            while (l0_eval(fi, s->a, fr) != 0) {
                l0_exec(fi, s->b, fr);
            }
            break;
        case S_IF:
            if (l0_eval(fi, s->a, fr) != 0) {
                l0_exec(fi, s->b, fr);
            } else {
                l0_exec(fi, s->c, fr);
            }
            break;
        case S_CALL: {
            long args[2];
            int nargs = 0;
            int f = s->a;

            args[nargs] = l0_eval(fi, s->b, fr);
            nargs = nargs + 1;
            if (s->c >= 0) {
                args[nargs] = l0_eval(fi, s->c, fr);
                nargs = nargs + 1;
            }
            l0_call(f, args, nargs);
            break;
        }
        default: {
            EscVal *ev = &escs[nesc];

            ev->kind = s->kind;
            ev->value = l0_eval(fi, s->a, fr);
            ev->text = s->text;
            ev->nenv = 0;
            for (j = 0; j < l0f[fi].nslots; j++) {
                ev->envname[ev->nenv] = l0f[fi].slotname[j];
                ev->envval[ev->nenv] = fr->slot[j];
                ev->nenv = ev->nenv + 1;
            }
            nesc = nesc + 1;
            break;
        }
        }
    }
}

static void l0_print_expr(int fi, int ei)
{
    L0Expr *e = &l0x[ei];

    switch (e->op) {
    case X_NUM:
        fprintf(dump_out, "%ld", e->imm);
        break;
    case X_SLOT:
        fputs(l0f[fi].slotname[e->a], dump_out);
        break;
    case X_ADD:
        fputc('(', dump_out);
        l0_print_expr(fi, e->a);
        fputs(" + ", dump_out);
        l0_print_expr(fi, e->b);
        fputc(')', dump_out);
        break;
    case X_SUB:
        fputc('(', dump_out);
        l0_print_expr(fi, e->a);
        fputs(" - ", dump_out);
        l0_print_expr(fi, e->b);
        fputc(')', dump_out);
        break;
    case X_MUL:
        fputc('(', dump_out);
        l0_print_expr(fi, e->a);
        fputs(" * ", dump_out);
        l0_print_expr(fi, e->b);
        fputc(')', dump_out);
        break;
    default:
        fputc('(', dump_out);
        l0_print_expr(fi, e->a);
        fputs(" < ", dump_out);
        l0_print_expr(fi, e->b);
        fputc(')', dump_out);
        break;
    }
}

static void l0_indent(int indent)
{
    int i;

    for (i = 0; i < indent; i++) {
        fputs("  ", dump_out);
    }
}

static void l0_print_block(int fi, int head, int indent)
{
    int i;

    for (i = head; i >= 0; i = l0s[i].next) {
        L0Stmt *s = &l0s[i];

        l0_indent(indent);
        switch (s->op) {
        case S_SET:
            fprintf(dump_out, "%s = ", l0f[fi].slotname[s->a]);
            l0_print_expr(fi, s->b);
            fputc('\n', dump_out);
            break;
        case S_WHILE:
            fputs("while ", dump_out);
            l0_print_expr(fi, s->a);
            fputs(" do\n", dump_out);
            l0_print_block(fi, s->b, indent + 1);
            l0_indent(indent);
            fputs("end\n", dump_out);
            break;
        case S_IF:
            fputs("if ", dump_out);
            l0_print_expr(fi, s->a);
            fputs(" then\n", dump_out);
            l0_print_block(fi, s->b, indent + 1);
            if (s->c >= 0) {
                l0_indent(indent);
                fputs("else\n", dump_out);
                l0_print_block(fi, s->c, indent + 1);
            }
            l0_indent(indent);
            fputs("end\n", dump_out);
            break;
        case S_CALL:
            fprintf(dump_out, "%s(", l0f[s->a].name);
            l0_print_expr(fi, s->b);
            if (s->c >= 0) {
                fputs(", ", dump_out);
                l0_print_expr(fi, s->c);
            }
            fputs(")\n", dump_out);
            break;
        default:
            fputs("emit ", dump_out);
            l0_print_expr(fi, s->a);
            fputs(s->kind == ESC_INT ? " as int\n" : " as ident\n", dump_out);
            break;
        }
    }
}

static void l0_print_func(int fi)
{
    int i;

    fprintf(dump_out, "function %s(", l0f[fi].name);
    for (i = 0; i < l0f[fi].nparams; i++) {
        if (i != 0) {
            fputs(", ", dump_out);
        }
        fputs(l0f[fi].slotname[i], dump_out);
    }
    fputs(")\n", dump_out);
    l0_print_block(fi, l0f[fi].body, 1);
    fputs("end\n", dump_out);
}

// ---------------------------------------------------------------------------
// The level-1 term: the arena, and the constructors a quote uses.
// ---------------------------------------------------------------------------

static int nd(int kind)
{
    Node *n = &cur->nodes[cur->n];

    memset(n, 0, sizeof *n);
    n->kind = kind;
    n->type = TY_NONE;
    n->a = -1;
    n->b = -1;
    n->c = -1;
    n->next = -1;
    n->symbol = -1;
    n->esc = -1;
    n->field = -1;
    n->ret = TY_NONE;
    n->body = -1;
    cur->n = cur->n + 1;
    return cur->n - 1;
}

static int n_num(long v)
{
    int i = nd(N_NUM);

    cur->nodes[i].num = v;
    cur->nodes[i].type = TY_INT;
    return i;
}

static int n_str(const char *s)
{
    int i = nd(N_STR);

    cur->nodes[i].name = s;
    cur->nodes[i].type = TY_STR;
    return i;
}

static int n_name(const char *s)
{
    int i = nd(N_NAME);

    cur->nodes[i].name = s;
    return i;
}

static int n_param(const char *s)
{
    int i = nd(N_PARAM);

    cur->nodes[i].name = s;
    return i;
}

static int n_escape(int e)
{
    int i = nd(N_ESCAPE);

    cur->nodes[i].esc = e;
    return i;
}

static int n_escident(int e)
{
    int i = nd(N_ESCIDENT);

    cur->nodes[i].esc = e;
    return i;
}

static int n_bin(int op, int a, int b)
{
    int i = nd(N_BIN);

    cur->nodes[i].op = op;
    cur->nodes[i].a = a;
    cur->nodes[i].b = b;
    cur->nodes[i].type = TY_INT;
    return i;
}

static int n_cmp(int a, int b)
{
    int i = nd(N_CMP);

    cur->nodes[i].op = OP_LT;
    cur->nodes[i].a = a;
    cur->nodes[i].b = b;
    cur->nodes[i].type = TY_BOOL;
    return i;
}

static int n_call(const char *name, int a, int b)
{
    int i = nd(N_CALL);
    int f = n_name(name);

    cur->nodes[i].a = f;
    cur->nodes[i].b = a;
    cur->nodes[i].c = b;
    return i;
}

static int n_var(const char *name, int init)
{
    int i = nd(N_VAR);

    cur->nodes[i].name = name;
    cur->nodes[i].a = init;
    return i;
}

static int n_set(const char *name, int e)
{
    int i = nd(N_SET);

    cur->nodes[i].name = name;
    cur->nodes[i].a = e;
    return i;
}

static int n_while(int cond, int body)
{
    int i = nd(N_WHILE);

    cur->nodes[i].a = cond;
    cur->nodes[i].b = body;
    return i;
}

static int n_if(int cond, int then_body, int else_body)
{
    int i = nd(N_IF);

    cur->nodes[i].a = cond;
    cur->nodes[i].b = then_body;
    cur->nodes[i].c = else_body;
    return i;
}

static int n_ret(int e)
{
    int i = nd(N_RET);

    cur->nodes[i].a = e;
    return i;
}

static int n_print(int e)
{
    int i = nd(N_PRINT);

    cur->nodes[i].a = e;
    return i;
}

static int n_printstr(int e)
{
    int i = nd(N_PRINTS);

    cur->nodes[i].a = e;
    return i;
}

static int n_construct_u(int x, int y)
{
    int i = nd(N_CONSTRUCT_U);

    cur->nodes[i].a = x;
    cur->nodes[i].b = y;
    cur->nodes[i].type = TY_PAIR;
    return i;
}

static int n_select_u(int v, int field)
{
    int i = nd(N_SELECT_U);

    cur->nodes[i].a = v;
    cur->nodes[i].field = field;
    return i;
}

static int n_cat(int list, int s)
{
    int i;

    if (list < 0) {
        return s;
    }
    i = list;
    while (cur->nodes[i].next >= 0) {
        i = cur->nodes[i].next;
    }
    cur->nodes[i].next = s;
    return list;
}

static int n_func(int name_node, int ret, int nparams, const int *params,
                  int body)
{
    int i = nd(N_FUNC);
    int k;

    cur->nodes[i].a = name_node;
    cur->nodes[i].ret = ret;
    cur->nodes[i].nparams = nparams;
    for (k = 0; k < nparams; k++) {
        cur->nodes[i].params[k] = params[k];
    }
    cur->nodes[i].body = body;
    last_func = i;
    return i;
}

static const char *const bin_name[3] = {"+", "-", "*"};

static void print_expr(int idx);
static void print_stmt(int idx, int indent);

static void print_term_func(int idx)
{
    Node *n = &cur->nodes[idx];
    int i;

    fputs("fn ", dump_out);
    print_expr(n->a);
    fputc('(', dump_out);
    for (i = 0; i < n->nparams; i++) {
        if (i != 0) {
            fputs(", ", dump_out);
        }
        fputs(cur->nodes[n->params[i]].name, dump_out);
    }
    fputc(')', dump_out);
    fputs(n->ret == TY_INT ? " -> int {\n" : " {\n", dump_out);
    print_stmt(n->body, 1);
    fputs("}\n", dump_out);
}

static void print_expr(int idx)
{
    Node *n = &cur->nodes[idx];

    switch (n->kind) {  // GCOVR_EXCL_BR_LINE: every kind reaching the printer is a case here
    case N_NUM:
    case N_CONST:
        fprintf(dump_out, "%ld", n->num);
        break;
    case N_STR:
        fprintf(dump_out, "\"%s\"", n->name);
        break;
    case N_NAME:
        if (n->symbol >= 0) {
            fprintf(dump_out, "$%s#%d", n->name, n->symbol);
        } else {
            fputs(n->name, dump_out);
        }
        break;
    case N_ESCAPE:
        fprintf(dump_out, "<escape %d>", n->esc);
        break;
    case N_ESCIDENT:
        fprintf(dump_out, "<ident escape %d>", n->esc);
        break;
    case N_BIN:
        fputc('(', dump_out);
        print_expr(n->a);
        fprintf(dump_out, " %s ", bin_name[n->op]);
        print_expr(n->b);
        fputc(')', dump_out);
        break;
    case N_CMP:
        fputc('(', dump_out);
        print_expr(n->a);
        fputs(" < ", dump_out);
        print_expr(n->b);
        fputc(')', dump_out);
        break;
    case N_CALL:
        print_expr(n->a);
        fputc('(', dump_out);
        if (n->b >= 0) {
            print_expr(n->b);
            if (n->c >= 0) {
                fputs(", ", dump_out);
            }
        }
        if (n->c >= 0) {
            print_expr(n->c);
        }
        fputc(')', dump_out);
        break;
    case N_CONSTRUCT_U:
        fputs("{x = ", dump_out);
        print_expr(n->a);
        fputs(", y = ", dump_out);
        print_expr(n->b);
        fputc('}', dump_out);
        break;
    case N_CONSTRUCT:
        fputs("pair(", dump_out);
        print_expr(n->a);
        fputs(", ", dump_out);
        print_expr(n->b);
        fputc(')', dump_out);
        break;
    case N_SELECT_U:
    case N_SELECT:
        fputc('(', dump_out);
        print_expr(n->a);
        fputs(n->field == 0 ? ").x" : ").y", dump_out);
        break;
    case N_LUAOBJ:
        fprintf(dump_out, "luaobject %ld", n->num);
        break;
    case N_CAST:
        fputs("cast int ", dump_out);
        print_expr(n->a);
        break;
    }
}

static void print_stmt(int idx, int indent)
{
    int i = idx;

    while (i >= 0) {
        Node *n = &cur->nodes[i];

        l0_indent(indent);
        switch (n->kind) {
        case N_VAR:
            fprintf(dump_out, "var %s = ", n->name);
            print_expr(n->a);
            fputc('\n', dump_out);
            break;
        case N_SET:
            fprintf(dump_out, "%s = ", n->name);
            print_expr(n->a);
            fputc('\n', dump_out);
            break;
        case N_WHILE:
            fputs("while ", dump_out);
            print_expr(n->a);
            fputs(" {\n", dump_out);
            print_stmt(n->b, indent + 1);
            l0_indent(indent);
            fputs("}\n", dump_out);
            break;
        case N_IF:
            fputs("if ", dump_out);
            print_expr(n->a);
            fputs(" {\n", dump_out);
            print_stmt(n->b, indent + 1);
            l0_indent(indent);
            fputs("} else {\n", dump_out);
            print_stmt(n->c, indent + 1);
            l0_indent(indent);
            fputs("}\n", dump_out);
            break;
        case N_RET:
            fputs("return", dump_out);
            if (n->a >= 0) {
                fputc(' ', dump_out);
                print_expr(n->a);
            }
            fputc('\n', dump_out);
            break;
        case N_PRINT:
            fputs("print ", dump_out);
            print_expr(n->a);
            fputc('\n', dump_out);
            break;
        case N_PRINTS:
            fputs("printstr ", dump_out);
            print_expr(n->a);
            fputc('\n', dump_out);
            break;
        default:
            print_expr(i);
            fputc('\n', dump_out);
            break;
        }
        i = n->next;
    }
}

// ---------------------------------------------------------------------------
// The examples: a level-0 generator, and the quote it specializes.
// ---------------------------------------------------------------------------

typedef struct {
    const char *name;
    int ninst;
    long inst_args[MAX_INST][2];
    int entry_ncalls;
    const char *entry_fn[MAX_ENTRY_CALLS];
    int entry_nargs[MAX_ENTRY_CALLS];
    long entry_arg[MAX_ENTRY_CALLS][2];
    int entry_print[MAX_ENTRY_CALLS];
} Example;

static void l0_begin(void)
{
    l0nx = 0;
    l0ns = 0;
    l0nf = 0;
    nesc = 0;
}

static void l0_add_func(const char *name, int nparams, int nslots, int body)
{
    L0Func *f = &l0f[l0nf];

    f->name = name;
    f->nparams = nparams;
    f->nslots = nslots;
    f->body = body;
    l0nf = l0nf + 1;
}

static void l0_slot_name(int fi, int slot, const char *name)
{
    l0f[fi].slotname[slot] = name;
}

static void ex_hello(Example *ex)
{
    int body;
    int msg;
    int call;

    l0_add_func("gen", 0, 0, -1);
    msg = n_var("msg", n_str("Hello, world!"));
    call = n_printstr(n_name("msg"));
    body = n_cat(msg, n_cat(call, n_ret(-1)));
    (void)n_func(n_name("hello"), TY_VOID, 0, NULL, body);
    ex->ninst = 1;
    ex->entry_ncalls = 1;
    ex->entry_fn[0] = "hello";
}

static void ex_arithmetic(Example *ex)
{
    int body;
    int head;
    int mul;
    int sub;

    head = s_emit(ESC_INT, "2", x_num(2));
    head = s_cat(head, s_emit(ESC_INT, "3", x_num(3)));
    head = s_cat(head, s_emit(ESC_INT, "4", x_num(4)));
    head = s_cat(head, s_emit(ESC_INT, "6", x_bin(X_MUL, x_num(2), x_num(3))));
    l0_add_func("gen", 0, 0, head);
    mul = n_bin(OP_MUL, n_bin(OP_ADD, n_escape(0), n_escape(1)), n_escape(2));
    sub = n_bin(OP_SUB, mul, n_escape(3));
    body = n_print(sub);
    (void)n_func(n_name("arith"), TY_VOID, 0, NULL, body);
    ex->ninst = 1;
    ex->entry_ncalls = 1;
    ex->entry_fn[0] = "arith";
}

static void ex_branch(Example *ex)
{
    int body;
    int head;
    int p;
    int then_s;
    int else_s;
    int cond;

    head = s_emit(ESC_INT, "3", x_num(3));
    head = s_cat(head, s_emit(ESC_INT, "5", x_num(5)));
    l0_add_func("gen", 0, 0, head);
    p = n_var("p", n_construct_u(n_escape(0), n_escape(1)));
    cond = n_cmp(n_select_u(n_name("p"), 0), n_select_u(n_name("p"), 1));
    then_s = n_print(n_select_u(n_name("p"), 1));
    else_s = n_print(n_select_u(n_name("p"), 0));
    body = n_cat(p, n_if(cond, then_s, else_s));
    (void)n_func(n_name("branch"), TY_VOID, 0, NULL, body);
    ex->ninst = 1;
    ex->entry_ncalls = 1;
    ex->entry_fn[0] = "branch";
}

static void ex_call(Example *ex)
{
    int body;
    int head;
    int params[2];
    int base;
    int rec;
    int call;

    head = s_emit(ESC_INT, "1", x_num(1));
    head = s_cat(head, s_emit(ESC_INT, "2", x_num(2)));
    l0_add_func("gen", 0, 0, head);
    params[0] = n_param("n");
    params[1] = n_param("acc");
    base = n_ret(n_name("acc"));
    call = n_call("fact", n_bin(OP_SUB, n_name("n"), n_escape(0)),
                  n_bin(OP_MUL, n_name("acc"), n_name("n")));
    rec = n_ret(call);
    body = n_if(n_cmp(n_name("n"), n_escape(1)), base, rec);
    (void)n_func(n_name("fact"), TY_INT, 2, params, body);
    ex->ninst = 1;
    ex->entry_ncalls = 1;
    ex->entry_fn[0] = "fact";
    ex->entry_nargs[0] = 2;
    ex->entry_arg[0][0] = 5;
    ex->entry_arg[0][1] = 1;
    ex->entry_print[0] = 1;
}

static void ex_loop(Example *ex)
{
    int body;
    int head;
    int params[1];
    int sum;
    int ivar;
    int add;
    int inc;
    int loop;
    int print;

    head = s_emit(ESC_INT, "0", x_num(0));
    head = s_cat(head, s_emit(ESC_INT, "1", x_num(1)));
    l0_add_func("gen", 0, 0, head);
    params[0] = n_param("n");
    sum = n_var("sum", n_escape(0));
    ivar = n_var("i", n_escape(1));
    add = n_set("sum", n_bin(OP_ADD, n_name("sum"), n_name("i")));
    inc = n_set("i", n_bin(OP_ADD, n_name("i"), n_num(1)));
    loop = n_while(n_cmp(n_name("i"), n_name("n")), n_cat(add, inc));
    print = n_print(n_name("sum"));
    body = n_cat(sum, n_cat(ivar, n_cat(loop, print)));
    (void)n_func(n_name("sumto"), TY_VOID, 1, params, body);
    ex->ninst = 1;
    ex->entry_ncalls = 1;
    ex->entry_fn[0] = "sumto";
    ex->entry_nargs[0] = 1;
    ex->entry_arg[0][0] = 11;
}

static void ex_blocksize(Example *ex)
{
    int head;
    int sum;
    int bi;
    int bj;
    int ivar;
    int jvar;
    int sumj;
    int incj;
    int inci;
    int body;
    int block_then;
    int elem_else;
    int level_if;
    int down;
    int nest_body;
    int jloop;
    int iloop;
    int bjloop;
    int biloop;
    int setbj;
    int setbi;

    // gen(B): emit the function name, then descend the four loop levels.
    head = s_emit(ESC_IDENT, "B", x_slot(0));
    head = s_cat(head, s_call(1, x_num(4), x_slot(0)));
    l0_add_func("gen", 1, 1, head);
    l0_slot_name(0, 0, "B");

    // nest(depth, B): the two block levels emit start, stop and step; the
    // two element levels emit the block offset and a step of one. The
    // recursion ends when depth reaches one.
    block_then = s_emit(ESC_INT, "0", x_num(0));
    block_then = s_cat(block_then, s_emit(ESC_INT, "8", x_num(8)));
    block_then = s_cat(block_then, s_emit(ESC_INT, "B", x_slot(1)));
    elem_else = s_emit(ESC_INT, "B", x_slot(1));
    elem_else = s_cat(elem_else, s_emit(ESC_INT, "1", x_num(1)));
    level_if = s_if(x_bin(X_LT, x_num(2), x_slot(0)), block_then, elem_else);
    down = s_call(1, x_bin(X_SUB, x_slot(0), x_num(1)), x_slot(1));
    nest_body = s_cat(level_if, s_if(x_bin(X_LT, x_num(1), x_slot(0)), down, -1));
    l0_add_func("nest", 2, 2, nest_body);
    l0_slot_name(1, 0, "depth");
    l0_slot_name(1, 1, "B");

    // The quote: a two-level blocked nest over the 8 by 8 space.
    sum = n_var("sum", n_num(0));
    bi = n_var("bi", n_escape(1));
    sumj = n_set("sum", n_bin(OP_ADD, n_bin(OP_ADD, n_name("sum"),
                                           n_bin(OP_MUL, n_name("i"), n_num(8))),
                              n_name("j")));
    incj = n_set("j", n_bin(OP_ADD, n_name("j"), n_escape(10)));
    jvar = n_var("j", n_name("bj"));
    jloop = n_while(n_cmp(n_name("j"), n_bin(OP_ADD, n_name("bj"), n_escape(9))),
                    n_cat(sumj, incj));
    inci = n_set("i", n_bin(OP_ADD, n_name("i"), n_escape(8)));
    ivar = n_var("i", n_name("bi"));
    iloop = n_while(n_cmp(n_name("i"), n_bin(OP_ADD, n_name("bi"), n_escape(7))),
                    n_cat(jvar, n_cat(jloop, inci)));
    setbj = n_set("bj", n_bin(OP_ADD, n_name("bj"), n_escape(6)));
    bj = n_var("bj", n_escape(4));
    bjloop = n_while(n_cmp(n_name("bj"), n_escape(5)),
                     n_cat(ivar, n_cat(iloop, setbj)));
    bjloop = n_cat(bj, bjloop);
    setbi = n_set("bi", n_bin(OP_ADD, n_name("bi"), n_escape(3)));
    biloop = n_while(n_cmp(n_name("bi"), n_escape(2)), n_cat(bjloop, setbi));
    body = n_cat(sum, n_cat(bi, n_cat(biloop, n_ret(n_name("sum")))));
    (void)n_func(n_escident(0), TY_INT, 0, NULL, body);

    name_tab[4] = "blocked4";
    name_tab[2] = "blocked2";
    ex->ninst = 2;
    ex->inst_args[0][0] = 4;
    ex->inst_args[1][0] = 2;
    ex->entry_ncalls = 2;
    ex->entry_fn[0] = "blocked4";
    ex->entry_fn[1] = "blocked2";
    ex->entry_print[0] = 1;
    ex->entry_print[1] = 1;
}

static void ex_twice(Example *ex)
{
    int body;
    int ivar;
    int head;

    // gen(K, name): i = 0; while i < K { i = i + 1 }; emit name; emit i + 1
    head = s_set(2, x_num(0));
    head = s_cat(head, s_while(x_bin(X_LT, x_slot(2), x_slot(0)),
                               s_set(2, x_bin(X_ADD, x_slot(2), x_num(1)))));
    head = s_cat(head, s_call(1, x_slot(1), -1));
    head = s_cat(head, s_emit(ESC_INT, "i + 1",
                              x_bin(X_ADD, x_slot(2), x_num(1))));
    l0_add_func("gen", 2, 3, head);
    l0_slot_name(0, 0, "K");
    l0_slot_name(0, 1, "name");
    l0_slot_name(0, 2, "i");
    l0_add_func("emit_name", 1, 1, s_emit(ESC_IDENT, "n", x_slot(0)));
    l0_slot_name(1, 0, "n");

    ivar = n_var("i", n_escape(1));
    body = n_cat(ivar, n_print(n_bin(OP_MUL, n_name("i"), n_name("i"))));
    (void)n_func(n_escident(0), TY_VOID, 0, NULL, body);

    name_tab[1] = "twice_a";
    name_tab[2] = "twice_b";
    name_tab[3] = "twice_dead";
    ex->ninst = 3;
    ex->inst_args[0][0] = 1;
    ex->inst_args[0][1] = 1;
    ex->inst_args[1][0] = 2;
    ex->inst_args[1][1] = 2;
    ex->inst_args[2][0] = 1;
    ex->inst_args[2][1] = 3;
    ex->entry_ncalls = 2;
    ex->entry_fn[0] = "twice_a";
    ex->entry_fn[1] = "twice_b";
}

static void build_entry(const Example *ex)
{
    int body = -1;
    int i;

    cur = &entry;
    entry.n = 0;
    for (i = 0; i < ex->entry_ncalls; i++) {
        int a1 = -1;
        int a2 = -1;
        int call;
        int stmt;

        if (ex->entry_nargs[i] > 0) {
            a1 = n_num(ex->entry_arg[i][0]);
        }
        if (ex->entry_nargs[i] > 1) {
            a2 = n_num(ex->entry_arg[i][1]);
        }
        call = n_call(ex->entry_fn[i], a1, a2);
        stmt = ex->entry_print[i] != 0 ? n_print(call) : call;
        body = n_cat(body, stmt);
    }
    (void)n_func(n_name("main"), TY_VOID, 0, NULL, body);
}

static void build_example(const char *name, Example *conf)
{
    memset(conf, 0, sizeof *conf);
    conf->name = name;
    tpl.n = 0;
    cur = &tpl;
    l0_begin();
    if (strcmp(name, "hello") == 0) {
        ex_hello(conf);
    } else if (strcmp(name, "arithmetic") == 0) {
        ex_arithmetic(conf);
    } else if (strcmp(name, "branch") == 0) {
        ex_branch(conf);
    } else if (strcmp(name, "call") == 0) {
        ex_call(conf);
    } else if (strcmp(name, "loop") == 0) {
        ex_loop(conf);
    } else if (strcmp(name, "blocksize") == 0) {
        ex_blocksize(conf);
    } else {
        ex_twice(conf);
    }
    tpl_func = last_func;
    build_entry(conf);
    entry_func = last_func;
}

// ---------------------------------------------------------------------------
// Stage 1: the quote, printed with its level-0 generator.
// ---------------------------------------------------------------------------

static void stage_quote(const Example *ex)
{
    int i;

    fprintf(dump_out, "== stage_quote ==\n");
    fputs("level-0 generator (the metaprogram that builds the term):\n",
          dump_out);
    for (i = 0; i < l0nf; i++) {
        l0_print_func(i);
    }
    fputs("captured naming environment: ", dump_out);
    if (l0f[0].nslots == 0) {
        fputs("(empty)\n", dump_out);
    } else {
        for (i = 0; i < l0f[0].nslots; i++) {
            if (i != 0) {
                fputs(", ", dump_out);
            }
            fputs(l0f[0].slotname[i], dump_out);
        }
        fputc('\n', dump_out);
    }
    fputs("quoted term (level 1, untyped; escapes are not evaluated yet):\n",
          dump_out);
    cur = &tpl;
    print_term_func(tpl_func);
    (void)ex;
}

// ---------------------------------------------------------------------------
// Stage 2: specialize. Run the level-0 generator, evaluate its escapes,
// splice the values into the quote, and rename every binder.
// ---------------------------------------------------------------------------

static int clone_node(Arena *dst, const Arena *src, int idx)
{
    Node copy;
    int i;

    copy = src->nodes[idx];
    copy.a = copy.a >= 0 ? clone_node(dst, src, copy.a) : -1;
    copy.b = copy.b >= 0 ? clone_node(dst, src, copy.b) : -1;
    copy.c = copy.c >= 0 ? clone_node(dst, src, copy.c) : -1;
    copy.next = copy.next >= 0 ? clone_node(dst, src, copy.next) : -1;
    for (i = 0; i < copy.nparams; i++) {
        copy.params[i] = clone_node(dst, src, copy.params[i]);
    }
    if (copy.body >= 0) {
        copy.body = clone_node(dst, src, copy.body);
    }
    dst->nodes[dst->n] = copy;
    dst->n = dst->n + 1;
    return dst->n - 1;
}

static void splice_walk(int idx, int spec)
{
    Node *n = &cur->nodes[idx];
    int i;

    if (n->kind == N_ESCAPE) {
        int e = n->esc;
        long v = spec_esc[spec][e].value;

        n->kind = N_LUAOBJ;
        n->num = v;
        fprintf(dump_out, "  splice node %d: <escape %d> -> luaobject %ld\n",
                idx, e, v);
        return;
    }
    if (n->kind == N_ESCIDENT) {
        int e = n->esc;
        long v = spec_esc[spec][e].value;

        n->kind = N_NAME;
        n->name = name_tab[v];
        fprintf(dump_out, "  splice node %d: <ident escape %d> -> name %s\n",
                idx, e, n->name);
        return;
    }
    if (n->a >= 0) {
        splice_walk(n->a, spec);
    }
    if (n->b >= 0) {
        splice_walk(n->b, spec);
    }
    if (n->c >= 0) {
        splice_walk(n->c, spec);
    }
    for (i = 0; i < n->nparams; i++) {
        splice_walk(n->params[i], spec);
    }
    if (n->body >= 0) {
        splice_walk(n->body, spec);
    }
    if (n->next >= 0) {
        splice_walk(n->next, spec);
    }
}

typedef struct {
    const char *name;
    int sym;
} Binding;

static Binding scope[MAX_SCOPE];
static int nscope;

static int scope_lookup(const char *name)
{
    int i;

    for (i = nscope - 1; i >= 0; i--) {
        if (strcmp(scope[i].name, name) == 0) {
            return scope[i].sym;
        }
    }
    return -1;
}

static void scope_push(const char *name, int sym)
{
    scope[nscope].name = name;
    scope[nscope].sym = sym;
    nscope = nscope + 1;
}

static void rename_walk(int idx)
{
    Node *n = &cur->nodes[idx];
    int i;

    switch (n->kind) {
    case N_FUNC: {
        Node *fn = &cur->nodes[n->a];
        int base = nscope;
        int sym;

        sym = new_symbol(fn->name);
        fn->symbol = sym;
        fprintf(dump_out, "  binder %s -> $%s#%d\n", fn->name, fn->name, sym);
        for (i = 0; i < n->nparams; i++) {
            Node *p = &cur->nodes[n->params[i]];
            int ps = new_symbol(p->name);

            p->symbol = ps;
            scope_push(p->name, ps);
            fprintf(dump_out, "  binder %s -> $%s#%d\n", p->name, p->name,
                    ps);
        }
        rename_walk(n->body);
        nscope = base;
        return;
    }
    case N_VAR: {
        int sym;

        rename_walk(n->a);
        sym = new_symbol(n->name);
        n->symbol = sym;
        scope_push(n->name, sym);
        fprintf(dump_out, "  binder %s -> $%s#%d\n", n->name, n->name, sym);
        break;
    }
    case N_SET: {
        int sym = scope_lookup(n->name);

        n->symbol = sym;
        fprintf(dump_out, "  reference %s -> $%s#%d\n", n->name, n->name, sym);
        rename_walk(n->a);
        break;
    }
    case N_NAME: {
        int sym = scope_lookup(n->name);

        n->symbol = sym;
        if (sym >= 0) {
            fprintf(dump_out, "  reference %s -> $%s#%d\n", n->name, n->name,
                    sym);
        } else {
            fprintf(dump_out, "  reference %s -> free (resolved while typing)\n",
                    n->name);
        }
        break;
    }
    default:
        if (n->a >= 0) {
            rename_walk(n->a);
        }
        if (n->b >= 0) {
            rename_walk(n->b);
        }
        if (n->c >= 0) {
            rename_walk(n->c);
        }
        break;
    }
    if (n->next >= 0) {
        rename_walk(n->next);
    }
}

static void stage_specialize(const Example *ex)
{
    int s;
    int i;
    int j;

    fprintf(dump_out, "== stage_specialize ==\n");
    for (s = 0; s < ex->ninst; s++) {
        int nargs = l0f[0].nparams;
        long args[2];

        nesc = 0;
        for (i = 0; i < nargs; i++) {
            args[i] = ex->inst_args[s][i];
        }
        (void)l0_call(0, args, nargs);
        spec_nesc[s] = nesc;
        for (i = 0; i < nesc; i++) {
            spec_esc[s][i] = escs[i];
        }
        fprintf(dump_out, "specialization %d: gen(", s);
        for (i = 0; i < nargs; i++) {
            if (i != 0) {
                fputs(", ", dump_out);
            }
            fprintf(dump_out, "%ld", args[i]);
        }
        fputs(")\n", dump_out);
        for (i = 0; i < nesc; i++) {
            EscVal *ev = &escs[i];

            fprintf(dump_out, "  escape %d: %s in {", i, ev->text);
            for (j = 0; j < ev->nenv; j++) {
                if (j != 0) {
                    fputs(", ", dump_out);
                }
                fprintf(dump_out, "%s = %ld", ev->envname[j], ev->envval[j]);
            }
            fputs("}", dump_out);
            if (ev->kind == ESC_INT) {
                fprintf(dump_out, " -> int %ld\n", ev->value);
            } else {
                fprintf(dump_out, " -> ident #%ld %s\n", ev->value,
                        name_tab[ev->value]);
            }
        }
        cur = &inst[s];
        inst[s].n = 0;
        spec_func[s] = clone_node(&inst[s], &tpl, tpl_func);
        fputs("  splice:\n", dump_out);
        splice_walk(spec_func[s], s);
        fputs("  rename:\n", dump_out);
        nscope = 0;
        rename_walk(spec_func[s]);
        fputs("  specialized term:\n", dump_out);
        print_term_func(spec_func[s]);
    }
    fputs("entry main:\n  rename:\n", dump_out);
    nscope = 0;
    cur = &entry;
    rename_walk(entry_func);
}

// ---------------------------------------------------------------------------
// Stage 3: typecheck the specialized term, once per specialization.
// ---------------------------------------------------------------------------

typedef struct {
    const char *name;
    Arena *arena;
    int func;
    int symbol;
    int spec;
} TFunc;

typedef struct {
    int n;
    long vals[MAX_ESC];
    Arena *arena;
    int func;
    int symbol;
    int spec;
} CacheEnt;

static TFunc funcs[MAX_FUNCS];
static int nfuncs;
static CacheEnt cache[MAX_CACHE];
static int ncache;
static int symtype[MAX_SYMBOLS];
static int stat_new;
static int stat_cached;

static const char *tyname(int ty)
{
    if (ty == TY_INT) {
        return "int";
    }
    if (ty == TY_VOID) {
        return "void";
    }
    if (ty == TY_PAIR) {
        return "pair";
    }
    return "string";
}

static int find_func(const char *name)
{
    int i;

    for (i = 0; i < nfuncs; i++) {  // GCOVR_EXCL_BR_LINE: lookups always succeed
        if (strcmp(funcs[i].name, name) == 0) {
            return i;
        }
    }
    return 0;  // GCOVR_EXCL_LINE: every free name in these examples is a declared function
}

static int check_expr(int idx);

static void check_stmt(int idx)
{
    int i = idx;

    while (i >= 0) {
        Node *n = &cur->nodes[i];

        // GCOVR_EXCL_BR_LINE: every statement kind is a case here
        switch (n->kind) {  // GCOVR_EXCL_BR_LINE: every expression kind is a case here
        case N_VAR: {
            int ty = check_expr(n->a);

            symtype[n->symbol] = ty;
            fprintf(dump_out, "  var $%s#%d : %s\n", n->name, n->symbol,
                    tyname(ty));
            break;
        }
        case N_SET: {
            int ty = check_expr(n->a);

            fprintf(dump_out, "  assign $%s#%d : %s\n", n->name, n->symbol,
                    tyname(ty));
            break;
        }
        case N_WHILE:
            (void)check_expr(n->a);
            check_stmt(n->b);
            break;
        case N_IF:
            (void)check_expr(n->a);
            check_stmt(n->b);
            check_stmt(n->c);
            break;
        case N_RET:
            if (n->a >= 0) {
                fprintf(dump_out, "  return : %s\n",
                        tyname(check_expr(n->a)));
            }
            break;
        case N_PRINT:
            fprintf(dump_out, "  print : %s\n", tyname(check_expr(n->a)));
            break;
        case N_PRINTS:
            fprintf(dump_out, "  printstr : %s\n", tyname(check_expr(n->a)));
            break;
        case N_CALL:
            (void)check_expr(i);
            break;
        }
        i = n->next;
    }
}

static int check_expr(int idx)
{
    Node *n = &cur->nodes[idx];
    int ty = TY_NONE;

    switch (n->kind) {  // GCOVR_EXCL_BR_LINE: every expression kind is a case here
    case N_NUM:
        ty = TY_INT;
        break;
    case N_STR:
        ty = TY_STR;
        break;
    case N_NAME:
        ty = symtype[n->symbol];
        break;
    case N_BIN:
        (void)check_expr(n->a);
        (void)check_expr(n->b);
        ty = TY_INT;
        break;
    case N_CMP:
        (void)check_expr(n->a);
        (void)check_expr(n->b);
        ty = TY_BOOL;
        break;
    case N_CALL: {
        Node *callee = &cur->nodes[n->a];
        int fi = find_func(callee->name);

        callee->symbol = funcs[fi].symbol;
        fprintf(dump_out, "  call %s -> $%s#%d : %s\n", callee->name,
                callee->name, callee->symbol,
                tyname(funcs[fi].arena->nodes[funcs[fi].func].ret));
        if (n->b >= 0) {
            fprintf(dump_out, "  argument : %s\n", tyname(check_expr(n->b)));
        }
        if (n->c >= 0) {
            fprintf(dump_out, "  argument : %s\n", tyname(check_expr(n->c)));
        }
        ty = funcs[fi].arena->nodes[funcs[fi].func].ret;
        break;
    }
    case N_LUAOBJ: {
        long v = n->num;
        int c = nd(N_CONST);

        cur->nodes[c].num = v;
        cur->nodes[c].type = TY_INT;
        n->kind = N_CAST;
        n->type = TY_INT;
        n->a = c;
        fprintf(dump_out, "  cast luaobject %ld -> int\n", v);
        ty = TY_INT;
        break;
    }
    case N_CONSTRUCT_U:
        (void)check_expr(n->a);
        (void)check_expr(n->b);
        n->kind = N_CONSTRUCT;
        n->type = TY_PAIR;
        fprintf(dump_out, "  untyped constructor -> pair\n");
        ty = TY_PAIR;
        break;
    case N_SELECT_U:
        (void)check_expr(n->a);
        n->kind = N_SELECT;
        n->type = TY_INT;
        fprintf(dump_out, "  untyped select .%s -> int\n",
                n->field == 0 ? "x" : "y");
        ty = TY_INT;
        break;
    }
    return ty;
}

static void check_func(int fi)
{
    Arena *saved = cur;
    TFunc *f = &funcs[fi];
    Node *fn;

    cur = f->arena;
    fn = &cur->nodes[f->func];
    memset(symtype, 0, sizeof symtype);
    fprintf(dump_out, "  function $%s#%d", f->name, f->symbol);
    if (fn->ret == TY_INT) {
        fputs(" -> int\n", dump_out);
    } else {
        fputs(" -> void\n", dump_out);
    }
    {
        int i;

        for (i = 0; i < fn->nparams; i++) {
            Node *p = &cur->nodes[fn->params[i]];

            symtype[p->symbol] = TY_INT;
            fprintf(dump_out, "  parameter $%s#%d : int\n", p->name,
                    p->symbol);
        }
    }
    check_stmt(fn->body);
    cur = saved;
}

static void stage_typecheck(const Example *ex)
{
    int s;
    int i;

    fprintf(dump_out, "== stage_typecheck ==\n");
    nfuncs = 0;
    ncache = 0;
    for (s = 0; s < ex->ninst; s++) {
        Node *fn = &inst[s].nodes[spec_func[s]];
        Node *name = &inst[s].nodes[fn->a];

        funcs[nfuncs].name = name->name;
        funcs[nfuncs].arena = &inst[s];
        funcs[nfuncs].func = spec_func[s];
        funcs[nfuncs].symbol = name->symbol;
        funcs[nfuncs].spec = s;
        nfuncs = nfuncs + 1;
    }
    {
        Node *fn = &entry.nodes[entry_func];
        Node *name = &entry.nodes[fn->a];

        funcs[nfuncs].name = name->name;
        funcs[nfuncs].arena = &entry;
        funcs[nfuncs].func = entry_func;
        funcs[nfuncs].symbol = name->symbol;
        funcs[nfuncs].spec = -1;
        nfuncs = nfuncs + 1;
    }

    for (s = 0; s < ex->ninst; s++) {
        CacheEnt key;
        int hit = -1;

        memset(&key, 0, sizeof key);
        for (i = 0; i < spec_nesc[s]; i++) {
            if (spec_esc[s][i].kind == ESC_INT) {
                key.vals[key.n] = spec_esc[s][i].value;
                key.n = key.n + 1;
            }
        }
        fprintf(dump_out, "specialization %d ($%s#%d): key [", s,
                funcs[s].name, funcs[s].symbol);
        for (i = 0; i < key.n; i++) {
            if (i != 0) {
                fputs(", ", dump_out);
            }
            fprintf(dump_out, "%ld", key.vals[i]);
        }
        fputs("]\n", dump_out);
        for (i = 0; i < ncache; i++) {
            if (cache[i].n == key.n &&  // GCOVR_EXCL_BR_LINE: counts always agree
                memcmp(cache[i].vals, key.vals,
                       (size_t)key.n * sizeof key.vals[0]) == 0) {
                hit = i;
            }
        }
        if (hit >= 0) {
            stat_cached = stat_cached + 1;
            fprintf(dump_out, "  typecheck: cache hit, reuses specialization %d\n",
                    cache[hit].spec);
            funcs[s].arena = cache[hit].arena;
            funcs[s].func = cache[hit].func;
            funcs[s].symbol = cache[hit].symbol;
            continue;
        }
        stat_new = stat_new + 1;
        fputs("  typecheck: new\n", dump_out);
        check_func(s);
        cache[ncache].n = key.n;
        memcpy(cache[ncache].vals, key.vals, sizeof key.vals);
        cache[ncache].arena = funcs[s].arena;
        cache[ncache].func = funcs[s].func;
        cache[ncache].symbol = funcs[s].symbol;
        cache[ncache].spec = s;
        ncache = ncache + 1;
    }
    fputs("entry main:\n", dump_out);
    fputs("  typecheck: new\n", dump_out);
    check_func(nfuncs - 1);
    for (s = 0; s < ex->ninst; s++) {
        Node *fn = &inst[s].nodes[spec_func[s]];
        Node *name = &inst[s].nodes[fn->a];

        fprintf(dump_out, "typed specialization %d ($%s#%d):\n", s,
                name->name, name->symbol);
        cur = funcs[s].arena;
        print_term_func(funcs[s].func);
    }
    fputs("typed entry:\n", dump_out);
    cur = &entry;
    print_term_func(entry_func);
}

// ---------------------------------------------------------------------------
// Stage 4: lower the typed term to a flat instruction list.
// ---------------------------------------------------------------------------

enum {
    I_CONST, I_STR, I_MOV, I_ADD, I_SUB, I_MUL, I_LT, I_LOAD, I_STORE,
    I_LABEL, I_JMP, I_JZ, I_CALL, I_RET, I_PRINT, I_PRINTS, I_PAIR, I_SEL
};

typedef struct {
    int op;
    int dst;
    int s1;
    int s2;
    long imm;
    int label;
    const char *name;
} Insn;

typedef struct {
    const char *name;
    int nslots;
    int ret;
    int n;
    Insn ins[MAX_INSNS];
} Func;

static Func prog[MAX_FUNCS];
static int nprog;
static const char *strings[16];
static int nstrings;
static Func *lfunc;
static int slot_of[MAX_SYMBOLS];
static int nslots;
static int nextreg;
static int nlabels;
static int label_pc[64];
static int reach[MAX_FUNCS];

static int find_tfunc(const char *name)
{
    int i;

    for (i = 0; i < nfuncs; i++) {  // GCOVR_EXCL_BR_LINE: lookups always succeed
        if (strcmp(funcs[i].name, name) == 0) {
            return i;
        }
    }
    return 0;  // GCOVR_EXCL_LINE: every call target is a declared function
}

static int find_prog(const char *name)
{
    int i;

    for (i = 0; i < nprog; i++) {  // GCOVR_EXCL_BR_LINE: lookups always succeed
        if (strcmp(prog[i].name, name) == 0) {
            return i;
        }
    }
    return 0;  // GCOVR_EXCL_LINE: every call target is emitted before its caller
}

static int str_id(const char *s)
{
    strings[nstrings] = s;
    nstrings = nstrings + 1;
    return nstrings - 1;
}

static int new_reg(void)
{
    int r = nextreg;

    nextreg = nextreg + 1;
    return r;
}

static int new_label(void)
{
    int l = nlabels;

    nlabels = nlabels + 1;
    return l;
}

static void emit(int op, int dst, int s1, int s2, long imm, int label,
                 const char *name)
{
    Insn *in = &lfunc->ins[lfunc->n];

    in->op = op;
    in->dst = dst;
    in->s1 = s1;
    in->s2 = s2;
    in->imm = imm;
    in->label = label;
    in->name = name;
    lfunc->n = lfunc->n + 1;
}

static int alloc_slot(int sym)
{
    slot_of[sym] = nslots;
    nslots = nslots + 1;
    return slot_of[sym];
}

static int gen_expr(int idx);

static void gen_stmt(int idx)
{
    int i = idx;

    while (i >= 0) {
        Node *n = &cur->nodes[i];

        switch (n->kind) {  // GCOVR_EXCL_BR_LINE: every statement kind is a case here
        case N_VAR: {
            int slot = alloc_slot(n->symbol);
            int r = gen_expr(n->a);

            emit(I_STORE, slot, r, -1, 0, -1, NULL);
            break;
        }
        case N_SET: {
            int r = gen_expr(n->a);

            emit(I_STORE, slot_of[n->symbol], r, -1, 0, -1, NULL);
            break;
        }
        case N_WHILE: {
            int top = new_label();
            int done = new_label();

            emit(I_LABEL, -1, -1, -1, 0, top, NULL);
            {
                int r = gen_expr(n->a);

                emit(I_JZ, -1, r, -1, 0, done, NULL);
            }
            gen_stmt(n->b);
            emit(I_JMP, -1, -1, -1, 0, top, NULL);
            emit(I_LABEL, -1, -1, -1, 0, done, NULL);
            break;
        }
        case N_IF: {
            int alt = new_label();
            int done = new_label();

            {
                int r = gen_expr(n->a);

                emit(I_JZ, -1, r, -1, 0, alt, NULL);
            }
            gen_stmt(n->b);
            emit(I_JMP, -1, -1, -1, 0, done, NULL);
            emit(I_LABEL, -1, -1, -1, 0, alt, NULL);
            gen_stmt(n->c);
            emit(I_LABEL, -1, -1, -1, 0, done, NULL);
            break;
        }
        case N_RET:
            if (n->a >= 0) {
                int r = gen_expr(n->a);

                emit(I_RET, -1, r, -1, 0, -1, NULL);
            } else {
                emit(I_RET, -1, -1, -1, 0, -1, NULL);
            }
            break;
        case N_PRINT: {
            int r = gen_expr(n->a);

            emit(I_PRINT, -1, r, -1, 0, -1, NULL);
            break;
        }
        case N_PRINTS: {
            int r = gen_expr(n->a);

            emit(I_PRINTS, -1, r, -1, 0, -1, NULL);
            break;
        }
        case N_CALL:
            (void)gen_expr(i);
            break;
        }
        i = n->next;
    }
}

static int gen_expr(int idx)
{
    Node *n = &cur->nodes[idx];

    switch (n->kind) {
    case N_NUM:
    case N_CONST: {
        int r = new_reg();

        emit(I_CONST, r, -1, -1, n->num, -1, NULL);
        return r;
    }
    case N_STR: {
        int r = new_reg();
        int id = str_id(n->name);

        emit(I_STR, r, -1, -1, id, -1, n->name);
        return r;
    }
    case N_NAME: {
        int r = new_reg();

        emit(I_LOAD, r, slot_of[n->symbol], -1, 0, -1, NULL);
        return r;
    }
    case N_BIN: {
        int a = gen_expr(n->a);
        int b = gen_expr(n->b);
        int r = new_reg();
        int op = I_ADD;

        if (n->op == OP_SUB) {
            op = I_SUB;
        } else if (n->op == OP_MUL) {
            op = I_MUL;
        }
        emit(op, r, a, b, 0, -1, NULL);
        return r;
    }
    case N_CMP: {
        int a = gen_expr(n->a);
        int b = gen_expr(n->b);
        int r = new_reg();

        emit(I_LT, r, a, b, 0, -1, NULL);
        return r;
    }
    case N_CAST: {
        int a = gen_expr(n->a);
        int r = new_reg();

        emit(I_MOV, r, a, -1, 0, -1, NULL);
        return r;
    }
    case N_CONSTRUCT: {
        int a = gen_expr(n->a);
        int b = gen_expr(n->b);
        int r = new_reg();

        emit(I_PAIR, r, a, b, 0, -1, NULL);
        return r;
    }
    case N_SELECT: {
        int a = gen_expr(n->a);
        int r = new_reg();

        emit(I_SEL, r, a, -1, n->field, -1, NULL);
        return r;
    }
    default: {
        Node *callee = &cur->nodes[n->a];
        int fi = find_prog(callee->name);
        int a1 = -1;
        int a2 = -1;
        int r = new_reg();

        if (n->b >= 0) {
            a1 = gen_expr(n->b);
        }
        if (n->c >= 0) {
            a2 = gen_expr(n->c);
        }
        emit(I_CALL, r, a1, a2, fi, -1, NULL);
        return r;
    }
    }
}

static int scan_calls(int idx)
{
    Node *n = &cur->nodes[idx];
    int added = 0;
    int i;

    if (n->kind == N_CALL) {
        int fi = find_tfunc(cur->nodes[n->a].name);

        if (!reach[fi]) {
            reach[fi] = 1;
            added = 1;
        }
    }
    if (n->a >= 0) {
        added = added + scan_calls(n->a);
    }
    if (n->b >= 0) {
        added = added + scan_calls(n->b);
    }
    if (n->c >= 0) {
        added = added + scan_calls(n->c);
    }
    if (n->body >= 0) {
        added = added + scan_calls(n->body);
    }
    if (n->next >= 0) {
        added = added + scan_calls(n->next);
    }
    for (i = 0; i < n->nparams; i++) {
        added = added + scan_calls(n->params[i]);
    }
    return added;
}

static void emit_body(int fi, int pi)
{
    TFunc *f = &funcs[fi];
    Node *fn;
    int i;

    memset(slot_of, 0, sizeof slot_of);
    nslots = 0;
    nextreg = 0;
    nlabels = 0;
    lfunc = &prog[pi];
    lfunc->n = 0;
    cur = f->arena;
    fn = &cur->nodes[f->func];
    lfunc->ret = fn->ret;
    for (i = 0; i < fn->nparams; i++) {
        int slot = alloc_slot(cur->nodes[fn->params[i]].symbol);

        (void)slot;
    }
    gen_stmt(fn->body);
    if (lfunc->ins[lfunc->n - 1].op != I_RET) {
        emit(I_RET, -1, -1, -1, 0, -1, NULL);
    }
    lfunc->nslots = nslots;
    for (i = 0; i < lfunc->n; i++) {
        if (lfunc->ins[i].op == I_LABEL) {
            label_pc[lfunc->ins[i].label] = i;
        }
    }
    for (i = 0; i < lfunc->n; i++) {
        Insn *in = &lfunc->ins[i];

        if (in->op == I_JMP || in->op == I_JZ) {
            in->imm = label_pc[in->label];
        }
    }
}

static void print_func(Func *f)
{
    int i;

    fprintf(dump_out, "function %s (%d slots)\n", f->name, f->nslots);
    for (i = 0; i < f->n; i++) {
        Insn *in = &f->ins[i];

        switch (in->op) {
        case I_CONST:
            fprintf(dump_out, "  r%d = const %ld\n", in->dst, in->imm);
            break;
        case I_STR:
            fprintf(dump_out, "  r%d = str \"%s\"\n", in->dst, in->name);
            break;
        case I_MOV:
            fprintf(dump_out, "  r%d = mov r%d\n", in->dst, in->s1);
            break;
        case I_ADD:
            fprintf(dump_out, "  r%d = add r%d, r%d\n", in->dst, in->s1, in->s2);
            break;
        case I_SUB:
            fprintf(dump_out, "  r%d = sub r%d, r%d\n", in->dst, in->s1, in->s2);
            break;
        case I_MUL:
            fprintf(dump_out, "  r%d = mul r%d, r%d\n", in->dst, in->s1, in->s2);
            break;
        case I_LT:
            fprintf(dump_out, "  r%d = lt r%d, r%d\n", in->dst, in->s1, in->s2);
            break;
        case I_LOAD:
            fprintf(dump_out, "  r%d = load slot%d\n", in->dst, in->s1);
            break;
        case I_STORE:
            fprintf(dump_out, "  store slot%d, r%d\n", in->dst, in->s1);
            break;
        case I_LABEL:
            fprintf(dump_out, "L%d:\n", in->label);
            break;
        case I_JMP:
            fprintf(dump_out, "  jmp L%d\n", in->label);
            break;
        case I_JZ:
            fprintf(dump_out, "  jz r%d, L%d\n", in->s1, in->label);
            break;
        case I_CALL:
            fprintf(dump_out, "  r%d = call %s", in->dst, prog[in->imm].name);
            if (in->s1 >= 0) {
                fprintf(dump_out, " r%d", in->s1);
            }
            if (in->s2 >= 0) {
                fprintf(dump_out, ", r%d", in->s2);
            }
            fputc('\n', dump_out);
            break;
        case I_RET:
            if (in->s1 >= 0) {
                fprintf(dump_out, "  ret r%d\n", in->s1);
            } else {
                fputs("  ret\n", dump_out);
            }
            break;
        case I_PRINT:
            fprintf(dump_out, "  print r%d\n", in->s1);
            break;
        case I_PRINTS:
            fprintf(dump_out, "  printstr r%d\n", in->s1);
            break;
        case I_PAIR:
            fprintf(dump_out, "  r%d = pair r%d, r%d\n", in->dst, in->s1, in->s2);
            break;
        default:
            fprintf(dump_out, "  r%d = sel r%d, %s\n", in->dst, in->s1,
                    in->imm == 0 ? "x" : "y");
            break;
        }
    }
}

static void stage_lower(const Example *ex)
{
    int mainf = nfuncs - 1;
    int i;
    int round;

    fprintf(dump_out, "== stage_lower ==\n");
    memset(reach, 0, sizeof reach);
    reach[mainf] = 1;
    round = 1;
    while (round != 0) {
        round = 0;
        for (i = 0; i < nfuncs; i++) {
            if (reach[i]) {
                cur = funcs[i].arena;
                round = round + scan_calls(funcs[i].func);
            }
        }
    }
    fputs("reachable from main: main", dump_out);
    for (i = 0; i < nfuncs - 1; i++) {
        if (reach[i]) {
            fprintf(dump_out, ", %s", funcs[i].name);
        }
    }
    fputc('\n', dump_out);
    for (i = 0; i < nfuncs - 1; i++) {
        if (!reach[i]) {
            fprintf(dump_out, "skipped (not reachable from main): %s\n",
                    funcs[i].name);
        }
    }
    nprog = 0;
    strings[0] = "";
    nstrings = 0;
    prog[nprog].name = funcs[mainf].name;
    nprog = nprog + 1;
    for (i = 0; i < nfuncs - 1; i++) {
        if (reach[i]) {
            prog[nprog].name = funcs[i].name;
            nprog = nprog + 1;
        }
    }
    emit_body(mainf, 0);
    {
        int pi = 1;

        for (i = 0; i < nfuncs - 1; i++) {
            if (reach[i]) {
                emit_body(i, pi);
                pi = pi + 1;
            }
        }
    }
    for (i = 0; i < nprog; i++) {
        print_func(&prog[i]);
    }
    (void)ex;
}

// ---------------------------------------------------------------------------
// Stage 5: run the flat instruction list.
// ---------------------------------------------------------------------------

typedef struct {
    long slot[MAX_SLOTS];
    long reg[MAX_REGS];
} Frame;

static long pairs[MAX_PAIRS][2];
static int npairs;

static long run_func(int fi, const long *args, int nargs)
{
    Frame fr;
    int pc = 0;
    int i;

    for (i = 0; i < MAX_SLOTS; i++) {
        fr.slot[i] = 0;
    }
    for (i = 0; i < MAX_REGS; i++) {
        fr.reg[i] = 0;
    }
    for (i = 0; i < nargs; i++) {
        fr.slot[i] = args[i];
    }
    for (;;) {
        Insn *in = &prog[fi].ins[pc];

        switch (in->op) {
        case I_CONST:
            fr.reg[in->dst] = in->imm;
            break;
        case I_STR:
            fr.reg[in->dst] = in->imm;
            break;
        case I_MOV:
            fr.reg[in->dst] = fr.reg[in->s1];
            break;
        case I_ADD:
            fr.reg[in->dst] = fr.reg[in->s1] + fr.reg[in->s2];
            break;
        case I_SUB:
            fr.reg[in->dst] = fr.reg[in->s1] - fr.reg[in->s2];
            break;
        case I_MUL:
            fr.reg[in->dst] = fr.reg[in->s1] * fr.reg[in->s2];
            break;
        case I_LT:
            fr.reg[in->dst] = fr.reg[in->s1] < fr.reg[in->s2];
            break;
        case I_LOAD:
            fr.reg[in->dst] = fr.slot[in->s1];
            break;
        case I_STORE:
            fr.slot[in->dst] = fr.reg[in->s1];
            break;
        case I_LABEL:
            break;
        case I_JMP:
            pc = (int)in->imm;
            continue;
        case I_JZ:
            if (fr.reg[in->s1] == 0) {
                pc = (int)in->imm;
                continue;
            }
            break;
        case I_CALL: {
            long callargs[2];
            int n = 0;

            if (in->s1 >= 0) {
                callargs[n] = fr.reg[in->s1];
                n = n + 1;
            }
            if (in->s2 >= 0) {
                callargs[n] = fr.reg[in->s2];
                n = n + 1;
            }
            fr.reg[in->dst] = run_func((int)in->imm, callargs, n);
            break;
        }
        case I_RET:
            if (in->s1 >= 0) {
                return fr.reg[in->s1];
            }
            return 0;
        case I_PRINT:
            printf("%ld\n", fr.reg[in->s1]);
            break;
        case I_PRINTS:
            printf("%s\n", strings[fr.reg[in->s1]]);
            break;
        case I_PAIR:
            pairs[npairs][0] = fr.reg[in->s1];
            pairs[npairs][1] = fr.reg[in->s2];
            fr.reg[in->dst] = npairs;
            npairs = npairs + 1;
            break;
        default:
            fr.reg[in->dst] = pairs[fr.reg[in->s1]][in->imm];
            break;
        }
        pc = pc + 1;
    }
}

static void stage_run(const Example *ex)
{
    int mainf = find_prog("main");
    int i;
    int escapes = 0;

    fprintf(dump_out, "== stage_run ==\n");
    npairs = 1;
    (void)run_func(mainf, NULL, 0);
    for (i = 0; i < MAX_INST; i++) {
        escapes = escapes + spec_nesc[i];
    }
    fputs("(program output is on stdout)\n", dump_out);
    fprintf(dump_out,
            "counters: escapes evaluated %d, symbols renamed %d, "
            "specializations %d, typechecks %d new, %d cached\n",
            escapes, nsymbols, ex->ninst, stat_new, stat_cached);
}

int main(int argc, char **argv)
{
    Example conf;

    dump_out = stderr;
    if (argc < 2) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }
    if (strcmp(argv[1], "hello") != 0 && strcmp(argv[1], "arithmetic") != 0 &&
        strcmp(argv[1], "branch") != 0 && strcmp(argv[1], "call") != 0 &&
        strcmp(argv[1], "loop") != 0 && strcmp(argv[1], "blocksize") != 0 &&
        strcmp(argv[1], "twice") != 0) {
        fprintf(stderr, "unknown example: %s\n", argv[1]);
        return 2;
    }
    build_example(argv[1], &conf);
    stage_quote(&conf);
    stage_specialize(&conf);
    stage_typecheck(&conf);
    stage_lower(&conf);
    stage_run(&conf);
    return 0;
}
