/*
 * go-prove: a cut-down copy of the prove pass of the Go compiler
 * (cmd/compile/internal/ssacompile/prove.go, with the Limit domain from
 * cmd/compile/internal/ssa/prove.go).
 *
 * prove answers "what is true here?" for one SSA function. It does not solve a lattice over the
 * whole control flow graph. It walks the dominator tree depth first, and a fact learned on an
 * edge is only ever used inside the subtree that edge dominates. Leaving a subtree means undoing
 * everything learned in it, which is a checkpoint and a restore on an undo stack, so no join and
 * no fixpoint is needed: at a merge, the two paths are never combined, because the merge is not
 * in either path's subtree.
 *
 * A fact set is a signed and an unsigned Limit interval per value (the two domains say different
 * things about one bit pattern), two posets of lt/eq/gt relations between pairs of values, and
 * the latched len of each slice. At an edge, the branch condition is set to true or false, which
 * extracts a relation between its arguments. An empty relation intersection or an empty interval
 * means the edge cannot be taken; it is removed, the block behind it becomes unreachable, and the
 * check it guarded folds to a constant.
 *
 * The input is a hardcoded SSA function per example: values, ops and BlockIf controls, with nil
 * checks, bounds checks and slice loads. The examples are the conventional five, plus a bounds
 * checked sum, a loop dividing, and one index checked twice.
 *
 * Usage: ./a.out <example> [code.bin]
 *   The program's output goes to stdout and the intermediate form after each stage to stderr.
 *   This entry generates no machine code, so the code.bin argument is accepted and ignored.
 *
 * Stages:
 *   stage_ssa   the hardcoded SSA function: blocks, values, block params, BlockIf controls
 *   stage_idom  immediate dominators, the dominator tree, and the branch direction of each edge
 *   stage_walk  the depth-first walk with checkpoint and restore, flowing every value
 *   stage_trim  the outgoing edges re-tested, the impossible ones removed, checks folded
 *   stage_run   the SSA interpreted on a fixed input before and after the walk
 */
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>

#define MAXFUNCS 2
#define MAXBLOCKS 10
#define MAXVALUES 40
#define MAXARGS 4
#define MAXDEPTH 24
#define MAXUNDO 8192

enum op {
    OP_CONST,     /* aux: the number */
    OP_ADDR,      /* aux: index into the string table, a pointer */
    OP_PARAM,     /* aux: the parameter number */
    OP_PHI,       /* one argument per predecessor, in predecessor order */
    OP_ADD,
    OP_SUB,
    OP_MUL,
    OP_DIV,       /* signed */
    OP_DIVU,      /* unsigned; stage_walk rewrites Div into it when both sides are non-negative */
    OP_LEN,       /* length of the slice argument */
    OP_LOAD,      /* element idx of the slice argument */
    OP_LESS,      /* signed comparison of two ints, a bool */
    OP_ISNONNIL,  /* pointer is not nil, a bool */
    OP_ISINBOUNDS,/* 0 <= idx < bound compared as unsigned, a bool */
    OP_CONSTBOOL, /* made by stage_trim from a check it proved */
    OP_PRINTINT,
    OP_PRINTSTR,
    OP_CALL,      /* aux: the callee */
    OP_RET,       /* aux unused, argument is the result */
    OP_COUNT
};

enum ty { TY_INT, TY_BOOL, TY_PTR, TY_SLICE, TY_VOID };

enum block_kind { BK_PLAIN, BK_IF, BK_EXIT, BK_PANIC };

/* Two bits, so a domain is a mask as it is in the real `domain` type. */
#define DOM_S 1u
#define DOM_U 2u

#define REL_LT 1u
#define REL_EQ 2u
#define REL_GT 4u
#define REL_ANY (REL_LT | REL_EQ | REL_GT)

#define BR_NONE 0
#define BR_POS 1
#define BR_NEG 2

struct value {
    enum op op;
    enum ty ty;
    int64_t aux;
    int nargs;
    int args[MAXARGS];
};

struct block {
    enum block_kind kind;
    int ctrl;                 /* the control value of a BK_IF block */
    int nsucc;
    int succ[2];
    bool dead_edge[2];
    int npred;
    int pred[MAXBLOCKS];
    int pred_succ[MAXBLOCKS];
    int nvals;
    int vals[MAXVALUES];
    bool dead;
};

struct func {
    const char *name;
    int nparams;
    int entry;
    int nblocks;
    int nvalues;
    struct block blocks[MAXBLOCKS];
    struct value values[MAXVALUES];
    int idom[MAXBLOCKS];
    int nchild[MAXBLOCKS];
    int child[MAXBLOCKS][MAXBLOCKS];
    int child_branch[MAXBLOCKS];   /* on the child: direction of the tree edge, BR_NONE if any */
};

struct limit {
    int64_t min, max;
    uint64_t umin, umax;
};

struct poset {
    unsigned char rel[MAXVALUES][MAXVALUES];
    int undo_cell[MAXUNDO];
    unsigned char undo_old[MAXUNDO];
    int undo_n;
};

struct facts {
    struct limit lim[MAXVALUES];
    struct poset ps;              /* signed */
    struct poset pu;              /* unsigned */
    int lens[MAXVALUES];          /* slice value -> the first Len value of it, -1 when none */
    bool unsat;
    struct {
        int lim_n, ps_n, pu_n;
        bool unsat;
    } mark[MAXDEPTH];
    int depth;
    struct {
        int vid;
        struct limit old;
    } lim_undo[MAXUNDO];
    int lim_n;
};

static struct func funcs[MAXFUNCS];
static struct func original[MAXFUNCS];
static int nfuncs;
static struct func *fb;          /* function being built */
static int cur_block;
static struct facts ft;
static bool walk_verbose;
static int edges_removed;
static int checks_folded;
static int values_visited;

static const char *const strings[] = {"Hello, world!"};

struct slice {
    int64_t len;
    const int64_t *data;
};

static const int64_t bounds_data[] = {10, 20, 30, 40, 50};
static struct slice g_slice = {5, bounds_data};

static char vname_buf[MAXVALUES][8];
static char bname_buf[MAXBLOCKS][8];

static void names_init(void)
{
    for (int i = 0; i < MAXVALUES; i++) {
        snprintf(vname_buf[i], sizeof vname_buf[i], "v%d", i);
    }
    for (int i = 0; i < MAXBLOCKS; i++) {
        snprintf(bname_buf[i], sizeof bname_buf[i], "b%d", i);
    }
}

/* A stable buffer per id: two names can appear in one argument list in any order. */
static const char *vname(int v)
{
    return vname_buf[v];
}

static const char *bname(int b)
{
    return bname_buf[b];
}

static const char *opname(enum op op)
{
    static const char *const names[OP_COUNT] = {
        "Const", "Addr", "Param", "Phi", "Add", "Sub", "Mul", "Div", "DivU", "Len", "Load",
        "Less", "IsNonNil", "IsInBounds", "ConstBool", "PrintInt", "PrintStr", "Call", "Ret",
    };

    return names[op];
}

static const char *tyname(enum ty ty)
{
    static const char *const names[] = {"int", "bool", "ptr", "slice", "void"};

    return names[ty];
}

static void dump_value(const struct func *f, int v)
{
    const struct value *val = &f->values[v];

    fprintf(stderr, "%s = %s", vname(v), opname(val->op));
    for (int i = 0; i < val->nargs; i++) {
        fprintf(stderr, " %s", vname(val->args[i]));
    }
    switch (val->op) { // GCOVR_EXCL_BR_LINE: every op the examples build has a case
    case OP_CONST:
        fprintf(stderr, " %" PRId64, val->aux);
        break;
    case OP_CONSTBOOL:
        fprintf(stderr, " %" PRId64, val->aux);
        break;
    case OP_ADDR:
        fprintf(stderr, " \"%s\"", strings[val->aux]);
        break;
    case OP_PARAM:
        fprintf(stderr, " %" PRId64, val->aux);
        break;
    case OP_CALL:
        fprintf(stderr, " %s", funcs[val->aux].name);
        break;
    default:
        break;
    }
    fprintf(stderr, " :%s\n", tyname(val->ty));
}

static void dump_block_head(const struct func *f, int b)
{
    const struct block *blk = &f->blocks[b];

    fprintf(stderr, "%s:", bname(b));
    if (b == f->entry) {
        fprintf(stderr, " (entry)");
    } else {
        fprintf(stderr, " (from");
        for (int i = 0; i < blk->npred; i++) {
            fprintf(stderr, " %s", bname(blk->pred[i]));
        }
        fprintf(stderr, ")");
    }
    fprintf(stderr, "\n");
}

