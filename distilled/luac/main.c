/*
 * luac: the PUC Lua 5.4 compiler, cut down to expression descriptors and register
 * allocation.
 *
 * Lua's compiler does not build a tree of intermediate code. Every expression is
 * immediately described by an `expdesc`: either it already lives in a register, or it is a
 * constant, or it is a pending instruction whose destination register is still unknown, or
 * it is a jump, or a call whose number of results is still open. Discharging a descriptor
 * into a register is what allocates registers: the parser walks the expression, descriptors
 * pile up on the register stack, and freeing a descriptor releases its register. Constants
 * are folded as the tree is walked, and conditions become chains of jumps whose destinations
 * are patched later.
 *
 * The result is real Lua 5.4 bytecode. `stage_code` prints it as a listing in the shape of
 * `luac -l`, and `stage_run` executes it in a small copy of the dispatch loop.
 *
 * Usage: ./a.out <example> [code.bin]
 *   Prints the program's output on stdout and the intermediate form after each stage on
 *   stderr. Writes the main chunk's instruction words to code.bin if a path is given.
 *
 * Stages:
 *   stage_ast       the source tree the parser would hand to the code generator
 *   stage_expdesc   compile it, logging descriptors, folds and register allocation
 *   stage_code      list the prototypes and their instruction words
 *   stage_run       execute the main chunk
 *
 * The examples are small Lua programs; the tree for each one is built by hand, in
 * `build_<example>`, because the repository leaves the tokenizer and parser out. That is the
 * only part of the compiler that is not here: the walk from tree to bytecode is the real
 * design.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define P(...) fprintf(stderr, __VA_ARGS__)

/* ------------------------------------------------------------------------------------------
 * Instruction layout, from lopcodes.h of Lua 5.4
 *
 *   iABC   op:7  A:8  k:1  B:8  C:8
 *   iABx   op:7  A:8  Bx:17
 *   isJ    op:7  sJ:25
 * ---------------------------------------------------------------------------------------- */

enum opcode {
    OP_MOVE = 0,
    OP_LOADI = 1,
    OP_LOADF = 2,
    OP_LOADK = 3,
    OP_LOADFALSE = 5,
    OP_LFALSESKIP = 6,
    OP_LOADTRUE = 7,
    OP_LOADNIL = 8,
    OP_GETUPVAL = 9,
    OP_GETTABUP = 11,
    OP_GETTABLE = 12,
    OP_SETTABUP = 15,
    OP_SETTABLE = 16,
    OP_ADDI = 21,
    OP_ADD = 34,
    OP_SUB = 35,
    OP_MUL = 36,
    OP_MMBIN = 46,
    OP_MMBINI = 47,
    OP_UNM = 49,
    OP_JMP = 56,
    OP_LT = 58,
    OP_LTI = 62,
    OP_GTI = 64,
    OP_TEST = 66,
    OP_TESTSET = 67,
    OP_CALL = 68,
    OP_RETURN = 70,
    OP_RETURN0 = 71,
    OP_RETURN1 = 72,
    OP_FORLOOP = 73,
    OP_FORPREP = 74,
    OP_CLOSURE = 79,
    OP_VARARGPREP = 81,
};

static const char *const op_names[] = {
    [OP_MOVE] = "MOVE",         [OP_LOADI] = "LOADI",       [OP_LOADF] = "LOADF",
    [OP_LOADK] = "LOADK",       [OP_LOADFALSE] = "LOADFALSE", [OP_LFALSESKIP] = "LFALSESKIP",
    [OP_LOADTRUE] = "LOADTRUE", [OP_LOADNIL] = "LOADNIL",   [OP_GETUPVAL] = "GETUPVAL",
    [OP_GETTABUP] = "GETTABUP", [OP_GETTABLE] = "GETTABLE", [OP_SETTABUP] = "SETTABUP",
    [OP_SETTABLE] = "SETTABLE", [OP_ADDI] = "ADDI",         [OP_ADD] = "ADD",
    [OP_SUB] = "SUB",           [OP_MUL] = "MUL",           [OP_MMBIN] = "MMBIN",
    [OP_MMBINI] = "MMBINI",     [OP_UNM] = "UNM",           [OP_JMP] = "JMP",
    [OP_LT] = "LT",             [OP_LTI] = "LTI",           [OP_GTI] = "GTI",
    [OP_TEST] = "TEST",         [OP_TESTSET] = "TESTSET",   [OP_CALL] = "CALL",
    [OP_RETURN] = "RETURN",     [OP_RETURN0] = "RETURN0",   [OP_RETURN1] = "RETURN1",
    [OP_FORLOOP] = "FORLOOP",   [OP_FORPREP] = "FORPREP",   [OP_CLOSURE] = "CLOSURE",
    [OP_VARARGPREP] = "VARARGPREP",
};

#define POS_A 7
#define POS_K 15
#define POS_B 16
#define POS_C 24
#define MAXARG_BX ((1 << 17) - 1)
#define OFFSET_SBX (MAXARG_BX >> 1)
#define MAXARG_SJ ((1 << 25) - 1)
#define OFFSET_SJ (MAXARG_SJ >> 1)
#define MAXARG_C 255
#define OFFSET_SC (MAXARG_C >> 1)

#define GET_OP(i) ((int)((i) & 0x7f))
#define GET_A(i) ((int)(((i) >> POS_A) & 0xff))
#define GET_K(i) ((int)(((i) >> POS_K) & 1))
#define GET_B(i) ((int)(((i) >> POS_B) & 0xff))
#define GET_C(i) ((int)(((i) >> POS_C) & 0xff))
#define GET_BX(i) ((int)((i) >> POS_K))
#define GET_SBX(i) (GET_BX(i) - OFFSET_SBX)
#define GET_SJ(i) ((int)((i) >> POS_A) - OFFSET_SJ)
#define GET_SB(i) (GET_B(i) - OFFSET_SC)
#define GET_SC(i) (GET_C(i) - OFFSET_SC)

#define ABCK(op, a, b, c, k)                                                                   \
    ((uint32_t)(op) | (uint32_t)(a) << POS_A | (uint32_t)(k) << POS_K | (uint32_t)(b) << POS_B \
     | (uint32_t)(c) << POS_C)
#define ABC(op, a, b, c) ABCK(op, a, b, c, 0)
#define ABX(op, a, bx) ((uint32_t)(op) | (uint32_t)(a) << POS_A | (uint32_t)(bx) << POS_K)
#define ASBX(op, a, sbx) ABX(op, a, (sbx) + OFFSET_SBX)
#define SJ(op, j) ((uint32_t)(op) | (uint32_t)((j) + OFFSET_SJ) << POS_A)
#define SETARG_A(i, a) ((i) = ((i) & ~(0xffu << POS_A)) | (uint32_t)(a) << POS_A)
#define SETARG_B(i, b) ((i) = ((i) & ~(0xffu << POS_B)) | (uint32_t)(b) << POS_B)
#define SETARG_C(i, c) ((i) = ((i) & ~(0xffu << POS_C)) | (uint32_t)(c) << POS_C)
#define SETARG_K(i, k) ((i) = ((i) & ~(1u << POS_K)) | (uint32_t)(k) << POS_K)
#define SETARG_BX(i, bx)                                                                   \
    ((i) = ((i) & ~((uint32_t)MAXARG_BX << POS_K)) | (uint32_t)((bx) & MAXARG_BX) << POS_K)
#define SETARG_SJ(i, sj) ((i) = ((i) & 0x7fu) | (uint32_t)((sj) + OFFSET_SJ) << POS_A)
#define SET_OPCODE(i, op) ((i) = ((i) & ~0x7fu) | (uint32_t)(op))

#define NO_JUMP (-1)
#define NO_REG 255

/* ------------------------------------------------------------------------------------------
 * The source tree
 *
 * One node type holds every expression, and one every statement. The builders below are
 * what the missing parser would call.
 * ---------------------------------------------------------------------------------------- */

enum ast_kind {
    X_INT,
    X_FLT,
    X_STR,
    X_NIL,
    X_TRUE,
    X_FALSE,
    X_NAME,
    X_BIN,
    X_UNM,
    X_INDEX,
    X_CALL,
};

enum binop { B_ADD, B_SUB, B_MUL, B_LT, B_GT, B_AND, B_OR };

struct func;
struct expr {
    enum ast_kind kind;
    long long ival;
    double nval;
    const char *sval;
    enum binop op;
    struct expr *a;
    struct expr *b;
    struct expr *args;
    struct expr *next;
    struct func *fn;
};

enum stmt_kind { S_LOCAL, S_LOCALFUNC, S_ASSIGN, S_CALL, S_IF, S_WHILE, S_FORNUM, S_RETURN };

struct block {
    struct stmt *head;
    struct stmt *tail;
    int n;
};

struct stmt {
    enum stmt_kind kind;
    struct stmt *next;
    const char *name;
    const char *names[3];
    int nnames;
    struct expr *exprs;
    struct expr *target;
    struct expr *value;
    struct func *fn;
    struct expr *cond;
    struct block *thenb;
    struct block *elseb;
    struct block *body;
    struct expr *init;
    struct expr *limit;
    struct expr *step;
};

struct func {
    const char *name;
    const char *params[4];
    int nparams;
    struct block body;
    int is_vararg;
};

/* One static arena holds every node, prototype and string: the compiler never frees them,
 * and an arena keeps the process leak-free for the sanitizer build. */
#define ARENA_SIZE (1u << 20)
static unsigned char g_arena[ARENA_SIZE];
static size_t g_arena_used;

static void *xalloc(size_t n)
{
    size_t at = (g_arena_used + 15u) & ~(size_t)15u;
    void *p;
    if (at + n > ARENA_SIZE) // GCOVR_EXCL_BR_LINE: the examples use a few kilobytes
        abort(); // GCOVR_EXCL_LINE: the arena is sized for every example
    p = g_arena + at;
    g_arena_used = at + n;
    memset(p, 0, n);
    return p;
}

static struct expr *xnew(enum ast_kind kind)
{
    struct expr *e = xalloc(sizeof(*e));
    e->kind = kind;
    return e;
}

static struct expr *x_int(long long v)
{
    struct expr *e = xnew(X_INT);
    e->ival = v;
    return e;
}

static struct expr *x_flt(double v)
{
    struct expr *e = xnew(X_FLT);
    e->nval = v;
    return e;
}

static struct expr *x_str(const char *s)
{
    struct expr *e = xnew(X_STR);
    e->sval = s;
    return e;
}

static struct expr *x_nil(void)
{
    return xnew(X_NIL);
}

static struct expr *x_true(void)
{
    return xnew(X_TRUE);
}

static struct expr *x_false(void)
{
    return xnew(X_FALSE);
}

static struct expr *x_name(const char *s)
{
    struct expr *e = xnew(X_NAME);
    e->sval = s;
    return e;
}

static struct expr *x_bin(enum binop op, struct expr *a, struct expr *b)
{
    struct expr *e = xnew(X_BIN);
    e->op = op;
    e->a = a;
    e->b = b;
    return e;
}

static struct expr *x_unm(struct expr *a)
{
    struct expr *e = xnew(X_UNM);
    e->a = a;
    return e;
}

static struct expr *x_index(struct expr *t, struct expr *k)
{
    struct expr *e = xnew(X_INDEX);
    e->a = t;
    e->b = k;
    return e;
}

static struct expr *x_call(struct expr *f, struct expr *args)
{
    struct expr *e = xnew(X_CALL);
    e->a = f;
    e->args = args;
    return e;
}

static struct expr *x_append(struct expr *list, struct expr *e)
{
    struct expr *p;
    if (list == NULL)
        return e;
    for (p = list; p->next != NULL; p = p->next) {
    }
    p->next = e;
    return list;
}

static struct stmt *st_new(enum stmt_kind kind)
{
    struct stmt *s = xalloc(sizeof(*s));
    s->kind = kind;
    return s;
}

static void block_add(struct block *b, struct stmt *s)
{
    if (b->head == NULL)
        b->head = s;
    else
        b->tail->next = s;
    b->tail = s;
    b->n++;
}

static struct block *block_new(void)
{
    return xalloc(sizeof(struct block));
}

static struct func *func_new(const char *name, int nparams, const char *p0, const char *p1)
{
    struct func *f = xalloc(sizeof(*f));
    f->name = name;
    f->params[0] = p0;
    f->params[1] = p1;
    f->nparams = nparams;
    return f;
}

static struct stmt *st_local(const char *name, struct expr *e)
{
    struct stmt *s = st_new(S_LOCAL);
    s->nnames = 1;
    s->names[0] = name;
    s->exprs = e;
    return s;
}

static struct stmt *st_local3(const char *a, const char *b, const char *c, struct expr *e)
{
    struct stmt *s = st_new(S_LOCAL);
    s->nnames = 3;
    s->names[0] = a;
    s->names[1] = b;
    s->names[2] = c;
    s->exprs = e;
    return s;
}

static struct stmt *st_local_novals(const char *name)
{
    return st_local(name, NULL);
}

static struct stmt *st_localfunc(const char *name, struct func *f)
{
    struct stmt *s = st_new(S_LOCALFUNC);
    s->name = name;
    s->fn = f;
    return s;
}