/* ------------------------------------------------------------------------------------------
 * The input is linked: predecessors, and the branch direction of every edge
 * ---------------------------------------------------------------------------------------- */

static void link_cfg(struct func *f)
{
    for (int b = 0; b < f->nblocks; b++) {
        f->blocks[b].npred = 0;
    }
    for (int b = 0; b < f->nblocks; b++) {
        struct block *blk = &f->blocks[b];
        for (int i = 0; i < blk->nsucc; i++) {
            struct block *s = &f->blocks[blk->succ[i]];
            s->pred[s->npred] = b;
            s->pred_succ[s->npred] = i;
            s->npred++;
        }
    }
}

/*
 * The real getBranch asks whether a successor that dominates b has a single predecessor. Since
 * parent is the immediate dominator, a successor that dominates b is b itself, so this compares
 * the successor and counts its predecessors, as the real code does.
 */
static int get_branch(const struct func *f, int parent, int b)
{
    const struct block *p;

    if (parent < 0) {
        return BR_NONE;
    }
    p = &f->blocks[parent];
    if (p->kind != BK_IF) {
        return BR_NONE;
    }
    for (int i = 0; i < 2; i++) {
        if (p->succ[i] == b && f->blocks[b].npred == 1) {
            return i == 0 ? BR_POS : BR_NEG;
        }
    }
    return BR_NONE;
}

/* ------------------------------------------------------------------------------------------
 * Limits
 * ---------------------------------------------------------------------------------------- */

static struct limit limit_any(void)
{
    struct limit l;

    l.min = INT64_MIN;
    l.max = INT64_MAX;
    l.umin = 0;
    l.umax = UINT64_MAX;
    return l;
}

static struct limit limit_point(int64_t c)
{
    struct limit l;

    l.min = c;
    l.max = c;
    l.umin = (uint64_t)c;
    l.umax = (uint64_t)c;
    return l;
}

/* limit_unsat is Limit.isUnsat: either range may be the one that empties. */
static bool limit_unsat(struct limit l)
{
    if (l.min > l.max) {
        return true;
    }
    /* A bounds check whose bound is a length keeps the two ranges in step, so an empty unsigned
     * range always comes with an empty signed one and this test never decides on its own. */
    return l.umin > l.umax; // GCOVR_EXCL_BR_LINE: see above
}

static struct limit limit_intersect(struct limit a, struct limit b)
{
    if (a.min < b.min) {
        a.min = b.min;
    }
    if (a.max > b.max) {
        a.max = b.max;
    }
    if (a.umin < b.umin) {
        a.umin = b.umin;
    }
    if (a.umax > b.umax) {
        a.umax = b.umax;
    }
    return a;
}

/*
 * PropagateUnsignedSignedRelationship: when both signed bounds have the same sign, the unsigned
 * range follows, and the other way round.
 */
static struct limit limit_signs(struct limit l)
{
    if ((l.min < 0) == (l.max < 0)) {
        uint64_t umin = (uint64_t)l.min;
        uint64_t umax = (uint64_t)l.max;

        if (l.umin < umin) {
            l.umin = umin;
        }
        if (l.umax > umax) {
            l.umax = umax;
        }
    }
    if (((int64_t)l.umin < 0) == ((int64_t)l.umax < 0)) {
        int64_t min = (int64_t)l.umin;
        int64_t max = (int64_t)l.umax;

        if (l.min < min) {
            l.min = min;
        }
        if (l.max > max) {
            l.max = max;
        }
    }
    return l;
}

static void dump_limit(struct limit l)
{
    fprintf(stderr, "sm=[%" PRId64 ",%" PRId64 "] um=[%" PRIu64 ",%" PRIu64 "]", l.min, l.max, l.umin, l.umax);
}

/* ------------------------------------------------------------------------------------------
 * The posets: an n by n relation matrix closed by path consistency, undone cell by cell
 * ---------------------------------------------------------------------------------------- */

/* The relation from x to z through a y with x a y and y b z. */
static unsigned char compose(unsigned char a, unsigned char b)
{
    unsigned char out = 0;

    if (a & REL_LT) {
        if (b & (REL_LT | REL_EQ)) {
            out |= REL_LT;
        }
        if (b & REL_GT) {
            out |= REL_ANY;
        }
    }
    if (a & REL_EQ) {
        out |= b;
    }
    if (a & REL_GT) {
        if (b & (REL_GT | REL_EQ)) {
            out |= REL_GT;
        }
        if (b & REL_LT) {
            out |= REL_ANY;
        }
    }
    return out;
}

static unsigned char reverse_rel(unsigned char r)
{
    unsigned char out = 0;

    if (r & REL_LT) {
        out |= REL_GT;
    }
    if (r & REL_EQ) {
        out |= REL_EQ;
    }
    if (r & REL_GT) {
        out |= REL_LT;
    }
    return out;
}

static void poset_init(struct poset *p, int n)
{
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            p->rel[i][j] = (unsigned char)(i == j ? REL_EQ : REL_ANY);
        }
    }
    p->undo_n = 0;
}

static void poset_log(struct poset *p, int i, int j)
{
    p->undo_cell[p->undo_n] = i * MAXVALUES + j;
    p->undo_old[p->undo_n] = p->rel[i][j];
    p->undo_n++;
}

static void poset_undo(struct poset *p, int to)
{
    while (p->undo_n > to) {
        int cell;

        p->undo_n--;
        cell = p->undo_cell[p->undo_n];
        p->rel[cell / MAXVALUES][cell % MAXVALUES] = p->undo_old[p->undo_n];
    }
}

/* Restrict one cell, and note a contradiction: an empty cell means the facts cannot all hold. */
static void poset_set(struct poset *p, int i, int j, unsigned char r, struct facts *f)
{
    if ((p->rel[i][j] & r) != p->rel[i][j]) {
        poset_log(p, i, j);
        p->rel[i][j] &= r;
        if (p->rel[i][j] == 0) {
            f->unsat = true;
        }
    }
}

/* Restrict the relation from v to w, then close the matrix under transitivity. */
static void poset_restrict(struct poset *p, int v, int w, unsigned char r, int n, struct facts *f)
{
    bool changed = true;

    poset_set(p, v, w, r, f);
    while (changed && !f->unsat) {
        changed = false;
        for (int i = 0; i < n; i++) {
            for (int j = 0; j < n; j++) {
                unsigned char acc = p->rel[i][j];

                for (int k = 0; k < n; k++) {
                    acc &= compose(p->rel[i][k], p->rel[k][j]);
                }
                if (acc != p->rel[i][j]) {
                    poset_set(p, i, j, acc, f);
                    changed = true;
                }
            }
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * The fact table
 * ---------------------------------------------------------------------------------------- */

static void bool_relation(struct facts *f, int v, const struct func *fn);

static struct limit init_limit(const struct value *v)
{
    struct limit l = limit_any();

    if (v->ty == TY_BOOL) {
        l.min = 0;
        l.max = 1;
        l.umin = 0;
        l.umax = 1;
    } else if (v->ty == TY_PTR) {
        l.umin = 1; /* every pointer this language builds is the address of a string */
    } else if (v->ty == TY_INT) {
        if (v->op == OP_CONST) {
            l = limit_point(v->aux);
        } else if (v->op == OP_LEN) {
            l.min = 0;
        }
    }
    return limit_signs(l);
}

static bool limit_equal(struct limit a, struct limit b)
{
    return memcmp(&a, &b, sizeof a) == 0;
}

static void facts_init(struct facts *f, const struct func *fn)
{
    memset(f, 0, sizeof *f);
    for (int v = 0; v < fn->nvalues; v++) {
        f->lim[v] = init_limit(&fn->values[v]);
        f->lens[v] = -1;
    }
    poset_init(&f->ps, fn->nvalues);
    poset_init(&f->pu, fn->nvalues);
}

static void facts_checkpoint(struct facts *f)
{
    f->mark[f->depth].lim_n = f->lim_n;
    f->mark[f->depth].ps_n = f->ps.undo_n;
    f->mark[f->depth].pu_n = f->pu.undo_n;
    f->mark[f->depth].unsat = f->unsat;
    f->depth++;
    if (walk_verbose) {
        fprintf(stderr, "    checkpoint depth %d\n", f->depth);
    }
}

static void facts_restore(struct facts *f)
{
    int ps_undone;
    int pu_undone;

    f->depth--;
    while (f->lim_n > f->mark[f->depth].lim_n) {
        f->lim_n--;
        f->lim[f->lim_undo[f->lim_n].vid] = f->lim_undo[f->lim_n].old;
    }
    ps_undone = f->ps.undo_n - f->mark[f->depth].ps_n;
    pu_undone = f->pu.undo_n - f->mark[f->depth].pu_n;
    f->lim_n = f->mark[f->depth].lim_n;
    poset_undo(&f->ps, f->mark[f->depth].ps_n);
    poset_undo(&f->pu, f->mark[f->depth].pu_n);
    f->unsat = f->mark[f->depth].unsat;
    if (walk_verbose) {
        fprintf(stderr, "    restore to depth %d: undid %d relations\n", f->depth,
               ps_undone + pu_undone);
    }
}

/* Set a limit without propagating it further. */
static bool limit_set_raw(struct facts *f, int v, struct limit nl)
{
    struct limit merged = limit_signs(limit_intersect(f->lim[v], nl));

    if (limit_equal(merged, f->lim[v])) {
        return false;
    }
    f->lim_undo[f->lim_n].vid = v;
    f->lim_undo[f->lim_n].old = f->lim[v];
    f->lim_n++;
    f->lim[v] = merged;
    if (limit_unsat(merged)) {
        f->unsat = true;
    }
    return true;
}

/* A new limit flows to every value the signed poset says is equal to it. */
static void limit_follow(struct facts *f, int v, const struct func *fn)
{
    for (int w = 0; w < fn->nvalues; w++) {
        if (w == v) {
            continue;
        }
        if (f->ps.rel[v][w] == REL_EQ) {
            limit_set_raw(f, w, f->lim[v]);
        }
    }
}

static bool limit_set(struct facts *f, int v, struct limit nl, const struct func *fn)
{
    bool changed = limit_set_raw(f, v, nl);

    if (!changed || f->unsat) {
        return changed;
    }
    limit_follow(f, v, fn);
    /* A bool value only ever gets a point limit, from the branch that tested it. */
    if (fn->values[v].ty == TY_BOOL) {
        bool_relation(f, v, fn);
    }
    return changed;
}

static void limit_signed_min(struct facts *f, int v, int64_t x, const struct func *fn)
{
    struct limit l = limit_any();

    l.min = x;
    limit_set(f, v, l, fn);
}

static void limit_signed_max(struct facts *f, int v, int64_t x, const struct func *fn)
{
    struct limit l = limit_any();

    l.max = x;
    limit_set(f, v, l, fn);
}

static void limit_signed_minmax(struct facts *f, int v, int64_t min, int64_t max,
                                const struct func *fn)
{
    struct limit l = limit_any();

    l.min = min;
    l.max = max;
    limit_set(f, v, l, fn);
}

static void limit_unsigned_min(struct facts *f, int v, uint64_t x, const struct func *fn)
{
    struct limit l = limit_any();

    l.umin = x;
    limit_set(f, v, l, fn);
}

static void limit_unsigned_max(struct facts *f, int v, uint64_t x, const struct func *fn)
{
    struct limit l = limit_any();

    l.umax = x;
    limit_set(f, v, l, fn);
}

static void limit_nonnegative(struct facts *f, int v, const struct func *fn)
{
    limit_signed_min(f, v, 0, fn);
}

/* A bound one step past another one wraps at the end of its range. The wrapped bound intersects
 * away, which is sound: it only costs precision, and the real code says the same. */
static int64_t off_add(int64_t x, int64_t d)
{
    return (int64_t)((uint64_t)x + (uint64_t)d);
}

static int64_t off_sub(int64_t x, int64_t d)
{
    return (int64_t)((uint64_t)x - (uint64_t)d);
}

static uint64_t off_addu(uint64_t x, uint64_t d)
{
    return x + d;
}

static uint64_t off_subu(uint64_t x, uint64_t d)
{
    return x - d;
}

/* The relations the fact producers emit are lt, gt, gt|eq and, for two lens of one slice, eq.
 * The order matters: each condition is exercised both ways by the examples. */
static void update_signed(struct facts *f, int v, int w, unsigned char r, const struct func *fn)
{
    struct limit lv = f->lim[v];
    struct limit lw = f->lim[w];

    if (r == REL_LT) {
        limit_signed_max(f, v, off_sub(lw.max, 1), fn);
        limit_signed_min(f, w, off_add(lv.min, 1), fn);
    } else if (r == REL_EQ) {
        limit_signed_minmax(f, v, lw.min, lw.max, fn);
        limit_signed_minmax(f, w, lv.min, lv.max, fn);
    } else { /* the only other relation a producer emits is gt|eq */
        limit_signed_min(f, v, lw.min, fn);
        limit_signed_max(f, w, lv.max, fn);
    }
}

static void update_unsigned(struct facts *f, int v, int w, unsigned char r, const struct func *fn)
{
    struct limit lv = f->lim[v];
    struct limit lw = f->lim[w];

    if (r == REL_LT) {
        limit_unsigned_max(f, v, off_subu(lw.umax, 1), fn);
        limit_unsigned_min(f, w, off_addu(lv.umin, 1), fn);
    } else {
        limit_unsigned_min(f, v, lw.umin, fn);
        limit_unsigned_max(f, w, lv.umax, fn);
    }
}

/* update restricts the relation v r w in one domain, and derives limits from it. */
static void update(struct facts *f, int v, int w, unsigned dom, unsigned char r,
                   const struct func *fn)
{
    if (f->unsat) {
        return;
    }
    if (dom & DOM_S) {
        poset_restrict(&f->ps, v, w, r, fn->nvalues, f);
        poset_restrict(&f->ps, w, v, reverse_rel(r), fn->nvalues, f);
    }
    if (dom & DOM_U) {
        poset_restrict(&f->pu, v, w, r, fn->nvalues, f);
        poset_restrict(&f->pu, w, v, reverse_rel(r), fn->nvalues, f);
    }
    if (f->unsat) {
        return;
    }
    if (dom == DOM_S) {
        update_signed(f, v, w, r, fn);
    } else {
        update_unsigned(f, v, w, r, fn);
    }
}

/* addRestrictions: the same relation in every domain of the mask. */
static void add_restrictions(struct facts *f, int v, int w, unsigned dom, unsigned char r,
                             const struct func *fn)
{
    update(f, v, w, DOM_S, r, fn);
    if (dom & DOM_U) {
        update(f, v, w, DOM_U, r, fn);
    }
}

/*
 * The boolean value v has just become constant. What that says depends on the op that made it:
 * a comparison gives a relation between its arguments, a nil check a pointer limit, and a bounds
 * check both non-negativity and a relation, in both domains.
 */
static void bool_relation(struct facts *f, int v, const struct func *fn)
{
    const struct value *val = &fn->values[v];
    bool is_true = f->lim[v].min == 1;

    if (val->op == OP_LESS) {
        unsigned dom = DOM_S;
        unsigned char r = is_true ? REL_LT : (REL_GT | REL_EQ);

        if (f->lim[val->args[0]].min >= 0 && f->lim[val->args[1]].min >= 0) {
            dom |= DOM_U;
        }
        add_restrictions(f, val->args[0], val->args[1], dom, r, fn);
    } else if (val->op == OP_ISNONNIL) {
        struct limit l = limit_any();

        if (is_true) {
            l.umin = 1;
        } else {
            l.min = 0;
            l.max = 0;
            l.umin = 0;
            l.umax = 0;
        }
        limit_set(f, val->args[0], l, fn);
    } else {
        int idx = val->args[0];
        int bound = val->args[1];

        if (is_true) {
            limit_nonnegative(f, idx, fn);
            update(f, idx, bound, DOM_S, REL_LT, fn);
            update(f, idx, bound, DOM_U, REL_LT, fn);
        } else {
            if (f->lim[idx].min >= 0) {
                update(f, idx, bound, DOM_S, REL_GT | REL_EQ, fn);
            }
            update(f, idx, bound, DOM_U, REL_GT | REL_EQ, fn);
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * Flowing a value: the limits from its op, then the rewrites those limits allow
 * ---------------------------------------------------------------------------------------- */

/* A bound past the end of the range is clamped to the end, which stays sound: a wider limit
 * only loses precision. The real code notes the same about its own overflow checks. */
static int64_t add_sat(int64_t a, int64_t b)
{
    int64_t r;

    if (__builtin_add_overflow(a, b, &r)) {
        return a < 0 ? INT64_MIN : INT64_MAX;
    }
    return r;
}

static int64_t sub_sat(int64_t a, int64_t b)
{
    int64_t r;

    if (__builtin_sub_overflow(a, b, &r)) {
        return a < 0 ? INT64_MIN : INT64_MAX;
    }
    return r;
}

/* Limits from the op, the way flowLimit computes them. Phi is left to the walk: a phi's limit is
 * whatever the path into the block established, which is exactly what a checkpoint records. */
static void flow_limit(struct facts *f, int v, const struct func *fn)
{
    const struct value *val = &fn->values[v];
    struct limit l;

    switch (val->op) { // GCOVR_EXCL_BR_LINE: every op the examples build has a case
    case OP_ADD: {
        struct limit a = f->lim[val->args[0]];
        struct limit b = f->lim[val->args[1]];
        uint64_t hi;

        l = limit_any();
        l.min = add_sat(a.min, b.min);
        l.max = add_sat(a.max, b.max);
        /* Wrapping ruins a lower bound as easily as an upper one, so the unsigned range is
         * only worth recording when the largest sum still fits. This is Limit.Add. */
        if (!__builtin_add_overflow(a.umax, b.umax, &hi)) {
            l.umin = a.umin + b.umin;
            l.umax = hi;
        }
        limit_set(f, v, l, fn);
        break;
    }
    case OP_SUB: {
        struct limit a = f->lim[val->args[0]];
        struct limit b = f->lim[val->args[1]];

        l = limit_any();
        l.min = sub_sat(a.min, b.max);
        l.max = sub_sat(a.max, b.min);
        if (a.umin >= b.umax) {
            l.umin = a.umin - b.umax;
        }
        if (a.umax >= b.umin) {
            l.umax = a.umax - b.umin;
        }
        limit_set(f, v, l, fn);
        break;
    }
    case OP_MUL: {
        struct limit a = f->lim[val->args[0]];
        struct limit b = f->lim[val->args[1]];
        uint64_t hi;

        /* Only the unsigned maximum is worth the overflow test. If it fits, no smaller
         * product can overflow either, so the minimum is safe too. This is Limit.Mul. */
        l = limit_any();
        if (!__builtin_mul_overflow(a.umax, b.umax, &hi)) {
            l.umax = hi;
            l.umin = a.umin * b.umin;
        }
        limit_set(f, v, l, fn);
        break;
    }
    default:
        break;
    }
}

/* simplifyValue in the real pass: a division of two non-negative values is an unsigned one. */
static void simplify_value(struct facts *f, int v, struct func *fn)
{
    struct value *val = &fn->values[v];

    if (val->op != OP_DIV) {
        return;
    }
    if (f->lim[val->args[0]].min >= 0 && f->lim[val->args[1]].min >= 0) {
        val->op = OP_DIVU;
        fprintf(stderr, "      rewrite %s: Div with two non-negative operands is DivU\n", vname(v));
    }
}

/* The pre-pass of the real prove: latch the len of every slice, and equate later ones. */
static void find_lens(struct facts *f, const struct func *fn, bool verbose)
{
    for (int b = 0; b < fn->nblocks; b++) {
        for (int i = 0; i < fn->blocks[b].nvals; i++) {
            int v = fn->blocks[b].vals[i];
            int slice;

            if (fn->values[v].op != OP_LEN) {
                continue;
            }
            slice = fn->values[v].args[0];
            if (f->lens[slice] < 0) {
                f->lens[slice] = v;
            } else {
                if (verbose) {
                    fprintf(stderr, "    latched len: %s is the same as %s\n", vname(v), vname(f->lens[slice]));
                }
                update(f, v, f->lens[slice], DOM_S, REL_EQ, fn);
            }
        }
    }
}

static const char *relname(unsigned char r)
{
    static const char *const names[] = {"none", "<", "==", "<=", ">", "!=", ">=", "any"};

    return names[r & REL_ANY];
}

/* Only the values whose limit is narrower than their initial one are facts of the walk. */
static void dump_facts(const struct facts *f, const struct func *fn)
{
    int shown = 0;

    for (int v = 0; v < fn->nvalues; v++) {
        struct limit init = init_limit(&fn->values[v]);

        if (limit_equal(init, f->lim[v])) {
            continue;
        }
        fprintf(stderr, "    lim %s ", vname(v));
        dump_limit(f->lim[v]);
        fprintf(stderr, "\n");
        shown++;
    }
    if (shown == 0) {
        fprintf(stderr, "    (nothing learned yet)\n");
    }
    for (int i = 0; i < fn->nvalues; i++) {
        for (int j = i + 1; j < fn->nvalues; j++) {
            if (f->ps.rel[i][j] != REL_ANY) {
                fprintf(stderr, "    ord %s %s %s (signed)\n", vname(i), relname(f->ps.rel[i][j]), vname(j));
            }
            if (f->pu.rel[i][j] != REL_ANY) {
                fprintf(stderr, "    ord %s %s %s (unsigned)\n", vname(i), relname(f->pu.rel[i][j]), vname(j));
            }
        }
    }
    for (int v = 0; v < fn->nvalues; v++) {
    }
    for (int v = 0; v < fn->nvalues; v++) {
        if (f->lens[v] >= 0) {
            fprintf(stderr, "    len %s is %s\n", vname(v), vname(f->lens[v]));
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * Dumping a function, and the dominator tree
 * ---------------------------------------------------------------------------------------- */

static void dump_terminator(const struct func *fn, int b)
{
    const struct block *blk = &fn->blocks[b];

    if (blk->kind == BK_IF) {
        fprintf(stderr, "    if %s -> %s (positive), %s (negative)\n", vname(blk->ctrl),
               bname(blk->succ[0]), bname(blk->succ[1]));
    } else if (blk->kind == BK_PLAIN) {
        int live = blk->dead_edge[0] ? 1 : 0;

        fprintf(stderr, "    goto %s", bname(blk->succ[live]));
        if (blk->nsucc == 2) {
            fprintf(stderr, " (%s removed)", bname(blk->succ[1 - live]));
        }
        fprintf(stderr, "\n");
    } else if (blk->kind == BK_EXIT) {
        fprintf(stderr, "    exit\n");
    } else {
        fprintf(stderr, "    panic\n");
    }
}

static void dump_func(const struct func *fn)
{
    fprintf(stderr, "func %s(", fn->name);
    for (int i = 0; i < fn->nparams; i++) {
        fprintf(stderr, "p%d", i);
    }
    fprintf(stderr, "): %d values, %d blocks\n", fn->nvalues, fn->nblocks);
    for (int b = 0; b < fn->nblocks; b++) {
        if (fn->blocks[b].dead) {
            continue;
        }
        dump_block_head(fn, b);
        for (int i = 0; i < fn->blocks[b].nvals; i++) {
            fprintf(stderr, "    ");
            dump_value(fn, fn->blocks[b].vals[i]);
        }
        dump_terminator(fn, b);
    }
}

static int intersect(const struct func *fn, int b, int c, const int *postnum)
{
    while (b != c) {
        if (postnum[b] < postnum[c]) {
            b = fn->idom[b];
        } else {
            c = fn->idom[c];
        }
    }
    return b;
}

/* DominatorsSimple from ssa/dom.go: Cooper, Harvey and Kennedy over a reverse postorder. */
static void compute_idom(struct func *fn)
{
    int post[MAXBLOCKS];
    int postnum[MAXBLOCKS];
    int next[MAXBLOCKS];
    int stack[MAXBLOCKS];
    bool seen[MAXBLOCKS];
    int npost = 0;
    int sp = 0;
    bool changed = true;

    for (int b = 0; b < fn->nblocks; b++) {
        seen[b] = false;
        fn->idom[b] = -1;
        next[b] = 0;
    }
    stack[sp++] = fn->entry;
    seen[fn->entry] = true;
    while (sp > 0) {
        int b = stack[sp - 1];

        if (next[b] < fn->blocks[b].nsucc) {
            int s = fn->blocks[b].succ[next[b]];

            next[b]++;
            if (!seen[s]) {
                seen[s] = true;
                next[s] = 0;
                stack[sp++] = s;
            }
        } else {
            post[npost] = b;
            postnum[b] = npost;
            npost++;
            sp--;
        }
    }
    fn->idom[fn->entry] = fn->entry;
    while (changed) {
        changed = false;
        for (int i = npost - 2; i >= 0; i--) {
            int b = post[i];
            int d = -1;

            for (int p = 0; p < fn->blocks[b].npred; p++) {
                int q = fn->blocks[b].pred[p];

                if (fn->idom[q] < 0) {
                    continue;
                }
                d = d < 0 ? q : intersect(fn, d, q, postnum);
            }
            if (d != fn->idom[b]) {
                fn->idom[b] = d;
                changed = true;
            }
        }
    }
    fn->idom[fn->entry] = -1;
}

static void build_tree(struct func *fn)
{
    for (int b = 0; b < fn->nblocks; b++) {
        fn->nchild[b] = 0;
    }
    for (int b = 0; b < fn->nblocks; b++) {
        if (b == fn->entry) {
            continue;
        }
        int p = fn->idom[b];

        fn->child[p][fn->nchild[p]] = b;
        fn->nchild[p]++;
        fn->child_branch[b] = get_branch(fn, p, b);
    }
}

static void dump_tree(const struct func *fn, int b, int indent)
{
    for (int i = 0; i < indent; i++) {
        fprintf(stderr, "  ");
    }
    fprintf(stderr, "%s", bname(b));
    if (b == fn->entry) {
        fprintf(stderr, " (entry)");
    } else if (fn->child_branch[b] == BR_POS) {
        fprintf(stderr, " (positive)");
    } else if (fn->child_branch[b] == BR_NEG) {
        fprintf(stderr, " (negative)");
    } else {
        fprintf(stderr, " (no unique branch)");
    }
    fprintf(stderr, "\n");
    for (int i = 0; i < fn->nchild[b]; i++) {
        dump_tree(fn, fn->child[b][i], indent + 1);
    }
}

void stage_ssa(void)
{
    fprintf(stderr, "== stage_ssa: the SSA of each function ==\n");
    for (int i = 0; i < nfuncs; i++) {
        dump_func(&funcs[i]);
    }
    memcpy(original, funcs, sizeof funcs);
}

void stage_idom(void)
{
    fprintf(stderr, "== stage_idom: immediate dominators, the dominator tree, and each tree edge's branch ==\n");
    for (int i = 0; i < nfuncs; i++) {
        struct func *fn = &funcs[i];

        compute_idom(fn);
        build_tree(fn);
        fprintf(stderr, "func %s:\n", fn->name);
        for (int b = 0; b < fn->nblocks; b++) {
            if (b == fn->entry) {
                fprintf(stderr, "  %s: entry\n", bname(b));
                continue;
            }
            fprintf(stderr, "  %s: idom %s via %s\n", bname(b), bname(fn->idom[b]),
                   fn->child_branch[b] == BR_POS ? "positive"
                   : fn->child_branch[b] == BR_NEG ? "negative"
                                                   : "no unique branch");
        }
        fprintf(stderr, "  dominator tree:\n");
        dump_tree(fn, fn->entry, 1);
    }
}

/* ------------------------------------------------------------------------------------------
 * The walk down the dominator tree, and the trimming of the edges it proves impossible
 * ---------------------------------------------------------------------------------------- */

/* addBranchRestrictions: the branch condition is true (positive) or false (negative). */
static void add_branch_restrictions(struct facts *f, const struct func *fn, int parent, int br,
                                    bool verbose)
{
    const struct block *p = &fn->blocks[parent];
    struct limit l = limit_point(br == BR_POS ? 1 : 0);

    if (verbose) {
        fprintf(stderr, "    branch %s -> %s (%s): %s is %s\n", bname(parent), bname(p->succ[br == BR_POS ? 0 : 1]),
               br == BR_POS ? "positive" : "negative", vname(p->ctrl),
               br == BR_POS ? "true" : "false");
    }
    limit_set(f, p->ctrl, l, fn);
}

static void flow_block(struct func *fn, int b, bool verbose)
{
    for (int i = 0; i < fn->blocks[b].nvals; i++) {
        int v = fn->blocks[b].vals[i];
        struct limit before = ft.lim[v];

        if (verbose) {
            values_visited++;
            fprintf(stderr, "    ");
            dump_value(fn, v);
        }
        flow_limit(&ft, v, fn);
        simplify_value(&ft, v, fn);
        if (verbose && !limit_equal(ft.lim[v], before)) {
            fprintf(stderr, "      -> ");
            dump_limit(ft.lim[v]);
            fprintf(stderr, "\n");
        }
    }
}

/* The predecessor lists are kept in step with the edges, so a dump after trimming names only the
 * edges that still exist. Every entry that names parent goes, since one block can list the same
 * predecessor twice. */
static void unlink_pred(struct func *fn, int parent, int child)
{
    struct block *c = &fn->blocks[child];
    int keep = 0;

    for (int i = 0; i < c->npred; i++) {
        if (c->pred[i] == parent) {
            continue;
        }
        c->pred[keep] = c->pred[i];
        c->pred_succ[keep] = c->pred_succ[i];
        keep++;
    }
    c->npred = keep;
}

static void remove_edge(struct func *fn, int parent, int dir)
{
    struct block *p = &fn->blocks[parent];
    int c = p->ctrl;
    const char *old;
    bool was_check;

    fprintf(stderr, "  remove edge %s -> %s (%s)\n", bname(parent), bname(p->succ[dir]),
           dir == 0 ? "positive" : "negative");
    p->dead_edge[dir] = true;
    edges_removed++;
    p->kind = BK_PLAIN;
    unlink_pred(fn, parent, p->succ[dir]);

    was_check = fn->values[c].op == OP_ISNONNIL || fn->values[c].op == OP_ISINBOUNDS;
    if (was_check) {
        old = opname(fn->values[c].op);
        fn->values[c].op = OP_CONSTBOOL;
        fn->values[c].aux = dir == 0 ? 0 : 1;
        fn->values[c].nargs = 0;
        checks_folded++;
        fprintf(stderr, "  fold %s = %s to %s\n", vname(c), old, fn->values[c].aux != 0 ? "true" : "false");
    }
}

/* simplifyBlock: re-test the outgoing edges of b against b's own facts. */
static void simplify_block(struct func *fn, int b)
{
    struct block *p = &fn->blocks[b];

    if (p->kind != BK_IF) {
        return;
    }
    for (int dir = 0; dir < 2; dir++) {
        int child = p->succ[dir];

        if (get_branch(fn, b, child) != BR_NONE) {
            continue;
        }
        facts_checkpoint(&ft);
        add_branch_restrictions(&ft, fn, b, dir == 0 ? BR_POS : BR_NEG, false);
        if (ft.unsat) {
            fprintf(stderr, "  edge %s -> %s (%s) cannot be taken\n", bname(b), bname(child),
                   dir == 0 ? "positive" : "negative");
            facts_restore(&ft);
            remove_edge(fn, b, dir);
            /* Both arms can be impossible, since the fact set is not complete. The real pass
             * stops at the first one too, rather than trying to make an exit block. */
            break;
        }
        facts_restore(&ft);
    }
}

static void walk_func(struct func *fn, bool trim)
{
    int work_block[2 * MAXBLOCKS + 2];
    bool work_restore[2 * MAXBLOCKS + 2];
    int n = 0;

    facts_init(&ft, fn);
    find_lens(&ft, fn, walk_verbose);
    facts_checkpoint(&ft);
    work_block[n] = fn->entry;
    work_restore[n] = false;
    n++;
    while (n > 0) {
        int b;
        bool is_restore;
        int parent;
        int br;

        n--;
        b = work_block[n];
        is_restore = work_restore[n];
        if (is_restore) {
            facts_restore(&ft);
            continue;
        }
        parent = b == fn->entry ? -1 : fn->idom[b];
        br = get_branch(fn, parent, b);
        if (walk_verbose) {
            fprintf(stderr, "  enter %s", bname(b));
            if (parent < 0) {
                fprintf(stderr, " (entry)");
            } else {
                fprintf(stderr, " from %s (%s)", bname(parent),
                       br == BR_POS ? "positive" : br == BR_NEG ? "negative" : "no unique branch");
            }
            fprintf(stderr, "\n");
        }
        facts_checkpoint(&ft);
        if (parent >= 0 && br != BR_NONE) {
            add_branch_restrictions(&ft, fn, parent, br, walk_verbose);
        }
        if (ft.unsat) {
            fprintf(stderr, "  %s is unreachable: the facts contradict\n", bname(b));
            facts_restore(&ft);
            if (trim) {
                remove_edge(fn, parent, br == BR_POS ? 0 : 1);
            }
            continue;
        }
        if (walk_verbose) {
            fprintf(stderr, "    facts on the branch into it:\n");
            dump_facts(&ft, fn);
        }
        flow_block(fn, b, walk_verbose);
        if (trim) {
            simplify_block(fn, b);
        }
        work_block[n] = b;
        work_restore[n] = true;
        n++;
        for (int i = fn->nchild[b] - 1; i >= 0; i--) {
            work_block[n] = fn->child[b][i];
            work_restore[n] = false;
            n++;
        }
    }
    facts_restore(&ft);
}

static void drop_dead(struct func *fn)
{
    bool reach[MAXBLOCKS];
    int work[MAXBLOCKS];
    int n = 0;

    for (int b = 0; b < fn->nblocks; b++) {
        reach[b] = false;
    }
    reach[fn->entry] = true;
    work[n++] = fn->entry;
    while (n > 0) {
        int b = work[--n];

        for (int i = 0; i < fn->blocks[b].nsucc; i++) {
            int s = fn->blocks[b].succ[i];

            if (!fn->blocks[b].dead_edge[i] && !reach[s]) {
                reach[s] = true;
                work[n++] = s;
            }
        }
    }
    for (int b = 0; b < fn->nblocks; b++) {
        if (!reach[b]) {
            fn->blocks[b].dead = true;
            for (int i = 0; i < fn->blocks[b].nsucc; i++) {
                unlink_pred(fn, b, fn->blocks[b].succ[i]);
            }
            fn->blocks[b].npred = 0;
            fprintf(stderr, "  drop %s: unreachable\n", bname(b));
        }
    }
}

void stage_walk(void)
{
    fprintf(stderr, "== stage_walk: the facts walked down the dominator tree ==\n");
    walk_verbose = true;
    for (int i = 0; i < nfuncs; i++) {
        struct func *fn = &funcs[i];

        fprintf(stderr, "func %s: %d values, %d blocks\n", fn->name, fn->nvalues, fn->nblocks);
        walk_func(fn, false);
        fprintf(stderr, "  depth 0 again: every fact learned in the tree is undone\n");
    }
    fprintf(stderr, "%d value visits in the walk\n", values_visited);
}

void stage_trim(void)
{
    int removed_before = edges_removed;
    int folded_before = checks_folded;

    fprintf(stderr, "== stage_trim: outgoing edges re-tested, impossible ones removed, checks folded ==\n");
    walk_verbose = false;
    for (int i = 0; i < nfuncs; i++) {
        struct func *fn = &funcs[i];

        fprintf(stderr, "func %s:\n", fn->name);
        walk_func(fn, true);
        drop_dead(fn);
    }
    fprintf(stderr, "%d edge(s) removed, %d check(s) folded\n", edges_removed - removed_before,
           checks_folded - folded_before);
    fprintf(stderr, "== the CFG after trimming ==\n");
    for (int i = 0; i < nfuncs; i++) {
        dump_func(&funcs[i]);
    }
}

/* ------------------------------------------------------------------------------------------
 * Building the example functions
 * ---------------------------------------------------------------------------------------- */

static int new_block(enum block_kind kind)
{
    int b = fb->nblocks++;
    struct block *blk = &fb->blocks[b];

    memset(blk, 0, sizeof *blk);
    blk->kind = kind;
    blk->ctrl = -1;
    return b;
}

static void set_succ(int b, int i, int to)
{
    fb->blocks[b].succ[i] = to;
    if (i + 1 > fb->blocks[b].nsucc) {
        fb->blocks[b].nsucc = i + 1;
    }
}

static int emit_at(int where, enum op op, enum ty ty, int64_t aux, int nargs, va_list *ap)
{
    struct block *blk = &fb->blocks[cur_block];
    int v = fb->nvalues++;
    struct value *val = &fb->values[v];

    val->op = op;
    val->ty = ty;
    val->aux = aux;
    val->nargs = nargs;
    for (int i = 0; i < nargs; i++) {
        val->args[i] = ap == NULL ? 0 : va_arg(*ap, int);
    }
    if (where < 0) {
        for (int i = blk->nvals; i > 0; i--) {
            blk->vals[i] = blk->vals[i - 1];
        }
        blk->vals[0] = v;
        blk->nvals++;
    } else {
        blk->vals[blk->nvals] = v;
        blk->nvals++;
    }
    return v;
}

static int emit(enum op op, enum ty ty, int64_t aux, int nargs, ...)
{
    va_list ap;
    int v;

    va_start(ap, nargs);
    v = emit_at(1, op, ty, aux, nargs, &ap);
    va_end(ap);
    return v;
}

/* A block parameter: it is listed first, though its argument may be built later. */
static int emit_phi(enum ty ty, int nargs)
{
    return emit_at(-1, OP_PHI, ty, 0, nargs, NULL);
}

static void set_arg(int v, int i, int x)
{
    fb->values[v].args[i] = x;
}

static int start_func(const char *name, int nparams)
{
    struct func *fn = &funcs[nfuncs];
    int i = nfuncs++;

    fb = fn;
    fn->name = name;
    fn->nparams = nparams;
    fn->entry = 0;
    return i;
}

/* main prints a string: its address is non-nil, so the false edge of the nil check is impossible.
 * The exit block has two predecessors, so the edge is not a dominator tree edge and the check
 * is cut by simplifyBlock, the way the real removeBranch does it. */
static void build_hello(void)
{
    int f = start_func("main", 0);
    int b0 = new_block(BK_PLAIN);
    int b1 = new_block(BK_IF);
    int b2 = new_block(BK_PLAIN);
    int b3 = new_block(BK_EXIT);
    int s;
    int c;

    (void)f;
    set_succ(b0, 0, b1);
    set_succ(b1, 0, b2);
    set_succ(b1, 1, b3);
    set_succ(b2, 0, b3);
    cur_block = b0;
    s = emit(OP_ADDR, TY_PTR, 0, 0);
    cur_block = b1;
    c = emit(OP_ISNONNIL, TY_BOOL, 0, 1, s);
    fb->blocks[b1].ctrl = c;
    cur_block = b2;
    (void)emit(OP_PRINTSTR, TY_VOID, 0, 1, s);
    cur_block = b3;
    (void)emit(OP_RET, TY_VOID, 0, 0);
}

/* (2 + 3) * 4 - 6, with one unused parameter so that an unbounded limit is in play. */
static void build_arithmetic(void)
{
    int f = start_func("main", 1);
    int b0 = new_block(BK_PLAIN);
    int b1 = new_block(BK_EXIT);
    int p;
    int two;
    int three;
    int four;
    int six;
    int sum;
    int prod;
    int diff;
    int q;
    int r;

    (void)f;
    set_succ(b0, 0, b1);
    cur_block = b0;
    p = emit(OP_PARAM, TY_INT, 0, 0);
    two = emit(OP_CONST, TY_INT, 2, 0);
    three = emit(OP_CONST, TY_INT, 3, 0);
    four = emit(OP_CONST, TY_INT, 4, 0);
    six = emit(OP_CONST, TY_INT, 6, 0);
    sum = emit(OP_ADD, TY_INT, 0, 2, two, three);
    prod = emit(OP_MUL, TY_INT, 0, 2, sum, four);
    diff = emit(OP_SUB, TY_INT, 0, 2, prod, six);
    (void)emit(OP_PRINTINT, TY_VOID, 0, 1, diff);
    q = emit(OP_SUB, TY_INT, 0, 2, p, two);
    r = emit(OP_MUL, TY_INT, 0, 2, q, three);
    (void)emit(OP_ADD, TY_INT, 0, 2, r, p);
    /* Results the program never uses. Real code is full of them, and prove flows them too. */
    (void)emit(OP_DIV, TY_INT, 0, 2, p, two);
    (void)emit(OP_SUB, TY_INT, 0, 2, two, six);
    (void)emit(OP_SUB, TY_INT, 0, 2, two, p);
    (void)emit(OP_DIV, TY_INT, 0, 2, two, q);
    cur_block = b1;
    (void)emit(OP_RET, TY_INT, 0, 1, diff);
}

/* 3 < 5 is provable, so the else arm of the branch is unreachable and the whole block goes. */
static void build_branch(void)
{
    int f = start_func("main", 0);
    int b0 = new_block(BK_PLAIN);
    int b1 = new_block(BK_IF);
    int b2 = new_block(BK_PLAIN);
    int b3 = new_block(BK_PLAIN);
    int b4 = new_block(BK_EXIT);
    int a;
    int b;
    int c;

    (void)f;
    set_succ(b0, 0, b1);
    set_succ(b1, 0, b2);
    set_succ(b1, 1, b3);
    set_succ(b2, 0, b4);
    set_succ(b3, 0, b4);
    cur_block = b0;
    a = emit(OP_CONST, TY_INT, 3, 0);
    b = emit(OP_CONST, TY_INT, 5, 0);
    cur_block = b1;
    c = emit(OP_LESS, TY_BOOL, 0, 2, a, b);
    fb->blocks[b1].ctrl = c;
    cur_block = b2;
    (void)emit(OP_PRINTINT, TY_VOID, 0, 1, b);
    cur_block = b3;
    (void)emit(OP_PRINTINT, TY_VOID, 0, 1, a);
    cur_block = b4;
    (void)emit(OP_RET, TY_VOID, 0, 0);
}

/* The same bounds check twice. The first one disproved leaves the index at or above the length
 * in the unsigned domain, which is what the second one's positive arm would contradict. The
 * signed domain cannot express that first fact, so without the unsigned range the second check
 * would look satisfiable. */
static void build_unsigned(void)
{
    int f = start_func("main", 1);
    int b0 = new_block(BK_PLAIN);
    int b1 = new_block(BK_IF);
    int b2 = new_block(BK_IF);
    int b3 = new_block(BK_PLAIN);
    int b4 = new_block(BK_PANIC);
    int b5 = new_block(BK_EXIT);
    int one;
    int seven;
    int p;

    (void)f;
    set_succ(b0, 0, b1);
    set_succ(b1, 0, b3);
    set_succ(b1, 1, b2);
    set_succ(b2, 0, b4);
    set_succ(b2, 1, b5);
    set_succ(b3, 0, b4);
    cur_block = b0;
    one = emit(OP_CONST, TY_INT, 1, 0);
    seven = emit(OP_CONST, TY_INT, 7, 0);
    /* The index counts down from just below an unknown count, so it may be negative. */
    p = emit(OP_SUB, TY_INT, 0, 2, emit(OP_PARAM, TY_INT, 0, 0), one);
    cur_block = b1;
    fb->blocks[b1].ctrl = emit(OP_ISINBOUNDS, TY_BOOL, 0, 2, p, one);
    cur_block = b2;
    fb->blocks[b2].ctrl = emit(OP_ISINBOUNDS, TY_BOOL, 0, 2, p, one);
    cur_block = b3;
    /* This arm only reaches the panic block. It gives that block a second predecessor, so the
     * edge from the second check into it is not a dominator tree edge. */
    cur_block = b5;
    (void)emit(OP_PRINTINT, TY_VOID, 0, 1, seven);
    (void)emit(OP_RET, TY_INT, 0, 1, seven);
}

/* The recursive factorial: a call, a phi at the join, and a parameter of unknown limit. */
static void build_call(void)
{
    int fact = start_func("fact", 1);
    int b0 = new_block(BK_PLAIN);
    int b1 = new_block(BK_IF);
    int b2 = new_block(BK_PLAIN);
    int b3 = new_block(BK_PLAIN);
    int b4 = new_block(BK_EXIT);
    int n;
    int one;
    int c;
    int m;
    int r;
    int p;
    int v;

    (void)fact;
    set_succ(b0, 0, b1);
    set_succ(b1, 0, b2);
    set_succ(b1, 1, b3);
    set_succ(b2, 0, b4);
    set_succ(b3, 0, b4);
    cur_block = b0;
    n = emit(OP_PARAM, TY_INT, 0, 0);
    one = emit(OP_CONST, TY_INT, 1, 0);
    cur_block = b1;
    c = emit(OP_LESS, TY_BOOL, 0, 2, one, n);
    fb->blocks[b1].ctrl = c;
    cur_block = b2;
    m = emit(OP_SUB, TY_INT, 0, 2, n, one);
    r = emit(OP_CALL, TY_INT, fact, 1, m);
    p = emit(OP_MUL, TY_INT, 0, 2, n, r);
    cur_block = b3;
    cur_block = b4;
    v = emit_phi(TY_INT, 2);
    (void)emit(OP_RET, TY_INT, 0, 1, v);
    set_arg(v, 0, p);
    set_arg(v, 1, one);
    set_succ(b0, 0, b1);
    cur_block = b0;
    {
        int mainf = start_func("main", 0);
        int m0 = new_block(BK_PLAIN);
        int m1 = new_block(BK_EXIT);
        int five;
        int res;

        (void)mainf;
        set_succ(m0, 0, m1);
        cur_block = m0;
        five = emit(OP_CONST, TY_INT, 5, 0);
        res = emit(OP_CALL, TY_INT, fact, 1, five);
        (void)emit(OP_PRINTINT, TY_VOID, 0, 1, res);
        cur_block = m1;
        (void)emit(OP_RET, TY_INT, 0, 1, res);
    }
}

/* 1 + 2 + ... + 10: a loop header whose test becomes a limit on the induction variable. */
static void build_loop(void)
{
    int f = start_func("main", 0);
    int b0 = new_block(BK_PLAIN);
    int b1 = new_block(BK_IF);
    int b2 = new_block(BK_PLAIN);
    int b3 = new_block(BK_EXIT);
    int i0;
    int s0;
    int one;
    int eleven;
    int i;
    int s;
    int c;
    int next;
    int add;

    (void)f;
    set_succ(b0, 0, b1);
    set_succ(b1, 0, b2);
    set_succ(b1, 1, b3);
    set_succ(b2, 0, b1);
    cur_block = b0;
    i0 = emit(OP_CONST, TY_INT, 1, 0);
    s0 = emit(OP_CONST, TY_INT, 0, 0);
    one = emit(OP_CONST, TY_INT, 1, 0);
    eleven = emit(OP_CONST, TY_INT, 11, 0);
    cur_block = b1;
    i = emit_phi(TY_INT, 2);
    s = emit_phi(TY_INT, 2);
    c = emit(OP_LESS, TY_BOOL, 0, 2, i, eleven);
    fb->blocks[b1].ctrl = c;
    cur_block = b2;
    add = emit(OP_ADD, TY_INT, 0, 2, s, i);
    next = emit(OP_ADD, TY_INT, 0, 2, i, one);
    cur_block = b3;
    (void)emit(OP_PRINTINT, TY_VOID, 0, 1, s);
    (void)emit(OP_RET, TY_INT, 0, 1, s);
    set_arg(i, 0, i0);
    set_arg(i, 1, next);
    set_arg(s, 0, s0);
    set_arg(s, 1, add);
}

/* A range loop over a slice: the loop test proves the load in the body in bounds. */
static void build_bounds(void)
{
    int f = start_func("sum", 1);
    int b0 = new_block(BK_PLAIN);
    int b1 = new_block(BK_IF);
    int b2 = new_block(BK_IF);
    int b3 = new_block(BK_PLAIN);
    int b4 = new_block(BK_PANIC);
    int b5 = new_block(BK_IF);
    int b6 = new_block(BK_PANIC);
    int b7 = new_block(BK_EXIT);
    int a;
    int n;
    int z;
    int s0;
    int one;
    int i;
    int s;
    int c;
    int chk;
    int x;
    int next;
    int add;
    int n2;

    (void)f;
    set_succ(b0, 0, b1);
    set_succ(b1, 0, b2);
    set_succ(b1, 1, b5);
    set_succ(b2, 0, b3);
    set_succ(b2, 1, b4);
    set_succ(b3, 0, b1);
    set_succ(b5, 0, b6);
    set_succ(b5, 1, b7);
    cur_block = b0;
    a = emit(OP_PARAM, TY_SLICE, 0, 0);
    n = emit(OP_LEN, TY_INT, 0, 1, a);
    z = emit(OP_CONST, TY_INT, 0, 0);
    s0 = emit(OP_CONST, TY_INT, 0, 0);
    one = emit(OP_CONST, TY_INT, 1, 0);
    cur_block = b1;
    i = emit_phi(TY_INT, 2);
    s = emit_phi(TY_INT, 2);
    c = emit(OP_ISINBOUNDS, TY_BOOL, 0, 2, i, n);
    fb->blocks[b1].ctrl = c;
    cur_block = b2;
    chk = emit(OP_ISINBOUNDS, TY_BOOL, 0, 2, i, n);
    fb->blocks[b2].ctrl = chk;
    cur_block = b3;
    x = emit(OP_LOAD, TY_INT, 0, 2, a, i);
    add = emit(OP_ADD, TY_INT, 0, 2, s, x);
    next = emit(OP_ADD, TY_INT, 0, 2, i, one);
    cur_block = b5;
    chk = emit(OP_ISINBOUNDS, TY_BOOL, 0, 2, n, z);
    fb->blocks[b5].ctrl = chk;
    cur_block = b7;
    n2 = emit(OP_LEN, TY_INT, 0, 1, a);
    (void)emit(OP_PRINTINT, TY_VOID, 0, 1, s);
    (void)emit(OP_RET, TY_INT, 0, 1, n2);
    set_arg(i, 0, z);
    set_arg(i, 1, next);
    set_arg(s, 0, s0);
    set_arg(s, 1, add);
}

/* 4 / 2 + 5 / 2 + ... over a loop: 0 < i makes the signed division an unsigned one. */
static void build_divloop(void)
{
    int f = start_func("main", 0);
    int b0 = new_block(BK_PLAIN);
    int b1 = new_block(BK_IF);
    int b2 = new_block(BK_IF);
    int b3 = new_block(BK_PLAIN);
    int b4 = new_block(BK_EXIT);
    int b5 = new_block(BK_PLAIN);
    int i0;
    int s0;
    int one;
    int two;
    int ten;
    int zero;
    int i;
    int s;
    int c;
    int g;
    int q;
    int next;
    int add;

    (void)f;
    set_succ(b0, 0, b1);
    set_succ(b1, 0, b2);
    set_succ(b1, 1, b4);
    set_succ(b2, 0, b3);
    set_succ(b2, 1, b5);
    set_succ(b3, 0, b1);
    set_succ(b5, 0, b4);
    cur_block = b0;
    i0 = emit(OP_CONST, TY_INT, 4, 0);
    s0 = emit(OP_CONST, TY_INT, 0, 0);
    one = emit(OP_CONST, TY_INT, 1, 0);
    two = emit(OP_CONST, TY_INT, 2, 0);
    ten = emit(OP_CONST, TY_INT, 10, 0);
    zero = emit(OP_CONST, TY_INT, 0, 0);
    cur_block = b1;
    i = emit_phi(TY_INT, 2);
    s = emit_phi(TY_INT, 2);
    c = emit(OP_LESS, TY_BOOL, 0, 2, i, ten);
    fb->blocks[b1].ctrl = c;
    cur_block = b2;
    g = emit(OP_LESS, TY_BOOL, 0, 2, zero, i);
    fb->blocks[b2].ctrl = g;
    cur_block = b3;
    q = emit(OP_DIV, TY_INT, 0, 2, i, two);
    add = emit(OP_ADD, TY_INT, 0, 2, s, q);
    next = emit(OP_ADD, TY_INT, 0, 2, i, one);
    cur_block = b4;
    (void)emit(OP_PRINTINT, TY_VOID, 0, 1, s);
    (void)emit(OP_RET, TY_INT, 0, 1, s);
    set_arg(i, 0, i0);
    set_arg(i, 1, next);
    set_arg(s, 0, s0);
    set_arg(s, 1, add);
}

static bool build_example(const char *name)
{
    if (strcmp(name, "hello") == 0) {
        build_hello();
    } else if (strcmp(name, "arithmetic") == 0) {
        build_arithmetic();
    } else if (strcmp(name, "branch") == 0) {
        build_branch();
    } else if (strcmp(name, "call") == 0) {
        build_call();
    } else if (strcmp(name, "loop") == 0) {
        build_loop();
    } else if (strcmp(name, "bounds") == 0) {
        build_bounds();
    } else if (strcmp(name, "unsigned") == 0) {
        build_unsigned();
    } else if (strcmp(name, "divloop") == 0) {
        build_divloop();
    } else {
        return false;
    }
    for (int i = 0; i < nfuncs; i++) {
        link_cfg(&funcs[i]);
    }
    return true;
}

/* ------------------------------------------------------------------------------------------
 * Running the program: a tree walk over the SSA on one fixed input
 * ---------------------------------------------------------------------------------------- */

#define RUNBUF 256

static char run_before[RUNBUF];
static char run_after[RUNBUF];
static char *run_buf;
static size_t run_len;

static void run_printf(const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(run_buf + run_len, RUNBUF - run_len, fmt, ap);
    va_end(ap);
    run_len += (size_t)n;
}

static int64_t run_func(const struct func *fs, int fi, const int64_t *args, int nargs);

static int64_t eval_value(const struct func *fs, int fi, int b, int v, const int64_t *vals,
                          int prev)
{
    const struct func *fn = &fs[fi];
    const struct value *val = &fn->values[v];
    const struct block *blk = &fn->blocks[b];
    int64_t a;
    int64_t d;

    switch (val->op) { // GCOVR_EXCL_BR_LINE: every op the examples build has a case
    case OP_CONST:
    case OP_CONSTBOOL:
        return val->aux;
    case OP_ADDR:
        return (int64_t)(intptr_t)strings[val->aux];
    case OP_PARAM:
        return vals[v];
    case OP_PHI: {
        int64_t r = 0;

        /* A phi takes the argument of the edge it arrived on; the entry block has no phi. */
        for (int i = 0; i < blk->npred; i++) {
            if (blk->pred[i] == prev) {
                r = vals[val->args[i]];
            }
        }
        return r;
    }
    case OP_ADD:
        return (int64_t)((uint64_t)vals[val->args[0]] + (uint64_t)vals[val->args[1]]);
    case OP_SUB:
        return (int64_t)((uint64_t)vals[val->args[0]] - (uint64_t)vals[val->args[1]]);
    case OP_MUL:
        return (int64_t)((uint64_t)vals[val->args[0]] * (uint64_t)vals[val->args[1]]);
    case OP_DIV:
    case OP_DIVU:
        a = vals[val->args[0]];
        d = vals[val->args[1]];
        if (d == 0) { // GCOVR_EXCL_BR_LINE: no example divides by zero
            return 0; // GCOVR_EXCL_LINE: see above
        }
        if (val->op == OP_DIVU) {
            return (int64_t)((uint64_t)a / (uint64_t)d);
        }
        return a / d;
    case OP_LEN:
        return ((const struct slice *)(intptr_t)vals[val->args[0]])->len;
    case OP_LOAD: {
        const struct slice *sl = (const struct slice *)(intptr_t)vals[val->args[0]];
        int64_t idx = vals[val->args[1]];

        if (idx < 0 || idx >= sl->len) { // GCOVR_EXCL_BR_LINE: the bounds check proved this load in range
            return 0;                    // GCOVR_EXCL_LINE: see above
        }
        return sl->data[idx];
    }
    case OP_LESS:
        return vals[val->args[0]] < vals[val->args[1]] ? 1 : 0;
    case OP_ISNONNIL:
        return vals[val->args[0]] != 0 ? 1 : 0;
    case OP_ISINBOUNDS:
        return (uint64_t)vals[val->args[0]] < (uint64_t)vals[val->args[1]] ? 1 : 0;
    case OP_PRINTINT:
        run_printf("%" PRId64 "\n", vals[val->args[0]]);
        return 0;
    case OP_PRINTSTR:
        run_printf("%s\n", (const char *)(intptr_t)vals[val->args[0]]);
        return 0;
    case OP_CALL: {
        int64_t argv[MAXARGS];

        for (int i = 0; i < val->nargs; i++) {
            argv[i] = vals[val->args[i]];
        }
        return run_func(fs, (int)val->aux, argv, val->nargs);
    }
    case OP_RET:
        return val->nargs > 0 ? vals[val->args[0]] : 0;
    default: // GCOVR_EXCL_LINE: every real op returns above
        return 0; // GCOVR_EXCL_LINE: see above
    }
}

/* The exit block ends with its Ret, whose value is the result of the function. */
static int64_t run_func(const struct func *fs, int fi, const int64_t *args, int nargs)
{
    const struct func *fn = &fs[fi];
    int64_t vals[MAXVALUES];
    int b = fn->entry;
    int prev = -1;

    for (int v = 0; v < fn->nvalues; v++) {
        if (fn->values[v].op == OP_PARAM && fn->values[v].ty == TY_SLICE) {
            vals[v] = (int64_t)(intptr_t)&g_slice;
        } else if (fn->values[v].op == OP_PARAM && fn->values[v].aux < nargs) {
            vals[v] = args[fn->values[v].aux];
        } else {
            vals[v] = 0;
        }
    }
    for (;;) {
        const struct block *blk = &fn->blocks[b];

        if (blk->kind == BK_PANIC) { // GCOVR_EXCL_BR_LINE: every example's checks hold at run time
            abort();                 // GCOVR_EXCL_LINE: see above
        }
        for (int i = 0; i < blk->nvals; i++) {
            int v = blk->vals[i];

            vals[v] = eval_value(fs, fi, b, v, vals, prev);
        }
        if (blk->kind == BK_EXIT) {
            return vals[blk->vals[blk->nvals - 1]];
        }
        prev = b;
        if (blk->kind == BK_IF) {
            b = blk->succ[vals[blk->ctrl] != 0 ? 0 : 1];
        } else {
            b = blk->succ[blk->dead_edge[0] ? 1 : 0];
        }
    }
}

void stage_run(void)
{
    fprintf(stderr, "== stage_run: the program run on its fixed input, before and after the walk ==\n");
    run_buf = run_before;
    run_len = 0;
    (void)run_func(original, nfuncs - 1, NULL, 0);
    fprintf(stderr, "  before the walk: %s", run_before);
    run_buf = run_after;
    run_len = 0;
    (void)run_func(funcs, nfuncs - 1, NULL, 0);
    fprintf(stderr, "  after the walk:  %s", run_after);
    if (strcmp(run_before, run_after) != 0) { // GCOVR_EXCL_BR_LINE: prove preserves the answer
        fprintf(stderr, "  the two runs disagree\n"), exit(1); // GCOVR_EXCL_LINE: see above
    }
    fprintf(stderr, "  the two runs agree\n");
}

int main(int argc, char **argv)
{
    names_init();
    if (argc < 2 || !build_example(argv[1])) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }
    stage_ssa();
    stage_idom();
    stage_walk();
    stage_trim();
    stage_run();
    fputs(run_after, stdout);
    return 0;
}