static struct stmt *st_assign(struct expr *target, struct expr *value)
{
    struct stmt *s = st_new(S_ASSIGN);
    s->target = target;
    s->value = value;
    return s;
}

static struct stmt *st_call(struct expr *call)
{
    struct stmt *s = st_new(S_CALL);
    s->exprs = call;
    return s;
}

static struct stmt *st_if(struct expr *cond, struct block *thenb, struct block *elseb)
{
    struct stmt *s = st_new(S_IF);
    s->cond = cond;
    s->thenb = thenb;
    s->elseb = elseb;
    return s;
}

static struct stmt *st_while(struct expr *cond, struct block *body)
{
    struct stmt *s = st_new(S_WHILE);
    s->cond = cond;
    s->body = body;
    return s;
}

static struct stmt *st_for(const char *name, struct expr *init, struct expr *limit,
                           struct expr *step, struct block *body)
{
    struct stmt *s = st_new(S_FORNUM);
    s->name = name;
    s->init = init;
    s->limit = limit;
    s->step = step;
    s->body = body;
    return s;
}

static struct stmt *st_return(struct expr *e)
{
    struct stmt *s = st_new(S_RETURN);
    s->exprs = e;
    return s;
}

/* ------------------------------------------------------------------------------------------
 * stage_ast: print the tree
 * ---------------------------------------------------------------------------------------- */

static const char *const binop_name[] = {
    [B_ADD] = "+", [B_SUB] = "-", [B_MUL] = "*", [B_LT] = "<", [B_GT] = ">", [B_AND] = "and",
    [B_OR] = "or",
};

static void print_indent(int depth)
{
    int i;
    for (i = 0; i < depth; i++)
        P("  ");
}

static void print_expr(const struct expr *e, int depth)
{
    const struct expr *p;
    switch (e->kind) { // GCOVR_EXCL_BR_LINE: every expression kind has a case
    case X_INT:
        P("int %lld", e->ival);
        break;
    case X_FLT:
        P("float %.17g", e->nval);
        break;
    case X_STR:
        P("string \"%s\"", e->sval);
        break;
    case X_NIL:
        P("nil");
        break;
    case X_TRUE:
        P("true");
        break;
    case X_FALSE:
        P("false");
        break;
    case X_NAME:
        P("name %s", e->sval);
        break;
    case X_BIN:
        P("(%s ", binop_name[e->op]);
        print_expr(e->a, depth);
        P(" ");
        print_expr(e->b, depth);
        P(")");
        break;
    case X_UNM:
        P("(- ");
        print_expr(e->a, depth);
        P(")");
        break;
    case X_INDEX:
        P("(index ");
        print_expr(e->a, depth);
        P(" ");
        print_expr(e->b, depth);
        P(")");
        break;
    case X_CALL:
        P("(call ");
        print_expr(e->a, depth);
        for (p = e->args; p != NULL; p = p->next) {
            P(" ");
            print_expr(p, depth);
        }
        P(")");
        break;
    }
}

static void print_block(const struct block *b, int depth);
static void print_params(const struct func *f);

static void print_stmt(const struct stmt *s, int depth)
{
    int i;
    print_indent(depth);
    switch (s->kind) { // GCOVR_EXCL_BR_LINE: every statement kind has a case
    case S_LOCAL:
        P("local");
        for (i = 0; i < s->nnames; i++)
            P(" %s", s->names[i]);
        if (s->exprs != NULL) {
            struct expr *e;
            P(" =");
            for (e = s->exprs; e != NULL; e = e->next) {
                P(" ");
                print_expr(e, depth);
            }
        }
        P("\n");
        break;
    case S_LOCALFUNC:
        P("local function %s", s->name);
        print_params(s->fn);
        P("\n");
        print_block(&s->fn->body, depth + 1);
        break;
    case S_ASSIGN:
        P("assign ");
        print_expr(s->target, depth);
        P(" ");
        print_expr(s->value, depth);
        P("\n");
        break;
    case S_CALL:
        print_expr(s->exprs, depth);
        P("\n");
        break;
    case S_IF:
        P("if ");
        print_expr(s->cond, depth);
        P("\n");
        print_block(s->thenb, depth + 1);
        if (s->elseb != NULL) {
            print_indent(depth);
            P("else\n");
            print_block(s->elseb, depth + 1);
        }
        break;
    case S_WHILE:
        P("while ");
        print_expr(s->cond, depth);
        P("\n");
        print_block(s->body, depth + 1);
        break;
    case S_FORNUM:
        P("for %s = ", s->name);
        print_expr(s->init, depth);
        P(" ");
        print_expr(s->limit, depth);
        if (s->step != NULL) {
            P(" ");
            print_expr(s->step, depth);
        }
        P("\n");
        print_block(s->body, depth + 1);
        break;
    case S_RETURN:
        P("return");
        if (s->exprs != NULL) {
            struct expr *e;
            for (e = s->exprs; e != NULL; e = e->next) {
                P(" ");
                print_expr(e, depth);
            }
        }
        P("\n");
        break;
    }
}

static void print_block(const struct block *b, int depth)
{
    const struct stmt *s;
    for (s = b->head; s != NULL; s = s->next)
        print_stmt(s, depth);
}

static void print_params(const struct func *f)
{
    int i;
    P("(");
    for (i = 0; i < f->nparams; i++) {
        if (i != 0)
            P(", ");
        P("%s", f->params[i]);
    }
    P(")");
}

static void print_func(const struct func *f)
{
    P("function %s", f->name);
    print_params(f);
    P("\n");
    print_block(&f->body, 1);
}

/* ------------------------------------------------------------------------------------------
 * Prototypes, constants and function states
 * ---------------------------------------------------------------------------------------- */

#define MAXCODE 256
#define MAXK 64
#define MAXUP 8
#define MAXKIDS 16
#define MAXVARS 32
#define MAXPROTOS 16

enum kkind { K_INT, K_FLT, K_STR };

struct kentry {
    enum kkind kind;
    long long ival;
    double nval;
    const char *sval;
};

struct updesc {
    const char *name;
    int instack;
    int idx;
};

struct proto {
    const char *name;
    int numparams;
    int is_vararg;
    int maxstack;
    uint32_t code[MAXCODE];
    int ncode;
    struct kentry k[MAXK];
    int nk;
    struct updesc ups[MAXUP];
    int nups;
    struct proto *kids[MAXKIDS];
    int nkids;
};

struct fs {
    struct proto *p;
    struct fs *prev;
    int freereg;
    int nactvar;
    const char *actvars[MAXVARS];
    int needclose;
};

static struct proto *g_protos[MAXPROTOS];
static int g_nprotos;

static struct proto *proto_new(const char *name)
{
    struct proto *p = xalloc(sizeof(*p));
    p->name = name;
    p->maxstack = 2; /* registers 0 and 1 are always valid, as in open_func */
    g_protos[g_nprotos++] = p;
    return p;
}

static int fitsBx(long long i)
{
    return -OFFSET_SBX <= i && i <= MAXARG_BX - OFFSET_SBX;
}

static int fitsC(long long i)
{
    return -OFFSET_SC <= i && i <= MAXARG_C - OFFSET_SC;
}

static int int2sC(long long i)
{
    return (int)(i + OFFSET_SC);
}

static int samek(const struct kentry *k, enum kkind kind, long long iv, double nv,
                 const char *sv)
{
    if (k->kind != kind)
        return 0;
    if (kind == K_INT)
        return k->ival == iv;
    if (kind == K_FLT)
        return k->nval == nv;
    return strcmp(k->sval, sv) == 0;
}

static int addk(struct fs *fs, enum kkind kind, long long iv, double nv, const char *sv)
{
    struct proto *p = fs->p;
    int i;
    for (i = 0; i < p->nk; i++) {
        if (samek(&p->k[i], kind, iv, nv, sv))
            break;
    }
    if (i == p->nk) {
        p->k[i].kind = kind;
        p->k[i].ival = iv;
        p->k[i].nval = nv;
        p->k[i].sval = sv;
        p->nk++;
    }
    return i;
}

static int k_intk(struct fs *fs, long long v)
{
    return addk(fs, K_INT, v, 0.0, NULL);
}

static int k_numk(struct fs *fs, double v)
{
    return addk(fs, K_FLT, 0, v, NULL);
}

static int k_strk(struct fs *fs, const char *s)
{
    return addk(fs, K_STR, 0, 0.0, s);
}

static int k_code(struct fs *fs, uint32_t ins)
{
    int pc = fs->p->ncode;
    fs->p->code[pc] = ins;
    fs->p->ncode = pc + 1;
    return pc;
}

static int k_codeABC(struct fs *fs, int op, int a, int b, int c)
{
    return k_code(fs, ABC(op, a, b, c));
}

static int k_codeABCk(struct fs *fs, int op, int a, int b, int c, int k)
{
    return k_code(fs, ABCK(op, a, b, c, k));
}

static int k_codeABx(struct fs *fs, int op, int a, int bx)
{
    return k_code(fs, ABX(op, a, bx));
}

static int k_codeAsBx(struct fs *fs, int op, int a, int sbx)
{
    return k_code(fs, ASBX(op, a, sbx));
}

static int k_codesJ(struct fs *fs, int op, int sj)
{
    return k_code(fs, SJ(op, sj));
}

static int k_getlabel(struct fs *fs)
{
    return fs->p->ncode;
}

static int nvarstack(const struct fs *fs)
{
    return fs->nactvar;
}

static void k_checkstack(struct fs *fs, int n)
{
    if (fs->freereg + n > fs->p->maxstack)
        fs->p->maxstack = fs->freereg + n;
}

static void k_reserveregs(struct fs *fs, int n)
{
    k_checkstack(fs, n);
    fs->freereg += n;
}

static void k_freereg(struct fs *fs, int reg)
{
    if (reg >= nvarstack(fs))
        fs->freereg--;
}

static void k_freeregs(struct fs *fs, int r1, int r2)
{
    if (r1 > r2) {
        k_freereg(fs, r1);
        k_freereg(fs, r2);
    } else {
        k_freereg(fs, r2);
        k_freereg(fs, r1);
    }
}

/* ------------------------------------------------------------------------------------------
 * Expression descriptors
 *
 * The descriptor kinds are the ones in lparser.h. VINDEXSTR, VINDEXI, VCONST and VVARARG
 * are left out: the examples index only by a register or a string key, and use no varargs.
 * ---------------------------------------------------------------------------------------- */

enum expkind {
    VVOID,
    VNIL,
    VTRUE,
    VFALSE,
    VK,
    VKFLT,
    VKINT,
    VKSTR,
    VNONRELOC,
    VLOCAL,
    VUPVAL,
    VINDEXED,
    VINDEXUP,
    VJMP,
    VRELOC,
    VCALL,
};

static const char *const kind_name[] = {
    [VVOID] = "VVOID",       [VNIL] = "VNIL",         [VTRUE] = "VTRUE",
    [VFALSE] = "VFALSE",     [VK] = "VK",             [VKFLT] = "VKFLT",
    [VKINT] = "VKINT",       [VKSTR] = "VKSTR",       [VNONRELOC] = "VNONRELOC",
    [VLOCAL] = "VLOCAL",     [VUPVAL] = "VUPVAL",     [VINDEXED] = "VINDEXED",
    [VINDEXUP] = "VINDEXUP", [VJMP] = "VJMP",         [VRELOC] = "VRELOC",
    [VCALL] = "VCALL",
};

struct expdesc {
    enum expkind k;
    long long ival;
    double nval;
    const char *sval;
    int info;
    int t, f;
    int tab;
    int key;
};

static void ed_init(struct expdesc *e, enum expkind k)
{
    memset(e, 0, sizeof(*e));
    e->k = k;
    e->t = NO_JUMP;
    e->f = NO_JUMP;
}

static int hasjumps(const struct expdesc *e)
{
    return e->t != NO_JUMP || e->f != NO_JUMP;
}

/* Later code generation helpers and the statement walk, all defined below. */
static int k_exp2anyreg(struct fs *fs, struct expdesc *e);
static void k_setoneret(struct fs *fs, struct expdesc *e);
static void k_setreturns(struct fs *fs, struct expdesc *e, int nresults);
static void k_storevar(struct fs *fs, struct expdesc *var, struct expdesc *ex);
static void k_ret(struct fs *fs, int first, int nret);
static void k_finish(struct fs *fs);
static void k_infix(struct fs *fs, enum binop op, struct expdesc *v);
static void k_posfix(struct fs *fs, enum binop op, struct expdesc *e1, struct expdesc *e2);
static void k_prefix_minus(struct fs *fs, struct expdesc *e);
static void k_nil(struct fs *fs, int from, int n);
static void k_goiftrue(struct fs *fs, struct expdesc *e);
static void k_goiffalse(struct fs *fs, struct expdesc *e);
static void compile_stmts(struct fs *fs, struct block *b);

static int isCint(const struct expdesc *e)
{
    return e->k == VKINT && fitsC(e->ival);
}

static int isSCint(const struct expdesc *e)
{
    return isCint(e);
}

static void swapexps(struct expdesc *e1, struct expdesc *e2)
{
    struct expdesc tmp = *e1;
    *e1 = *e2;
    *e2 = tmp;
}

/* Every caller has checked VKSTR first. */
static void str2K(struct fs *fs, struct expdesc *e)
{
    e->info = k_strk(fs, e->sval);
    e->k = VK;
}

static int exp2K(struct fs *fs, struct expdesc *e)
{
    int info;
    if (hasjumps(e))
        return 0;
    if (e->k == VKINT) {
        info = k_intk(fs, e->ival);
        e->k = VK;
        e->info = info;
        return 1;
    }
    if (e->k == VKFLT) {
        info = k_numk(fs, e->nval);
        e->k = VK;
        e->info = info;
        return 1;
    }
    if (e->k == VKSTR) {
        str2K(fs, e);
        return 1;
    }
    return 0;
}

static int exp2RK(struct fs *fs, struct expdesc *e)
{
    if (exp2K(fs, e))
        return 1;
    k_exp2anyreg(fs, e);
    return 0;
}

static void codeABRK(struct fs *fs, int op, int a, int b, struct expdesc *ex)
{
    int k = exp2RK(fs, ex);
    k_codeABCk(fs, op, a, b, ex->info, k);
}

/* ------------------------------------------------------------------------------------------
 * Jump lists
 * ---------------------------------------------------------------------------------------- */

static int getjump(struct fs *fs, int pc)
{
    int offset = GET_SJ(fs->p->code[pc]);
    if (offset == NO_JUMP)
        return NO_JUMP;
    return pc + 1 + offset;
}

static void fixjump(struct fs *fs, int pc, int dest)
{
    uint32_t *ins = &fs->p->code[pc];
    int offset = dest - (pc + 1);
    SETARG_SJ(*ins, offset);
}

/* FORPREP and FORLOOP carry a Bx offset, and FORLOOP's is counted backwards. */
static void fixforjump(struct fs *fs, int pc, int dest, int back)
{
    uint32_t *ins = &fs->p->code[pc];
    int offset = dest - (pc + 1);
    if (back)
        offset = -offset;
    SETARG_BX(*ins, offset);
}

static int testTMode(int op)
{
    return op >= OP_LT && op <= OP_TESTSET;
}

static int getjumpcontrol(struct fs *fs, int pc)
{
    if (pc >= 1 && testTMode(GET_OP(fs->p->code[pc - 1]))) // GCOVR_EXCL_BR_LINE: a jump never sits at 0
        return pc - 1;
    return pc;
}

static int patchtestreg(struct fs *fs, int node, int reg)
{
    uint32_t *ins = &fs->p->code[getjumpcontrol(fs, node)];
    if (GET_OP(*ins) != OP_TESTSET)
        return 0;
    if (reg != NO_REG && reg != GET_B(*ins))
        SETARG_A(*ins, reg);
    else
        *ins = ABCK(OP_TEST, GET_B(*ins), 0, 0, GET_K(*ins));
    return 1;
}

static void patchlistaux(struct fs *fs, int list, int vtarget, int reg, int dtarget)
{
    while (list != NO_JUMP) {
        int next = getjump(fs, list);
        if (patchtestreg(fs, list, reg))
            fixjump(fs, list, vtarget);
        else
            fixjump(fs, list, dtarget);
        list = next;
    }
}

static void k_patchlist(struct fs *fs, int list, int target)
{
    patchlistaux(fs, list, target, NO_REG, target);
}

static void k_patchtohere(struct fs *fs, int list)
{
    int here = k_getlabel(fs);
    P("  patch %d -> %d\n", list, here);
    k_patchlist(fs, list, here);
}

static int k_jump(struct fs *fs)
{
    int pc = k_codesJ(fs, OP_JMP, NO_JUMP);
    P("  jump at %d\n", pc);
    return pc;
}

static void k_jumpto(struct fs *fs, int target)
{
    k_patchlist(fs, k_jump(fs), target);
}

static void k_concat(struct fs *fs, int *l1, int l2)
{
    if (l2 == NO_JUMP)
        return;
    if (*l1 == NO_JUMP) {
        *l1 = l2;
    } else {
        int list = *l1;
        int next;
        while ((next = getjump(fs, list)) != NO_JUMP)
            list = next;
        fixjump(fs, list, l2);
    }
}

static int need_value(struct fs *fs, int list)
{
    for (; list != NO_JUMP; list = getjump(fs, list)) {
        uint32_t ins = fs->p->code[getjumpcontrol(fs, list)];
        if (GET_OP(ins) != OP_TESTSET)
            return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------------------------------
 * Discharging descriptors
 * ---------------------------------------------------------------------------------------- */

static void k_dischargevars(struct fs *fs, struct expdesc *e)
{
    if (e->k == VLOCAL) {
        e->k = VNONRELOC;
    } else if (e->k == VUPVAL) {
        e->info = k_codeABC(fs, OP_GETUPVAL, 0, e->info, 0);
        e->k = VRELOC;
    } else if (e->k == VINDEXUP) {
        e->info = k_codeABC(fs, OP_GETTABUP, 0, e->tab, e->key);
        e->k = VRELOC;
    } else if (e->k == VINDEXED) {
        k_freeregs(fs, e->tab, e->key);
        e->info = k_codeABC(fs, OP_GETTABLE, 0, e->tab, e->key);
        e->k = VRELOC;
    } else if (e->k == VCALL) {
        k_setoneret(fs, e);
    }
}

static void discharge2reg(struct fs *fs, struct expdesc *e, int reg)
{
    k_dischargevars(fs, e);
    switch (e->k) {
    case VNIL:
        k_codeABC(fs, OP_LOADNIL, reg, 0, 0);
        break;
    case VFALSE:
        k_codeABC(fs, OP_LOADFALSE, reg, 0, 0);
        break;
    case VTRUE:
        k_codeABC(fs, OP_LOADTRUE, reg, 0, 0);
        break;
    case VKSTR:
        str2K(fs, e);
        k_codeABx(fs, OP_LOADK, reg, e->info);
        break;
    case VKFLT:
        if (e->nval >= -1e15 && e->nval <= 1e15 && e->nval == (double)(long long)e->nval
            && fitsBx((long long)e->nval))
            k_codeAsBx(fs, OP_LOADF, reg, (int)e->nval);
        else
            k_codeABx(fs, OP_LOADK, reg, k_numk(fs, e->nval));
        break;
    case VKINT:
        if (fitsBx(e->ival))
            k_codeAsBx(fs, OP_LOADI, reg, (int)e->ival);
        else
            k_codeABx(fs, OP_LOADK, reg, k_intk(fs, e->ival));
        break;
    case VRELOC: {
        uint32_t *ins = &fs->p->code[e->info];
        SETARG_A(*ins, reg);
        break;
    }
    case VNONRELOC:
        if (reg != e->info)
            k_codeABC(fs, OP_MOVE, reg, e->info, 0);
        break;
    default:
        /* VJMP: a test has no value yet; exp2reg patches it instead. */
        return;
    }
    P("  discharge %-8s -> R%d\n", kind_name[e->k], reg);
    e->info = reg;
    e->k = VNONRELOC;
}

static void discharge2anyreg(struct fs *fs, struct expdesc *e)
{
    if (e->k != VNONRELOC)
        k_exp2anyreg(fs, e);
}

static int code_loadbool(struct fs *fs, int a, int op)
{
    return k_codeABC(fs, op, a, 0, 0);
}

static int exp2reg(struct fs *fs, struct expdesc *e, int reg)
{
    discharge2reg(fs, e, reg);
    if (e->k == VJMP) {
        P("  VJMP %d joins the true list\n", e->info);
        k_concat(fs, &e->t, e->info);
    }
    if (hasjumps(e)) {
        int final;
        int p_f = NO_JUMP;
        int p_t = NO_JUMP;
        if (need_value(fs, e->t) || need_value(fs, e->f)) {
            int fj = (e->k == VJMP) ? NO_JUMP : k_jump(fs);
            p_f = code_loadbool(fs, reg, OP_LFALSESKIP);
            p_t = code_loadbool(fs, reg, OP_LOADTRUE);
            if (fj != NO_JUMP)
                k_patchtohere(fs, fj);
        }
        final = k_getlabel(fs);
        patchlistaux(fs, e->f, final, reg, p_f);
        patchlistaux(fs, e->t, final, reg, p_t);
        P("  booleans for R%d end at %d\n", reg, final);
    }
    e->f = NO_JUMP;
    e->t = NO_JUMP;
    e->info = reg;
    e->k = VNONRELOC;
    return reg;
}

static void freeexp(struct fs *fs, struct expdesc *e)
{
    if (e->k == VNONRELOC) {
        k_freereg(fs, e->info);
        P("  free R%d\n", e->info);
    }
}

static void freeexps(struct fs *fs, struct expdesc *e1, struct expdesc *e2)
{
    int r1 = (e1->k == VNONRELOC) ? e1->info : -1;
    int r2 = (e2->k == VNONRELOC) ? e2->info : -1;
    k_freeregs(fs, r1, r2);
}

static void k_exp2nextreg(struct fs *fs, struct expdesc *e)
{
    k_dischargevars(fs, e);
    freeexp(fs, e);
    k_reserveregs(fs, 1);
    {
        int reg = fs->freereg - 1;
        P("  exp2nextreg %-8s -> R%d\n", kind_name[e->k], reg);
        exp2reg(fs, e, reg);
    }
}

static int k_exp2anyreg(struct fs *fs, struct expdesc *e)
{
    k_dischargevars(fs, e);
    /* Unlike luaK_exp2anyreg, a value that already has a register but also has jumps is
     * copied to the top of the stack instead of reusing its register; see FIDELITY.md. */
    if (e->k == VNONRELOC && !hasjumps(e))
        return e->info;
    k_exp2nextreg(fs, e);
    return e->info;
}

static void k_setoneret(struct fs *fs, struct expdesc *e)
{
    if (e->k == VCALL) { // GCOVR_EXCL_BR_LINE: only an open call is discharged here
        e->info = GET_A(fs->p->code[e->info]);
        e->k = VNONRELOC;
    }
}

/* luaK_setreturns: make a call produce the given number of results, 0 meaning all of them. */
static void k_setreturns(struct fs *fs, struct expdesc *e, int nresults)
{
    if (e->k == VCALL) // GCOVR_EXCL_BR_LINE: every caller passes an open call
        SETARG_C(fs->p->code[e->info], nresults + 1);
}

/* ------------------------------------------------------------------------------------------
 * The walk from tree to bytecode
 * ---------------------------------------------------------------------------------------- */

static void compile_expr(struct fs *fs, struct expr *e, struct expdesc *out);
static void compile_stmt(struct fs *fs, struct stmt *s);

static int searchvar(struct fs *fs, const char *name)
{
    int i;
    for (i = fs->nactvar - 1; i >= 0; i--) {
        if (strcmp(fs->actvars[i], name) == 0)
            return i;
    }
    return -1;
}

static int searchupvalue(struct fs *fs, const char *name)
{
    int i;
    for (i = 0; i < fs->p->nups; i++) {
        if (strcmp(fs->p->ups[i].name, name) == 0)
            return i;
    }
    return -1;
}

static int newupvalue(struct fs *fs, const char *name, const struct expdesc *v)
{
    struct proto *p = fs->p;
    int idx = p->nups++;
    p->ups[idx].name = name;
    if (v->k == VLOCAL) {
        p->ups[idx].instack = 1;
        p->ups[idx].idx = v->info;
        fs->prev->needclose = 1;
        P("  capture R%d of %s as upvalue %d of %s\n", v->info, fs->prev->p->name, idx, p->name);
    } else {
        p->ups[idx].instack = 0;
        p->ups[idx].idx = v->info;
        P("  inherit upvalue %d of %s as upvalue %d of %s\n", v->info, fs->prev->p->name, idx,
          p->name);
    }
    return idx;
}

/* singlevaraux: locals of this function, then upvalues, then the enclosing function. */
static void singlevaraux(struct fs *fs, const char *name, struct expdesc *var, int base)
{
    int v;
    if (fs == NULL) {
        ed_init(var, VVOID);
        return;
    }
    v = searchvar(fs, name);
    if (v >= 0) {
        ed_init(var, VLOCAL);
        var->info = v;
        if (!base)
            fs->needclose = 1;
        return;
    }
    v = searchupvalue(fs, name);
    if (v < 0) {
        singlevaraux(fs->prev, name, var, 0);
        if (var->k == VLOCAL || var->k == VUPVAL)
            v = newupvalue(fs, name, var);
        else
            return;
    }
    ed_init(var, VUPVAL);
    var->info = v;
}

static void k_indexed(struct fs *fs, struct expdesc *t, struct expdesc *k)
{
    if (k->k == VKSTR)
        str2K(fs, k);
    if (t->k != VUPVAL) { // GCOVR_EXCL_BR_LINE: only _ENV is indexed
        P("  index of a table that is not an upvalue\n"); // GCOVR_EXCL_LINE: only _ENV is indexed
        abort(); // GCOVR_EXCL_LINE
    }
    if (k->k != VK)
        k_exp2anyreg(fs, t);
    if (t->k == VUPVAL) {
        t->tab = t->info;
        t->key = k->info;
        t->k = VINDEXUP;
        P("  global key constant %d through upvalue %d\n", t->key, t->tab);
    } else {
        t->tab = t->info;
        t->key = k_exp2anyreg(fs, k);
        t->k = VINDEXED;
        P("  index table R%d with key R%d\n", t->tab, t->key);
    }
}

static void singlevar(struct fs *fs, const char *name, struct expdesc *var)
{
    singlevaraux(fs, name, var, 1);
    if (var->k == VVOID) {
        struct expdesc key;
        ed_init(&key, VKSTR);
        key.sval = name;
        singlevaraux(fs, "_ENV", var, 1);
        k_indexed(fs, var, &key);
    }
}

static void compile_call(struct fs *fs, struct expr *ce, struct expdesc *out)
{
    struct expdesc f, a;
    struct expr *p;
    int base, nargs = 0, multret = 0, pc;
    compile_expr(fs, ce->a, &f);
    k_exp2nextreg(fs, &f);
    base = f.info;
    for (p = ce->args; p != NULL; p = p->next) {
        if (p->next == NULL && p->kind == X_CALL) {
            compile_expr(fs, p, &a);
            k_setreturns(fs, &a, -1); /* all results */
            multret = 1;
        } else {
            compile_expr(fs, p, &a);
            k_exp2nextreg(fs, &a);
            nargs++;
        }
    }
    pc = k_codeABC(fs, OP_CALL, base, multret ? 0 : nargs + 1, 2);
    P("  call at R%d, %d arguments%s, pc %d\n", base, multret ? nargs + 1 : nargs,
      multret ? " plus all results" : "", pc);
    ed_init(out, VCALL);
    out->info = pc;
    fs->freereg = base + 1;
}

static void compile_function(struct fs *parent, struct func *f, struct expdesc *out)
{
    struct proto *p = proto_new(f->name);
    struct fs cfs;
    int i, kid, pc;
    p->numparams = f->nparams;
    p->is_vararg = f->is_vararg;
    memset(&cfs, 0, sizeof cfs);
    cfs.p = p;
    cfs.prev = parent;
    cfs.nactvar = f->nparams;
    cfs.freereg = f->nparams;
    for (i = 0; i < f->nparams; i++)
        cfs.actvars[i] = f->params[i];
    P("compile %s\n", f->name);
    compile_stmts(&cfs, &f->body);
    k_ret(&cfs, cfs.nactvar, 0);
    k_finish(&cfs);
    kid = parent->p->nkids++;
    parent->p->kids[kid] = p;
    pc = k_codeABx(parent, OP_CLOSURE, 0, kid);
    ed_init(out, VRELOC);
    out->info = pc;
    P("  closure of %s, prototype %d, pc %d\n", f->name, kid, pc);
}

static void compile_expr(struct fs *fs, struct expr *e, struct expdesc *out)
{
    struct expdesc a, b;
    switch (e->kind) { // GCOVR_EXCL_BR_LINE: every expression kind has a case
    case X_INT:
        ed_init(out, VKINT);
        out->ival = e->ival;
        break;
    case X_FLT:
        ed_init(out, VKFLT);
        out->nval = e->nval;
        break;
    case X_STR:
        ed_init(out, VKSTR);
        out->sval = e->sval;
        break;
    case X_NIL:
        ed_init(out, VNIL);
        break;
    case X_TRUE:
        ed_init(out, VTRUE);
        break;
    case X_FALSE:
        ed_init(out, VFALSE);
        break;
    case X_NAME:
        singlevar(fs, e->sval, out);
        P("  name %s -> %s\n", e->sval, kind_name[out->k]);
        break;
    case X_BIN:
        compile_expr(fs, e->a, &a);
        k_infix(fs, e->op, &a);
        compile_expr(fs, e->b, &b);
        k_posfix(fs, e->op, &a, &b);
        *out = a;
        break;
    case X_UNM:
        compile_expr(fs, e->a, &a);
        k_prefix_minus(fs, &a);
        *out = a;
        break;
    case X_INDEX:
        compile_expr(fs, e->a, &a);
        compile_expr(fs, e->b, &b);
        k_indexed(fs, &a, &b);
        *out = a;
        break;
    case X_CALL:
        compile_call(fs, e, out);
        break;
    }
}

static void compile_target(struct fs *fs, struct expr *e, struct expdesc *out)
{
    if (e->kind == X_NAME) {
        singlevar(fs, e->sval, out);
    } else {
        compile_expr(fs, e, out);
    }
}

static void compile_stmts(struct fs *fs, struct block *b)
{
    struct stmt *s;
    for (s = b->head; s != NULL; s = s->next)
        compile_stmt(fs, s);
}

static void compile_block(struct fs *fs, struct block *b)
{
    int nact = fs->nactvar;
    compile_stmts(fs, b);
    fs->nactvar = nact;
    fs->freereg = nact;
}

static void compile_stmt(struct fs *fs, struct stmt *s)
{
    struct expdesc ex, var;
    struct expr *p;
    int i, nv, base, prep, endfor;
    switch (s->kind) { // GCOVR_EXCL_BR_LINE: every statement kind has a case
    case S_LOCAL:
        nv = 0;
        p = s->exprs;
        if (p != NULL && p->kind == X_CALL && s->nnames > 1) {
            /* A call alone fills every name, as adjust_assign does. */
            compile_expr(fs, p, &ex);
            k_setreturns(fs, &ex, s->nnames);
            k_reserveregs(fs, s->nnames);
            nv = s->nnames;
        } else if (p != NULL) {
            compile_expr(fs, p, &ex);
            k_exp2nextreg(fs, &ex);
            nv = 1;
        }
        if (s->nnames > nv) {
            k_nil(fs, fs->freereg, s->nnames - nv);
            k_reserveregs(fs, s->nnames - nv);
        }
        for (i = 0; i < s->nnames; i++)
            fs->actvars[fs->nactvar++] = s->names[i];
        fs->freereg = fs->nactvar;
        P("local now at %d registers\n", fs->nactvar);
        break;
    case S_LOCALFUNC:
        base = fs->freereg;
        fs->actvars[fs->nactvar++] = s->name;
        fs->freereg = fs->nactvar;
        compile_function(fs, s->fn, &ex);
        ed_init(&var, VLOCAL);
        var.info = base;
        k_storevar(fs, &var, &ex);
        fs->freereg = fs->nactvar;
        break;
    case S_ASSIGN:
        compile_target(fs, s->target, &var);
        compile_expr(fs, s->value, &ex);
        k_storevar(fs, &var, &ex);
        fs->freereg = fs->nactvar;
        break;
    case S_CALL:
        compile_expr(fs, s->exprs, &ex);
        SETARG_C(fs->p->code[ex.info], 1);
        P("  call statement keeps no results\n");
        fs->freereg = fs->nactvar;
        break;
    case S_IF: {
        int jf, esc;
        compile_expr(fs, s->cond, &ex);
        k_goiftrue(fs, &ex);
        jf = ex.f;
        compile_block(fs, s->thenb);
        if (s->elseb != NULL) {
            esc = k_jump(fs);
            k_patchtohere(fs, jf);
            compile_block(fs, s->elseb);
            k_patchtohere(fs, esc);
        } else {
            k_patchtohere(fs, jf);
        }
        break;
    }
    case S_WHILE: {
        int whileinit, condexit;
        whileinit = k_getlabel(fs);
        compile_expr(fs, s->cond, &ex);
        k_goiftrue(fs, &ex);
        condexit = ex.f;
        compile_block(fs, s->body);
        k_jumpto(fs, whileinit);
        k_patchtohere(fs, condexit);
        break;
    }
    case S_FORNUM:
        base = fs->freereg;
        compile_expr(fs, s->init, &ex);
        k_exp2nextreg(fs, &ex);
        compile_expr(fs, s->limit, &ex);
        k_exp2nextreg(fs, &ex);
        if (s->step != NULL) {
            compile_expr(fs, s->step, &ex);
            k_exp2nextreg(fs, &ex);
        } else {
            k_codeAsBx(fs, OP_LOADI, fs->freereg, 1);
            k_reserveregs(fs, 1);
        }
        fs->actvars[base] = "(for state)";
        fs->actvars[base + 1] = "(for state)";
        fs->actvars[base + 2] = "(for state)";
        fs->nactvar = base + 3;
        prep = k_codeABx(fs, OP_FORPREP, base, 0);
        fs->actvars[base + 3] = s->name;
        fs->nactvar = base + 4;
        k_reserveregs(fs, 1);
        compile_block(fs, s->body);
        fs->nactvar = base + 3;
        fs->freereg = base + 3;
        fixforjump(fs, prep, k_getlabel(fs), 0);
        endfor = k_codeABx(fs, OP_FORLOOP, base, 0);
        fixforjump(fs, endfor, prep + 1, 1);
        fs->nactvar = base;
        fs->freereg = base;
        P("for %s at R%d, prep %d, loop %d\n", s->name, base, prep, endfor);
        break;
    case S_RETURN:
        if (s->exprs == NULL) {
            k_ret(fs, fs->nactvar, 0);
        } else if (s->exprs->next == NULL && s->exprs->kind == X_CALL) {
            /* A trailing call returns all of its values, so the RETURN has no count. */
            int first = fs->nactvar;
            compile_expr(fs, s->exprs, &ex);
            k_setreturns(fs, &ex, -1);
            k_ret(fs, first, -1);
        } else if (s->exprs->next == NULL) {
            int first;
            compile_expr(fs, s->exprs, &ex);
            first = k_exp2anyreg(fs, &ex);
            k_ret(fs, first, 1);
        } else {
            nv = 0;
            base = fs->nactvar;
            for (p = s->exprs; p != NULL; p = p->next) {
                compile_expr(fs, p, &ex);
                if (p->next == NULL && ex.k == VCALL) {
                    k_setreturns(fs, &ex, -1); /* all results */
                    nv = -1;
                } else {
                    k_exp2nextreg(fs, &ex);
                    nv++;
                }
            }
            k_ret(fs, base, nv);
        }
        fs->freereg = fs->nactvar;
        break;
    }
}

static struct proto *compile_main(struct func *mainfn)
{
    struct proto *p = proto_new(mainfn->name);
    struct fs fs;
    memset(&fs, 0, sizeof fs);
    p->is_vararg = 1;
    p->ups[0].name = "_ENV";
    p->ups[0].instack = 1;
    p->ups[0].idx = 0;
    p->nups = 1;
    fs.p = p;
    fs.prev = NULL;
    k_codeABC(&fs, OP_VARARGPREP, 0, 0, 0);
    compile_stmts(&fs, &mainfn->body);
    k_ret(&fs, fs.nactvar, 0);
    k_finish(&fs);
    return p;
}

/* ------------------------------------------------------------------------------------------
 * Conditions, jumps and arithmetic
 *
 * The jump lists are the ones from lcode.c: every list node is the pc of a jump, and the
 * instruction before it (its control) may be a comparison or a TESTSET, which is how a value
 * can still be materialised from a condition after the list has been patched.
 * ---------------------------------------------------------------------------------------- */

enum { TM_ADD = 6, TM_SUB = 7, TM_MUL = 8 };

static int is_arith(enum binop op)
{
    return op == B_ADD || op == B_SUB || op == B_MUL;
}

static int arith_opcode(enum binop op)
{
    if (op == B_ADD)
        return OP_ADD;
    if (op == B_SUB)
        return OP_SUB;
    return OP_MUL;
}

static int arith_tm(enum binop op)
{
    if (op == B_ADD)
        return TM_ADD;
    if (op == B_SUB)
        return TM_SUB;
    return TM_MUL;
}

/* The number kind of a descriptor: no numeral, integer or float. */
enum numkind { NUM_NONE, NUM_INT, NUM_FLT };

static enum numkind numeral(const struct expdesc *e, long long *iv, double *nv)
{
    if (e->k == VKINT) {
        *iv = e->ival;
        return NUM_INT;
    }
    if (e->k == VKFLT) {
        *nv = e->nval;
        return NUM_FLT;
    }
    return NUM_NONE;
}

static int tonumeral(const struct expdesc *e)
{
    long long iv;
    double nv;
    return numeral(e, &iv, &nv) != NUM_NONE;
}

/* Fold a binary operation on two numerals, as constfolding does. Returns 0 if the operands
 * are not both numerals, if the integer operation overflows, or if a float result is zero
 * (which would lose the sign of -0.0). */
static int constfold(enum binop op, struct expdesc *e1, const struct expdesc *e2)
{
    long long i1 = 0, i2 = 0, r;
    double n1 = 0.0, n2 = 0.0, d;
    enum numkind k1 = numeral(e1, &i1, &n1);
    enum numkind k2 = numeral(e2, &i2, &n2);
    if (k1 == NUM_NONE || k2 == NUM_NONE)
        return 0;
    if (k1 == NUM_INT && k2 == NUM_INT) {
        int overflow;
        if (op == B_ADD)
            overflow = __builtin_add_overflow(i1, i2, &r);
        else if (op == B_SUB)
            overflow = __builtin_sub_overflow(i1, i2, &r);
        else
            overflow = __builtin_mul_overflow(i1, i2, &r);
        if (overflow)
            return 0;
        e1->k = VKINT;
        e1->ival = r;
        P("  fold %s %lld %lld -> %lld\n", binop_name[op], i1, i2, r);
        return 1;
    }
    n1 = (k1 == NUM_INT) ? (double)i1 : n1;
    n2 = (k2 == NUM_INT) ? (double)i2 : n2;
    if (op == B_ADD)
        d = n1 + n2;
    else if (op == B_SUB)
        d = n1 - n2;
    else
        d = n1 * n2;
    if (d == 0.0) {
        P("  no fold %s %g %g: zero result\n", binop_name[op], n1, n2);
        return 0;
    }
    e1->k = VKFLT;
    e1->nval = d;
    P("  fold %s %g %g -> %g\n", binop_name[op], n1, n2, d);
    return 1;
}

static int constfold_unm(struct expdesc *e)
{
    if (e->k == VKINT) {
        e->ival = (long long)(0ULL - (unsigned long long)e->ival);
        P("  fold unm -> %lld\n", e->ival);
        return 1;
    }
    if (e->k == VKFLT) {
        e->nval = -e->nval;
        P("  fold unm -> %g\n", e->nval);
        return 1;
    }
    return 0;
}

static int isSCnumber(const struct expdesc *e, int *pi)
{
    if (e->k != VKINT)
        return 0;
    if (!fitsC(e->ival))
        return 0;
    *pi = int2sC(e->ival);
    return 1;
}

static int condjump(struct fs *fs, int op, int a, int b, int k)
{
    k_codeABCk(fs, op, a, b, 0, k);
    return k_jump(fs);
}

static int jumponcond(struct fs *fs, struct expdesc *e, int cond)
{
    discharge2anyreg(fs, e);
    freeexp(fs, e);
    return condjump(fs, OP_TESTSET, NO_REG, e->info, cond);
}

static void negatecondition(struct fs *fs, struct expdesc *e)
{
    uint32_t *ins = &fs->p->code[getjumpcontrol(fs, e->info)];
    SETARG_K(*ins, GET_K(*ins) ^ 1);
}

static void k_goiftrue(struct fs *fs, struct expdesc *e)
{
    int pc;
    k_dischargevars(fs, e);
    if (e->k == VJMP) {
        negatecondition(fs, e);
        pc = e->info;
        P("  goiftrue: negate jump %d\n", pc);
    } else if (e->k == VKFLT || e->k == VKINT || e->k == VKSTR || e->k == VTRUE) {
        pc = NO_JUMP;
        P("  goiftrue: always true, no jump\n");
    } else {
        pc = jumponcond(fs, e, 0);
        P("  goiftrue: jump when false at %d\n", pc);
    }
    k_concat(fs, &e->f, pc);
    k_patchtohere(fs, e->t);
    e->t = NO_JUMP;
}

static void k_goiffalse(struct fs *fs, struct expdesc *e)
{
    int pc;
    k_dischargevars(fs, e);
    if (e->k == VJMP) {
        pc = e->info;
        P("  goiffalse: keep jump %d\n", pc);
    } else if (e->k == VNIL || e->k == VFALSE) {
        pc = NO_JUMP;
        P("  goiffalse: always false, no jump\n");
    } else {
        pc = jumponcond(fs, e, 1);
        P("  goiffalse: jump when true at %d\n", pc);
    }
    k_concat(fs, &e->t, pc);
    k_patchtohere(fs, e->f);
    e->f = NO_JUMP;
}

/* Finish a binary arithmetic instruction: 'e1' goes to a register, the operation writes an
 * as yet unknown register (VRELOC), and the metamethod instruction follows it. */
static void finishbinexpval(struct fs *fs, int op, struct expdesc *e1, struct expdesc *e2, int v2,
                            int mmop, int tm)
{
    int v1 = k_exp2anyreg(fs, e1);
    int pc = k_codeABCk(fs, op, 0, v1, v2, 0);
    freeexps(fs, e1, e2);
    e1->info = pc;
    e1->k = VRELOC;
    P("  %-8s R%d R%d into a new register, pc %d\n", op_names[op], v1, v2, pc);
    k_codeABCk(fs, mmop, v1, v2, tm, 0);
}

static void codebinexpval(struct fs *fs, enum binop op, struct expdesc *e1, struct expdesc *e2)
{
    int v2 = k_exp2anyreg(fs, e2);
    finishbinexpval(fs, arith_opcode(op), e1, e2, v2, OP_MMBIN, arith_tm(op));
}

static void codebini(struct fs *fs, struct expdesc *e1, struct expdesc *e2)
{
    int v2 = int2sC((int)e2->ival);
    finishbinexpval(fs, OP_ADDI, e1, e2, v2, OP_MMBINI, TM_ADD);
}

static void codearith(struct fs *fs, enum binop op, struct expdesc *e1, struct expdesc *e2)
{
    codebinexpval(fs, op, e1, e2);
}

static void codecommutative(struct fs *fs, enum binop op, struct expdesc *e1, struct expdesc *e2)
{
    if (op == B_ADD && isSCint(e2))
        codebini(fs, e1, e2);
    else
        codearith(fs, op, e1, e2);
}

/* SUB with a small integer on the right becomes ADDI with its negation. */
static int finishbinexpneg(struct fs *fs, struct expdesc *e1, struct expdesc *e2)
{
    long long i2;
    int v2;
    if (e2->k != VKINT)
        return 0;
    i2 = e2->ival;
    if (!(fitsC(i2) && fitsC(-i2)))
        return 0;
    v2 = (int)i2;
    finishbinexpval(fs, OP_ADDI, e1, e2, int2sC(-v2), OP_MMBINI, TM_SUB);
    SETARG_B(fs->p->code[fs->p->ncode - 1], int2sC(v2));
    return 1;
}

static void codeorder(struct fs *fs, struct expdesc *e1, struct expdesc *e2)
{
    int r1, r2, im, op;
    if (isSCnumber(e2, &im)) {
        r1 = k_exp2anyreg(fs, e1);
        r2 = im;
        op = OP_LTI;
    } else if (isSCnumber(e1, &im)) {
        r1 = k_exp2anyreg(fs, e2);
        r2 = im;
        op = OP_GTI;
    } else {
        r1 = k_exp2anyreg(fs, e1);
        r2 = k_exp2anyreg(fs, e2);
        op = OP_LT;
    }
    freeexps(fs, e1, e2);
    e1->info = condjump(fs, op, r1, r2, 1);
    e1->k = VJMP;
    P("  %-8s R%d %d then jump %d\n", op_names[op], r1, r2, e1->info);
}

static void k_infix(struct fs *fs, enum binop op, struct expdesc *v)
{
    k_dischargevars(fs, v);
    if (op == B_AND) {
        P("  infix and\n");
        k_goiftrue(fs, v);
    } else if (op == B_OR) {
        P("  infix or\n");
        k_goiffalse(fs, v);
    } else if (is_arith(op)) {
        if (!tonumeral(v))
            k_exp2anyreg(fs, v);
    } else {
        if (!isSCnumber(v, &(int){0}))
            k_exp2anyreg(fs, v);
    }
}

static void k_posfix(struct fs *fs, enum binop op, struct expdesc *e1, struct expdesc *e2)
{
    k_dischargevars(fs, e2);
    P("  posfix %s\n", binop_name[op]);
    if (is_arith(op) && constfold(op, e1, e2))
        return;
    if (op == B_AND) {
        k_concat(fs, &e2->f, e1->f);
        *e1 = *e2;
    } else if (op == B_OR) {
        k_concat(fs, &e2->t, e1->t);
        *e1 = *e2;
    } else if (op == B_ADD || op == B_MUL) {
        codecommutative(fs, op, e1, e2);
    } else if (op == B_SUB) {
        if (!finishbinexpneg(fs, e1, e2))
            codearith(fs, B_SUB, e1, e2);
    } else if (op == B_GT) {
        swapexps(e1, e2);
        codeorder(fs, e1, e2);
    } else {
        codeorder(fs, e1, e2);
    }
}

static void k_prefix_minus(struct fs *fs, struct expdesc *e)
{
    int r;
    k_dischargevars(fs, e);
    if (constfold_unm(e))
        return;
    r = k_exp2anyreg(fs, e);
    freeexp(fs, e);
    e->info = k_codeABC(fs, OP_UNM, 0, r, 0);
    e->k = VRELOC;
    P("  unm R%d into a new register, pc %d\n", r, e->info);
}

static void k_nil(struct fs *fs, int from, int n)
{
    k_codeABC(fs, OP_LOADNIL, from, n - 1, 0);
}

static void k_storevar(struct fs *fs, struct expdesc *var, struct expdesc *ex)
{
    if (var->k == VLOCAL) {
        freeexp(fs, ex);
        exp2reg(fs, ex, var->info);
        return;
    }
    if (var->k == VINDEXUP) {
        codeABRK(fs, OP_SETTABUP, var->tab, var->key, ex);
        P("  store upvalue table %d key %d\n", var->tab, var->key);
    } else if (var->k == VINDEXED) { // GCOVR_EXCL_BR_LINE: every store is one of the three kinds
        codeABRK(fs, OP_SETTABLE, var->tab, var->key, ex);
        P("  store table R%d key R%d\n", var->tab, var->key);
    } else {
        P("  bad store\n"); // GCOVR_EXCL_LINE: the builders only produce the three kinds above
        abort(); // GCOVR_EXCL_LINE
    }
    freeexp(fs, ex);
}

static void k_ret(struct fs *fs, int first, int nret)
{
    int op;
    if (nret == 0)
        op = OP_RETURN0;
    else if (nret == 1)
        op = OP_RETURN1;
    else
        op = OP_RETURN;
    k_codeABC(fs, op, first, nret + 1, 0);
}

/* luaK_finish: a return that has to close upvalues or adjust varargs becomes a full RETURN. */
static void k_finish(struct fs *fs)
{
    struct proto *p = fs->p;
    int i;
    for (i = 0; i < p->ncode; i++) {
        uint32_t *ins = &p->code[i];
        int op = GET_OP(*ins);
        if (op != OP_RETURN0 && op != OP_RETURN1 && op != OP_RETURN)
            continue;
        if (fs->needclose || p->is_vararg) {
            if (op != OP_RETURN)
                SET_OPCODE(*ins, OP_RETURN);
            if (fs->needclose)
                SETARG_K(*ins, 1);
            if (p->is_vararg)
                SETARG_C(*ins, p->numparams + 1);
        }
    }
}
/* ------------------------------------------------------------------------------------------
 * stage_code: a luac-style listing of every prototype
 * ---------------------------------------------------------------------------------------- */

static const char *const tm_names[] = {
    [TM_ADD] = "__add",
    [TM_SUB] = "__sub",
    [TM_MUL] = "__mul",
};

static void constant_text(const struct kentry *k, char *buf, size_t size)
{
    if (k->kind == K_INT) {
        snprintf(buf, size, "%lld", k->ival);
    } else if (k->kind == K_FLT) {
        if (k->nval > -1e15 && k->nval < 1e15 && k->nval == (double)(long long)k->nval)
            snprintf(buf, size, "%.1f", k->nval);
        else
            snprintf(buf, size, "%.14g", k->nval);
    } else {
        snprintf(buf, size, "\"%s\"", k->sval);
    }
}

static void format_ins(char *buf, size_t size, const struct proto *p, int pc)
{
    const uint32_t i = p->code[pc];
    const int a = GET_A(i);
    const int b = GET_B(i);
    const int c = GET_C(i);
    const char *const name = op_names[GET_OP(i)];
    char kbuf[64];

    switch (GET_OP(i)) { // GCOVR_EXCL_BR_LINE: every emitted opcode has a case, see the default
    case OP_MOVE:
        snprintf(buf, size, "%-10s %d %d", name, a, b);
        break;
    case OP_LOADI:
    case OP_LOADF:
        snprintf(buf, size, "%-10s %d %d", name, a, GET_SBX(i));
        break;
    case OP_LOADK:
        constant_text(&p->k[GET_BX(i)], kbuf, sizeof kbuf);
        snprintf(buf, size, "%-10s %d %d ; %s", name, a, GET_BX(i), kbuf);
        break;
    case OP_LOADFALSE:
    case OP_LFALSESKIP:
    case OP_LOADTRUE:
        snprintf(buf, size, "%-10s %d", name, a);
        break;
    case OP_LOADNIL:
        snprintf(buf, size, "%-10s %d %d", name, a, b);
        break;
    case OP_GETUPVAL:
        snprintf(buf, size, "%-10s %d %d ; %s", name, a, b, p->ups[b].name);
        break;
    case OP_GETTABUP:
        constant_text(&p->k[c], kbuf, sizeof kbuf);
        snprintf(buf, size, "%-10s %d %d %d ; %s %s", name, a, b, c, p->ups[b].name, kbuf);
        break;
    case OP_GETTABLE:
        snprintf(buf, size, "%-10s %d %d %d", name, a, b, c);
        break;
    case OP_SETTABUP:
        constant_text(&p->k[b], kbuf, sizeof kbuf);
        snprintf(buf, size, "%-10s %d %d %d%s ; %s %s", name, a, b, c, GET_K(i) ? "k" : "",
                 p->ups[a].name, kbuf);
        break;
    case OP_SETTABLE:
        snprintf(buf, size, "%-10s %d %d %d%s", name, a, b, c, GET_K(i) ? "k" : "");
        break;
    case OP_ADDI:
        snprintf(buf, size, "%-10s %d %d %d", name, a, b, GET_SC(i));
        break;
    case OP_ADD:
    case OP_SUB:
    case OP_MUL:
        snprintf(buf, size, "%-10s %d %d %d", name, a, b, c);
        break;
    case OP_MMBIN:
        snprintf(buf, size, "%-10s %d %d %d ; %s", name, a, b, c, tm_names[c]);
        break;
    case OP_MMBINI:
        snprintf(buf, size, "%-10s %d %d %d %d ; %s", name, a, GET_SB(i), c, GET_K(i),
                 tm_names[c]);
        break;
    case OP_UNM:
        snprintf(buf, size, "%-10s %d %d", name, a, b);
        break;
    case OP_JMP:
        snprintf(buf, size, "%-10s %d ; to %d", name, GET_SJ(i), pc + 2 + GET_SJ(i));
        break;
    case OP_LT:
        snprintf(buf, size, "%-10s %d %d %d", name, a, b, GET_K(i));
        break;
    case OP_LTI:
    case OP_GTI:
        snprintf(buf, size, "%-10s %d %d %d", name, a, GET_SB(i), GET_K(i));
        break;
    case OP_TEST:
        snprintf(buf, size, "%-10s %d %d", name, a, GET_K(i));
        break;
    case OP_TESTSET:
        snprintf(buf, size, "%-10s %d %d %d", name, a, b, GET_K(i));
        break;
    case OP_CALL:
        snprintf(buf, size, "%-10s %d %d %d", name, a, b, c);
        break;
    case OP_RETURN:
        snprintf(buf, size, "%-10s %d %d %d%s", name, a, b, c, GET_K(i) ? "k" : "");
        break;
    case OP_RETURN0:
        snprintf(buf, size, "%-10s", name);
        break;
    case OP_RETURN1:
        snprintf(buf, size, "%-10s %d", name, a);
        break;
    case OP_FORPREP:
        snprintf(buf, size, "%-10s %d %d ; exit to %d", name, a, GET_BX(i), pc + GET_BX(i) + 3);
        break;
    case OP_FORLOOP:
        snprintf(buf, size, "%-10s %d %d ; to %d", name, a, GET_BX(i), pc + 2 - GET_BX(i));
        break;
    case OP_CLOSURE:
        snprintf(buf, size, "%-10s %d %d ; prototype %s", name, a, GET_BX(i),
                 p->kids[GET_BX(i)]->name);
        break;
    case OP_VARARGPREP:
        snprintf(buf, size, "%-10s %d", name, a);
        break;
    // GCOVR_EXCL_START: the compiler emits no other opcode
    default:
        snprintf(buf, size, "opcode %d", GET_OP(i));
        break;
        // GCOVR_EXCL_STOP
    }
}

static void list_proto(const struct proto *p, int depth)
{
    int pc, i;
    fprintf(stderr, "%*sfunction <%s>: %d instructions, %d registers, %d constants, %d upvalues\n",
            depth * 2, "", p->name, p->ncode, p->maxstack, p->nk, p->nups);
    for (pc = 0; pc < p->ncode; pc++) {
        char text[96];
        format_ins(text, sizeof text, p, pc);
        fprintf(stderr, "%*s%3d  0x%08x  %s\n", depth * 2, "", pc + 1, (unsigned)p->code[pc],
                text);
    }
    for (i = 0; i < p->nk; i++) {
        char text[96];
        constant_text(&p->k[i], text, sizeof text);
        fprintf(stderr, "%*s  K%d = %s\n", depth * 2, "", i, text);
    }
    for (i = 0; i < p->nups; i++) {
        fprintf(stderr, "%*s  upvalue %d: %s (%s %d)\n", depth * 2, "", i, p->ups[i].name,
                p->ups[i].instack ? "instack" : "upvalue", p->ups[i].idx);
    }
    for (i = 0; i < p->nkids; i++)
        list_proto(p->kids[i], depth + 1);
}

static void write_code_bin(const struct proto *p, const char *path)
{
    FILE *f = fopen(path, "wb");
    int pc;
    if (f == NULL) { // GCOVR_EXCL_BR_LINE: the check gives a path in a writable directory
        fprintf(stderr, "luac: cannot write %s\n", path); // GCOVR_EXCL_LINE: the check gives a path in a writable directory
        exit(1); // GCOVR_EXCL_LINE
    }
    for (pc = 0; pc < p->ncode; pc++) {
        uint32_t w = p->code[pc];
        unsigned char bytes[4];
        bytes[0] = (unsigned char)(w & 0xff);
        bytes[1] = (unsigned char)((w >> 8) & 0xff);
        bytes[2] = (unsigned char)((w >> 16) & 0xff);
        bytes[3] = (unsigned char)((w >> 24) & 0xff);
        fwrite(bytes, 1, sizeof bytes, f);
    }
    fclose(f);
}

/* ------------------------------------------------------------------------------------------
 * stage_run: a small VM for the emitted words
 * ---------------------------------------------------------------------------------------- */

#define STACK_SIZE 256
#define MAX_CLOSURES 16
#define MAX_UPVALS 32
#define MAX_GLOBALS 16

enum vtag { T_NIL, T_FALSE, T_TRUE, T_INT, T_FLT, T_STR, T_CFUNC, T_TABLE, T_CLOSURE };

struct table;
struct closure;

struct value {
    enum vtag tag;
    long long i;
    double n;
    const char *s;
    struct table *t;
    struct closure *cl;
};

struct entry {
    const char *key;
    struct value v;
};

struct table {
    int n;
    struct entry e[MAX_GLOBALS];
};

struct upval {
    struct value *v;
    struct value closed;
    int slot;
};

struct closure {
    const struct proto *p;
    struct upval *ups[MAXUP];
};

static struct value g_stack[STACK_SIZE];
static struct value *g_top;
static struct table g_globals;
static struct closure g_closures[MAX_CLOSURES];
static int g_nclosures;
static struct upval g_upvals[MAX_UPVALS];
static int g_nupvals;

static struct value mk_nil(void)
{
    struct value v;
    memset(&v, 0, sizeof v);
    v.tag = T_NIL;
    return v;
}

static struct value mk_int(long long i)
{
    struct value v = mk_nil();
    v.tag = T_INT;
    v.i = i;
    return v;
}

static struct value mk_flt(double n)
{
    struct value v = mk_nil();
    v.tag = T_FLT;
    v.n = n;
    return v;
}

static struct value mk_bool(int b)
{
    struct value v = mk_nil();
    v.tag = b ? T_TRUE : T_FALSE;
    return v;
}

static struct value const_value(const struct proto *p, int idx)
{
    const struct kentry *k = &p->k[idx];
    struct value v = mk_nil();
    if (k->kind == K_INT) {
        v.tag = T_INT;
        v.i = k->ival;
    } else if (k->kind == K_FLT) {
        v.tag = T_FLT;
        v.n = k->nval;
    } else {
        v.tag = T_STR;
        v.s = k->sval;
    }
    return v;
}

static void print_float(double n)
{
    char buf[64];
    snprintf(buf, sizeof buf, "%.14g", n);
    if (strpbrk(buf, ".eEn") == NULL)
        printf("%s.0", buf); /* Lua adds .0 so a float does not look like an integer */
    else
        fputs(buf, stdout);
}

static void print_value(const struct value *v)
{
    switch (v->tag) { // GCOVR_EXCL_BR_LINE: only the value kinds the examples print have cases
    case T_NIL:
        fputs("nil", stdout);
        break;
    case T_FALSE:
        fputs("false", stdout);
        break;
    case T_TRUE:
        fputs("true", stdout);
        break;
    case T_INT:
        printf("%lld", v->i);
        break;
    case T_FLT:
        print_float(v->n);
        break;
    case T_STR:
        fputs(v->s, stdout);
        break;
    // GCOVR_EXCL_START: tables and closures are never printed by the examples
    default:
        fputs("?", stdout);
        break;
        // GCOVR_EXCL_STOP
    }
}

static int l_print(const struct value *args, int nargs)
{
    int i;
    for (i = 0; i < nargs; i++) {
        if (i > 0)
            putchar('\t');
        print_value(&args[i]);
    }
    putchar('\n');
    return 0;
}

static int is_false(const struct value *v)
{
    if (v->tag == T_NIL)
        return 1;
    return v->tag == T_FALSE;
}

static double as_float(const struct value *v)
{
    return v->tag == T_INT ? (double)v->i : v->n;
}

static struct value *table_get(struct table *t, const char *key)
{
    int i;
    for (i = 0; i < t->n; i++) {
        if (strcmp(t->e[i].key, key) == 0)
            return &t->e[i].v;
    }
    return NULL;
}

static void table_set(struct table *t, const char *key, const struct value *v)
{
    struct value *slot = table_get(t, key);
    if (slot == NULL) {
        slot = &t->e[t->n++].v;
        t->e[t->n - 1].key = key;
    }
    *slot = *v;
}

/* Both operands are integers unless one is a float; integers wrap around. */
static void arith(struct value *res, int op, const struct value *x, const struct value *y)
{
    if (x->tag == T_INT && y->tag == T_INT) {
        unsigned long long a = (unsigned long long)x->i;
        unsigned long long b = (unsigned long long)y->i;
        long long r;
        if (op == OP_ADD)
            r = (long long)(a + b);
        else if (op == OP_SUB)
            r = (long long)(a - b);
        else
            r = (long long)(a * b);
        *res = mk_int(r);
    } else {
        double a = as_float(x);
        double b = as_float(y);
        double r;
        if (op == OP_ADD)
            r = a + b;
        else if (op == OP_SUB)
            r = a - b;
        else
            r = a * b;
        *res = mk_flt(r);
    }
}

static int less_than(const struct value *x, const struct value *y)
{
    if (x->tag == T_INT && y->tag == T_INT)
        return x->i < y->i;
    return as_float(x) < as_float(y);
}

static void close_upvals(int level)
{
    int i;
    for (i = 0; i < g_nupvals; i++) {
        struct upval *uv = &g_upvals[i];
        if (uv->slot >= level) {
            uv->closed = *uv->v;
            uv->v = &uv->closed;
            uv->slot = -1;
        }
    }
}

static struct upval *open_upval(struct value *slot)
{
    int i;
    struct upval *uv;
    for (i = 0; i < g_nupvals; i++) {
        if (g_upvals[i].slot == (int)(slot - g_stack))
            return &g_upvals[i];
    }
    uv = &g_upvals[g_nupvals++];
    uv->v = slot;
    uv->slot = (int)(slot - g_stack);
    return uv;
}

static struct closure *push_closure(const struct proto *p, struct value *base,
                                    struct closure *parent)
{
    struct closure *cl = &g_closures[g_nclosures++];
    int i;
    cl->p = p;
    for (i = 0; i < p->nups; i++) {
        if (p->ups[i].instack)
            cl->ups[i] = open_upval(base + p->ups[i].idx);
        else
            cl->ups[i] = parent->ups[p->ups[i].idx];
    }
    return cl;
}

static void poscall(struct value *fn, struct value *first, int n, int wanted)
{
    int i;
    if (wanted < 0)
        wanted = n;
    for (i = 0; i < wanted; i++)
        fn[i] = (i < n) ? first[i] : mk_nil();
    g_top = fn + wanted;
}

static int execute(struct closure *cl, struct value *base, int wanted, int depth);

static int call(struct closure *cl, struct value *base, int a, int b, int c, int depth)
{
    struct value *fn = base + a;
    (void)cl;
    int nargs = (b == 0) ? (int)(g_top - (fn + 1)) : b - 1;
    int nres;
    if (fn->tag == T_CFUNC) {
        nres = l_print(fn + 1, nargs);
        poscall(fn, fn + 1, nres, c - 1);
        return 0;
    }
    execute(fn->cl, fn + 1, c - 1, depth + 1);
    return 0;
}

static int execute(struct closure *cl, struct value *base, int wanted, int depth)
{
    const struct proto *p = cl->p;
    int pc = 0;
    for (;;) {
        uint32_t ins = p->code[pc];
        const int a = GET_A(ins);
        const int b = GET_B(ins);
        const int c = GET_C(ins);
        struct value *ra = base + a;
        char text[96];

        format_ins(text, sizeof text, p, pc);
        fprintf(stderr, "%*s%s:%d  %s\n", depth * 2, "", p->name, pc + 1, text);
        pc++;

        switch (GET_OP(ins)) { // GCOVR_EXCL_BR_LINE: every emitted opcode has a case, see default
        case OP_MOVE:
            *ra = base[b];
            break;
        case OP_LOADI:
            *ra = mk_int(GET_SBX(ins));
            break;
        case OP_LOADF:
            *ra = mk_flt(GET_SBX(ins));
            break;
        case OP_LOADK:
            *ra = const_value(p, GET_BX(ins));
            break;
        case OP_LOADFALSE:
            *ra = mk_bool(0);
            break;
        case OP_LFALSESKIP:
            *ra = mk_bool(0);
            pc++;
            break;
        case OP_LOADTRUE:
            *ra = mk_bool(1);
            break;
        case OP_LOADNIL:
            for (int i = 0; i <= b; i++)
                base[a + i] = mk_nil();
            break;
        case OP_GETUPVAL:
            *ra = *cl->ups[b]->v;
            break;
        case OP_GETTABUP: {
            struct value *tv = cl->ups[b]->v;
            struct value *found = table_get(tv->t, p->k[c].sval);
            *ra = (found != NULL) ? *found : mk_nil();
            break;
        }
        case OP_GETTABLE: {
            struct value *found = table_get(base[b].t, base[c].s);
            *ra = (found != NULL) ? *found : mk_nil();
            break;
        }
        case OP_SETTABUP: {
            struct value val = GET_K(ins) ? const_value(p, c) : base[c];
            table_set(cl->ups[a]->v->t, p->k[b].sval, &val);
            break;
        }
        case OP_SETTABLE: {
            struct value val = GET_K(ins) ? const_value(p, c) : base[c];
            table_set(base[a].t, base[b].s, &val);
            break;
        }
        case OP_ADDI:
            arith(ra, OP_ADD, &base[b], &(struct value){.tag = T_INT, .i = GET_SC(ins)});
            pc++;
            break;
        case OP_ADD:
        case OP_SUB:
        case OP_MUL:
            arith(ra, GET_OP(ins), &base[b], &base[c]);
            pc++;
            break;
        case OP_UNM:
            if (base[b].tag == T_INT)
                *ra = mk_int((long long)(0ULL - (unsigned long long)base[b].i));
            else
                *ra = mk_flt(-base[b].n);
            break;
        case OP_JMP:
            pc += GET_SJ(ins);
            break;
        case OP_LT:
            if (less_than(ra, &base[b]) != GET_K(ins))
                pc++;
            else
                pc += GET_SJ(p->code[pc]) + 1;
            break;
        case OP_LTI:
            if (less_than(ra, &(struct value){.tag = T_INT, .i = GET_SB(ins)}) != GET_K(ins))
                pc++;
            else
                pc += GET_SJ(p->code[pc]) + 1;
            break;
        case OP_GTI:
            if (less_than(&(struct value){.tag = T_INT, .i = GET_SB(ins)}, ra) != GET_K(ins))
                pc++;
            else
                pc += GET_SJ(p->code[pc]) + 1;
            break;
        case OP_TEST:
            if ((!is_false(ra)) != GET_K(ins))
                pc++;
            else
                pc += GET_SJ(p->code[pc]) + 1;
            break;
        case OP_TESTSET:
            if (is_false(&base[b]) == GET_K(ins)) {
                pc++;
            } else {
                *ra = base[b];
                pc += GET_SJ(p->code[pc]) + 1;
            }
            break;
        case OP_CALL:
            call(cl, base, a, b, c, depth);
            break;
        case OP_RETURN0:
            poscall(base - 1, base, 0, wanted);
            return 0;
        case OP_RETURN1:
            poscall(base - 1, ra, 1, wanted);
            return 1;
        case OP_RETURN: {
            int n = (b == 0) ? (int)(g_top - ra) : b - 1;
            if (GET_K(ins))
                close_upvals((int)(base - g_stack));
            poscall(base - 1, ra, n, wanted);
            return n;
        }
        case OP_FORPREP: {
            if (base[a + 2].i > 0 ? base[a].i > base[a + 1].i : base[a].i < base[a + 1].i) {
                pc += GET_BX(ins) + 1;
            } else {
                base[a + 3] = mk_int(base[a].i);
            }
            break;
        }
        case OP_FORLOOP: {
            long long step = base[a + 2].i;
            long long idx = base[a].i + step;
            if (step > 0 ? idx <= base[a + 1].i : idx >= base[a + 1].i) {
                base[a] = mk_int(idx);
                base[a + 3] = mk_int(idx);
                pc -= GET_BX(ins);
            }
            break;
        }
        case OP_CLOSURE: {
            struct closure *kid = push_closure(p->kids[GET_BX(ins)], base, cl);
            ra->tag = T_CLOSURE;
            ra->cl = kid;
            break;
        }
        case OP_VARARGPREP:
            break;
        // GCOVR_EXCL_START: metamethod handlers are skipped by the arithmetic cases above
        default:
            fprintf(stderr, "luac: unsupported opcode %d\n", GET_OP(ins));
            abort();
            // GCOVR_EXCL_STOP
        }
    }
}

static void run_main(const struct proto *mainp)
{
    struct closure *maincl;
    struct upval *env;

    memset(&g_globals, 0, sizeof g_globals);
    g_globals.e[0].key = "print";
    g_globals.e[0].v.tag = T_CFUNC;
    g_globals.n = 1;

    env = &g_upvals[g_nupvals++];
    env->closed.tag = T_TABLE;
    env->closed.t = &g_globals;
    env->v = &env->closed;
    env->slot = -1;

    maincl = &g_closures[g_nclosures++];
    maincl->p = mainp;
    maincl->ups[0] = env;

    g_stack[0].tag = T_CLOSURE;
    g_stack[0].cl = maincl;
    g_top = g_stack + 1;
    execute(maincl, g_stack + 1, 0, 0);
}

/* ------------------------------------------------------------------------------------------
 * The examples: the trees the missing parser would build
 * ---------------------------------------------------------------------------------------- */

static struct expr *call1(const char *name, struct expr *arg)
{
    return x_call(x_name(name), x_append(NULL, arg));
}

static struct func *build_hello(void)
{
    struct func *f = func_new("main", 0, NULL, NULL);
    block_add(&f->body, st_call(call1("print", x_str("Hello, world!"))));
    return f;
}

static struct func *build_arithmetic(void)
{
    struct func *f = func_new("main", 0, NULL, NULL);
    struct expr *e = x_bin(B_SUB, x_bin(B_MUL, x_bin(B_ADD, x_int(2), x_int(3)), x_int(4)),
                           x_int(6));
    block_add(&f->body, st_call(call1("print", e)));
    return f;
}

static struct func *build_branch(void)
{
    struct func *f = func_new("main", 0, NULL, NULL);
    struct block *thenb = block_new();
    struct block *elseb = block_new();
    block_add(&f->body, st_local("a", x_int(3)));
    block_add(&f->body, st_local("b", x_int(5)));
    block_add(thenb, st_call(call1("print", x_name("b"))));
    block_add(elseb, st_call(call1("print", x_name("a"))));
    block_add(&f->body,
              st_if(x_bin(B_LT, x_name("a"), x_name("b")), thenb, elseb));
    return f;
}

static struct func *build_call(void)
{
    struct func *f = func_new("main", 0, NULL, NULL);
    struct func *fact = func_new("fact", 1, "n", NULL);
    struct block *thenb = block_new();
    block_add(thenb, st_return(x_int(1)));
    block_add(&fact->body, st_if(x_bin(B_LT, x_name("n"), x_int(2)), thenb, NULL));
    block_add(&fact->body,
              st_return(x_bin(B_MUL, x_name("n"),
                              x_call(x_name("fact"),
                                     x_append(NULL, x_bin(B_SUB, x_name("n"), x_int(1)))))));
    block_add(&f->body, st_localfunc("fact", fact));
    block_add(&f->body, st_call(call1("print", x_call(x_name("fact"), x_append(NULL, x_int(5))))));
    return f;
}

static struct func *build_loop(void)
{
    struct func *f = func_new("main", 0, NULL, NULL);
    struct block *body = block_new();
    block_add(&f->body, st_local("sum", x_int(0)));
    block_add(&f->body, st_local("i", x_int(1)));
    block_add(body, st_assign(x_name("sum"), x_bin(B_ADD, x_name("sum"), x_name("i"))));
    block_add(body, st_assign(x_name("i"), x_bin(B_ADD, x_name("i"), x_int(1))));
    block_add(&f->body, st_while(x_bin(B_LT, x_name("i"), x_int(11)), body));
    block_add(&f->body, st_call(call1("print", x_name("sum"))));
    return f;
}

static struct func *build_registers(void)
{
    struct func *f = func_new("main", 0, NULL, NULL);
    struct func *pair = func_new("pair", 2, "x", "y");
    struct func *wrap = func_new("wrap", 1, "x", NULL);
    struct func *spread = func_new("spread", 1, "x", NULL);
    struct func *add = func_new("add", 1, "x", NULL);
    struct func *bump = func_new("bump", 0, NULL, NULL);
    struct func *mid = func_new("mid", 0, NULL, NULL);
    struct func *inner = func_new("inner", 0, NULL, NULL);
    struct func *capture = func_new("capture", 0, NULL, NULL);
    struct func *get = func_new("get", 0, NULL, NULL);
    struct block *guard = block_new();
    struct block *cguard = block_new();

    block_add(&f->body, st_local("a", x_bin(B_MUL, x_bin(B_ADD, x_int(1), x_int(2)),
                                            x_bin(B_ADD, x_int(3), x_int(4)))));
    block_add(&f->body, st_local("f", x_flt(2.0)));
    block_add(&f->body, st_local("s", x_int(10)));
    block_add(&f->body, st_local("b", x_int(3)));
    block_add(&f->body, st_call(call1("print", x_name("a"))));
    block_add(&f->body, st_call(call1("print", x_bin(B_ADD, x_flt(1.5), x_int(2)))));
    block_add(&f->body, st_call(call1("print", x_bin(B_MUL, x_flt(1.5), x_flt(2.0)))));
    block_add(&f->body, st_call(call1("print", x_unm(x_int(5)))));
    block_add(&f->body, st_call(call1("print", x_unm(x_int(100000)))));
    block_add(&f->body, st_call(call1("print", x_unm(x_flt(2.5)))));
    block_add(&f->body, st_call(call1("print", x_flt(100000.0))));
    block_add(&f->body, st_call(call1("print", x_flt(1e300))));
    block_add(&f->body, st_call(call1("print", x_flt(-1e300))));
    block_add(&f->body, st_call(call1("print", x_bin(B_ADD, x_name("f"), x_int(1)))));
    block_add(&f->body,
              st_call(call1("print", x_bin(B_ADD, x_int(9223372036854775807LL), x_int(1)))));
    block_add(&f->body, st_call(call1("print", x_bin(B_SUB, x_name("s"), x_int(5)))));
    block_add(&f->body, st_call(call1("print", x_bin(B_SUB, x_name("s"), x_int(200000)))));
    block_add(&f->body, st_call(call1("print", x_bin(B_SUB, x_name("s"), x_int(-1000)))));
    block_add(&f->body, st_call(call1("print", x_bin(B_ADD, x_name("s"), x_int(200000)))));
    block_add(&f->body, st_call(call1("print", x_bin(B_SUB, x_name("s"), x_int(128)))));
    block_add(&f->body, st_call(call1("print", x_bin(B_ADD, x_int(1), x_flt(2.5)))));
    block_add(&f->body, st_call(call1("print", x_bin(B_ADD, x_int(1), x_name("f")))));
    block_add(&f->body, st_call(call1("print", x_bin(B_LT, x_name("a"), x_name("f")))));
    block_add(&f->body, st_call(call1("print", x_bin(B_SUB, x_name("s"), x_name("b")))));
    block_add(&f->body, st_call(call1("print", x_bin(B_SUB, x_flt(1.5), x_flt(1.5)))));
    block_add(&f->body, st_call(call1("print", x_bin(B_ADD, x_name("s"), x_int(1)))));
    block_add(&f->body, st_call(call1("print", x_bin(B_MUL, x_flt(1.25), x_name("f")))));
    block_add(&f->body, st_call(call1("print", x_bin(B_LT, x_name("f"), x_flt(1.0)))));
    block_add(&f->body, st_call(call1("print", x_unm(x_name("s")))));
    block_add(&f->body, st_call(call1("print", x_unm(x_name("f")))));
    block_add(&f->body, st_local_novals("z"));
    block_add(&f->body, st_local("w", x_nil()));
    block_add(&f->body, st_local("t", x_true()));
    block_add(&f->body, st_local("fa", x_false()));
    block_add(&f->body,
              st_call(x_call(x_name("print"),
                             x_append(x_append(x_append(x_append(NULL, x_name("z")),
                                                        x_name("w")),
                                               x_name("t")),
                                      x_name("fa")))));
    block_add(&f->body, st_call(call1("print", x_bin(B_AND, x_name("b"), x_int(9)))));

    block_add(&pair->body, st_return(x_append(x_append(NULL, x_name("x")), x_name("y"))));
    block_add(&f->body, st_localfunc("pair", pair));
    block_add(&f->body, st_local("n", x_call(x_name("pair"), x_append(x_append(NULL,
                                                                              x_name("s")),
                                                                      x_int(2)))));
    block_add(&f->body, st_call(call1("print", x_name("n"))));
    block_add(&f->body, st_call(call1("print", x_call(x_name("pair"),
                                                      x_append(x_append(NULL, x_int(3)),
                                                               x_int(4))))));
    block_add(&f->body,
              st_local3("p1", "p2", "p3",
                        x_call(x_name("pair"), x_append(x_append(NULL, x_int(1)), x_int(2)))));
    block_add(&f->body,
              st_call(x_call(x_name("print"),
                             x_append(x_append(x_append(NULL, x_name("p1")), x_name("p2")),
                                      x_name("p3")))));

    block_add(&wrap->body,
              st_return(x_append(NULL, x_call(x_name("pair"),
                                              x_append(x_append(NULL, x_name("x")),
                                                       x_bin(B_ADD, x_name("x"), x_int(1)))))));
    block_add(&f->body, st_localfunc("wrap", wrap));
    block_add(&f->body, st_call(call1("print", x_call(x_name("wrap"),
                                                      x_append(NULL, x_int(2))))));

    block_add(&spread->body,
              st_return(x_append(x_append(NULL, x_name("x")),
                                 x_call(x_name("pair"),
                                        x_append(x_append(NULL, x_name("x")),
                                                 x_bin(B_ADD, x_name("x"), x_int(1)))))));
    block_add(&f->body, st_localfunc("spread", spread));
    block_add(&f->body, st_call(call1("print", x_call(x_name("spread"),
                                                      x_append(NULL, x_int(2))))));

    block_add(&f->body, st_local("base", x_int(100)));
    block_add(guard, st_return(NULL));
    block_add(&add->body, st_if(x_bin(B_GT, x_name("x"), x_int(100)), guard, NULL));
    block_add(&add->body, st_return(x_bin(B_ADD, x_name("x"), x_name("base"))));
    block_add(&f->body, st_localfunc("add", add));
    block_add(&f->body, st_call(call1("print", x_call(x_name("add"),
                                                      x_append(NULL, x_int(5))))));
    block_add(&f->body, st_call(call1("print", x_call(x_name("add"),
                                                      x_append(NULL, x_int(200))))));

    block_add(&bump->body, st_return(x_bin(B_ADD, x_name("base"), x_int(1))));
    block_add(&f->body, st_localfunc("bump", bump));
    block_add(&f->body, st_call(call1("print", x_call(x_name("bump"), NULL))));

    block_add(&inner->body, st_return(x_name("base")));
    block_add(&mid->body, st_localfunc("inner", inner));
    block_add(&mid->body, st_return(x_append(NULL, x_call(x_name("inner"), NULL))));
    block_add(&f->body, st_localfunc("mid", mid));
    block_add(&f->body, st_call(call1("print", x_call(x_name("mid"), NULL))));

    block_add(&get->body, st_return(x_append(NULL, x_name("n"))));
    block_add(&capture->body, st_local("n", x_int(7)));
    block_add(&capture->body, st_localfunc("get", get));
    block_add(cguard, st_return(NULL));
    block_add(&capture->body, st_if(x_bin(B_GT, x_call(x_name("get"), NULL), x_int(100)),
                                    cguard, NULL));
    block_add(&capture->body, st_return(x_append(NULL, x_call(x_name("get"), NULL))));
    block_add(&f->body, st_localfunc("capture", capture));
    block_add(&f->body, st_call(call1("print", x_call(x_name("capture"), NULL))));

    block_add(&f->body, st_local("k", x_str("slot")));
    block_add(&f->body, st_assign(x_index(x_name("_ENV"), x_name("k")), x_int(9)));
    block_add(&f->body, st_call(call1("print", x_index(x_name("_ENV"), x_name("k")))));
    block_add(&f->body, st_assign(x_index(x_name("_ENV"), x_str("mark")), x_int(9)));
    block_add(&f->body, st_call(call1("print", x_index(x_name("_ENV"), x_str("mark")))));
    block_add(&f->body, st_assign(x_index(x_name("_ENV"), x_str("pi")), x_flt(3.5)));
    block_add(&f->body, st_assign(x_index(x_name("_ENV"), x_str("name")), x_str("lua")));
    block_add(&f->body, st_assign(x_index(x_name("_ENV"), x_str("v")), x_name("b")));
    block_add(&f->body, st_assign(x_index(x_name("_ENV"), x_name("k")), x_name("b")));
    block_add(&f->body, st_assign(x_index(x_name("_ENV"), x_str("mark")), x_int(10)));
    block_add(&f->body,
              st_call(x_call(x_name("print"),
                             x_append(x_append(x_append(NULL,
                                                        x_index(x_name("_ENV"), x_str("pi"))),
                                               x_index(x_name("_ENV"), x_str("name"))),
                                      x_index(x_name("_ENV"), x_str("v"))))));
    block_add(&f->body, st_call(call1("print", x_index(x_name("_ENV"), x_str("nope")))));
    block_add(&f->body, st_local("nk", x_str("absent")));
    block_add(&f->body, st_call(call1("print", x_index(x_name("_ENV"), x_name("nk")))));
    return f;
}

static struct func *build_jumps(void)
{
    struct func *f = func_new("main", 0, NULL, NULL);
    struct block *thenb = block_new();
    struct block *elseb = block_new();
    struct block *if1 = block_new();
    struct block *whileb = block_new();
    struct block *forb = block_new();
    struct block *desc = block_new();
    struct block *never = block_new();
    struct block *conj = block_new();
    struct block *arith = block_new();
    struct block *tru = block_new();

    block_add(&f->body, st_local("a", x_int(3)));
    block_add(&f->body, st_local("b", x_int(5)));
    block_add(thenb, st_call(call1("print", x_name("b"))));
    block_add(elseb, st_call(call1("print", x_name("a"))));
    block_add(&f->body, st_if(x_bin(B_LT, x_name("a"), x_name("b")), thenb, elseb));
    block_add(if1, st_call(call1("print", x_int(1))));
    block_add(&f->body, st_if(x_int(1), if1, NULL));
    block_add(tru, st_call(call1("print", x_int(13))));
    block_add(&f->body, st_if(x_true(), tru, NULL));
    block_add(&f->body, st_if(x_str("text"), block_new(), NULL));
    block_add(&f->body, st_if(x_flt(2.5), block_new(), NULL));
    block_add(&f->body, st_if(x_false(), block_new(), NULL));
    block_add(&f->body, st_if(x_nil(), block_new(), NULL));

    block_add(&f->body, st_local("i", x_int(0)));
    block_add(whileb, st_assign(x_name("i"), x_bin(B_ADD, x_name("i"), x_int(1))));
    block_add(&f->body, st_while(x_bin(B_LT, x_name("i"), x_int(3)), whileb));
    block_add(&f->body, st_call(call1("print", x_name("i"))));

    block_add(&f->body, st_local("sum", x_int(0)));
    block_add(forb, st_assign(x_name("sum"), x_bin(B_ADD, x_name("sum"), x_name("k"))));
    block_add(&f->body, st_for("k", x_int(1), x_int(4), NULL, forb));
    block_add(&f->body, st_call(call1("print", x_name("sum"))));

    block_add(desc, st_call(call1("print", x_name("k"))));
    block_add(&f->body, st_for("k", x_int(3), x_int(1), x_int(-1), desc));
    block_add(never, st_call(call1("print", x_name("k"))));
    block_add(&f->body, st_for("k", x_int(3), x_int(1), NULL, never));

    block_add(&f->body, st_call(call1("print", x_bin(B_LT, x_name("a"), x_name("b")))));
    block_add(&f->body, st_local("c", x_bin(B_LT, x_name("a"), x_name("b"))));
    block_add(&f->body, st_call(call1("print", x_name("c"))));
    block_add(&f->body, st_call(call1("print", x_bin(B_AND, x_name("b"), x_name("c")))));
    block_add(&f->body, st_assign(x_name("b"), x_bin(B_OR, x_name("b"), x_int(7))));
    block_add(&f->body, st_call(call1("print", x_name("b"))));
    block_add(&f->body, st_local("q", x_bin(B_OR, x_name("b"), x_int(8))));
    block_add(&f->body, st_call(call1("print", x_name("q"))));
    block_add(&f->body, st_call(call1("print", x_bin(B_OR, x_nil(), x_int(5)))));
    block_add(&f->body, st_call(call1("print", x_bin(B_OR, x_false(), x_int(6)))));
    block_add(conj, st_call(call1("print", x_int(11))));
    block_add(&f->body,
              st_if(x_bin(B_AND, x_bin(B_LT, x_name("a"), x_name("b")),
                          x_bin(B_LT, x_name("b"), x_int(10))),
                    conj, NULL));
    block_add(&f->body, st_call(call1("print", x_bin(B_LT, x_int(2), x_name("b")))));
    block_add(&f->body, st_call(call1("print", x_bin(B_LT, x_int(5), x_name("b")))));
    block_add(&f->body, st_call(call1("print", x_bin(B_GT, x_name("a"), x_name("b")))));

    block_add(&f->body, st_local("f2", x_false()));
    block_add(&f->body, st_assign(x_name("f2"), x_bin(B_OR, x_name("f2"), x_int(8))));
    block_add(&f->body, st_call(call1("print", x_name("f2"))));
    block_add(&f->body,
              st_call(call1("print", x_bin(B_AND,
                                           x_bin(B_AND, x_bin(B_LT, x_name("a"), x_name("b")),
                                                 x_bin(B_LT, x_name("b"), x_int(10))),
                                           x_bin(B_GT, x_name("b"), x_int(1))))));
    block_add(&f->body,
              st_call(call1("print", x_bin(B_AND,
                                           x_bin(B_AND,
                                                 x_bin(B_AND, x_bin(B_LT, x_name("a"), x_name("b")),
                                                       x_bin(B_LT, x_name("b"), x_int(10))),
                                                 x_bin(B_GT, x_name("b"), x_int(1))),
                                           x_bin(B_LT, x_name("b"), x_int(100))))));
    block_add(&f->body, st_local("r", x_bin(B_AND, x_bin(B_LT, x_name("a"), x_name("b")),
                                            x_int(5))));
    block_add(&f->body, st_call(call1("print", x_name("r"))));
    block_add(arith, st_call(call1("print", x_int(12))));
    block_add(&f->body, st_if(x_bin(B_ADD, x_name("a"), x_int(1)), arith, NULL));
    block_add(&f->body,
              st_call(call1("print", x_bin(B_OR, x_bin(B_LT, x_name("a"), x_name("b")),
                                           x_int(5)))));
    block_add(&f->body, st_call(call1("print", x_bin(B_LT, x_name("a"), x_int(200000)))));
    block_add(&f->body,
              st_assign(x_index(x_name("_ENV"), x_str("flag")),
                        x_bin(B_AND, x_name("b"), x_name("c"))));
    block_add(&f->body, st_call(call1("print", x_index(x_name("_ENV"), x_str("flag")))));
    block_add(&f->body, st_return(x_append(NULL,
                                           x_call(x_name("print"),
                                                  x_append(NULL, x_int(14))))));
    return f;
}

/* ------------------------------------------------------------------------------------------
 * The four stages, in the order main runs them
 * ---------------------------------------------------------------------------------------- */

static void stage_ast(struct func *f)
{
    P("== stage_ast: the tree the parser would build ==\n");
    print_func(f);
}

static struct proto *stage_expdesc(struct func *f)
{
    struct proto *p;
    P("== stage_expdesc: descriptors, folds and register allocation ==\n");
    p = compile_main(f);
    P("  main: %d instructions, %d registers, %d constants\n", p->ncode, p->maxstack, p->nk);
    return p;
}

static void stage_code(struct proto *p, const char *out)
{
    P("== stage_code: luac-style listing, instruction numbers start at 1 ==\n");
    list_proto(p, 0);
    if (out != NULL)
        write_code_bin(p, out);
}

static void stage_run(struct proto *p)
{
    P("== stage_run: executed instructions, indented by call depth ==\n");
    run_main(p);
}

/* ------------------------------------------------------------------------------------------
 * main
 * ---------------------------------------------------------------------------------------- */

struct example {
    const char *name;
    struct func *(*build)(void);
};

static const struct example examples[] = {
    {"arithmetic", build_arithmetic},
    {"branch", build_branch},
    {"call", build_call},
    {"hello", build_hello},
    {"jumps", build_jumps},
    {"loop", build_loop},
    {"registers", build_registers},
};

int main(int argc, char **argv)
{
    const struct example *found = NULL;
    struct func *mainfn;
    struct proto *mainp;
    size_t i;

    if (argc < 2) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }
    for (i = 0; i < sizeof examples / sizeof examples[0]; i++) {
        if (strcmp(argv[1], examples[i].name) == 0)
            found = &examples[i];
    }
    if (found == NULL) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }

    mainfn = found->build();
    stage_ast(mainfn);
    mainp = stage_expdesc(mainfn);
    stage_code(mainp, argc > 2 ? argv[2] : NULL);
    stage_run(mainp);
    return 0;
}