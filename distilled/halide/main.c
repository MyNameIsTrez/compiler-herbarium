/*
 * halide: a cut-down version of Halide's schedule-driven imaging pipeline.
 *
 * A Halide pipeline is two separate things. The algorithm is a graph of Funcs, each a pure
 * function from integer coordinates to a value, written only in terms of other Funcs and an
 * input image. The schedule says how that graph is run: which dimensions to split, in what order
 * to walk them, which to fuse, and therefore how large each intermediate buffer is. Neither the
 * algorithm nor the schedule says what the bounds of a stage are; the compiler derives those
 * backwards from the requested output region, through the stencil footprints of the calls and
 * through the rounding that a split introduces.
 *
 * This entry builds a small pipeline of that shape, infers the region every stage must compute,
 * synthesises one loop nest per stage from its schedule, allocates the intermediate buffers, and
 * then interprets the nests over a small input image. No machine code is generated.
 *
 * Usage: ./a.out <example> [code.bin]
 *   Prints the program's output on stdout and the form after each stage on stderr. The optional
 *   path is accepted and ignored, because this entry generates no machine code.
 *
 * Stages, in the order the entry runs them:
 *   stage_pipeline   the Funcs and their schedules: the functional half of the program
 *   stage_bounds     the region each stage must compute, inferred backwards from the output
 *   stage_loopnest   a loop nest per stage from the schedule, and the buffers it allocates
 *   stage_run        the nests interpreted over the input image, printing the output
 */
#include <stdio.h>
#include <string.h>

#define P(...) fprintf(stderr, __VA_ARGS__)

enum { DX = 0, DY = 1 };
enum { MAX_STAGES = 4, MAX_NODES = 128, MAX_DIMS = 4, MAX_EXT = 16 };

/* ------------------------------------------------------------------------------------------
 * Expressions. A Func body is a small pure expression tree over two coordinates and calls to
 * earlier stages at a constant offset. That is enough for pointwise stages and stencils, which
 * are the part of Halide this entry is about.
 * ---------------------------------------------------------------------------------------- */

enum expr_kind { E_CONST, E_VAR, E_CALL, E_ADD, E_SUB, E_MUL, E_DIV, E_LT, E_SELECT };

struct expr {
    enum expr_kind kind;
    int a, b, c;   /* children, -1 when absent */
    int value;     /* E_CONST */
    int var;       /* E_VAR: DX or DY */
    int stage;     /* E_CALL: which stage is read */
    int dx, dy;    /* E_CALL: constant offset from the caller's coordinates */
};

static struct expr nodes[MAX_NODES];
static int nnodes;

static int e_node(enum expr_kind kind, int a, int b, int c)
{
    struct expr *e = &nodes[nnodes];
    e->kind = kind;
    e->a = a;
    e->b = b;
    e->c = c;
    e->value = 0;
    e->var = DX;
    e->stage = 0;
    e->dx = 0;
    e->dy = 0;
    return nnodes++;
}

static int e_const(int v)
{
    int i = e_node(E_CONST, -1, -1, -1);
    nodes[i].value = v;
    return i;
}

static int e_var(int v)
{
    int i = e_node(E_VAR, -1, -1, -1);
    nodes[i].var = v;
    return i;
}

static int e_call(int stage, int dx, int dy)
{
    int i = e_node(E_CALL, -1, -1, -1);
    nodes[i].stage = stage;
    nodes[i].dx = dx;
    nodes[i].dy = dy;
    return i;
}

static int e_bin(enum expr_kind kind, int a, int b) { return e_node(kind, a, b, -1); }
static int e_add(int a, int b) { return e_bin(E_ADD, a, b); }
static int e_sub(int a, int b) { return e_bin(E_SUB, a, b); }
static int e_mul(int a, int b) { return e_bin(E_MUL, a, b); }
static int e_div(int a, int b) { return e_bin(E_DIV, a, b); }
static int e_lt(int a, int b) { return e_bin(E_LT, a, b); }
static int e_select(int c, int a, int b) { return e_node(E_SELECT, a, b, c); }

static const char *const varname[2] = {"x", "y"};

static void print_operand(int var, int offset)
{
    if (offset == 0) {
        P("%s", varname[var]);
    } else if (offset > 0) {
        P("%s + %d", varname[var], offset);
    } else {
        P("%s - %d", varname[var], -offset);
    }
}

/* ------------------------------------------------------------------------------------------
 * Regions, schedules and stages.
 * ---------------------------------------------------------------------------------------- */

struct region { int lo[2], hi[2]; };

enum dim_kind { L_UNSPLIT, L_OUTER, L_INNER };

struct dim {
    int var;
    enum dim_kind kind;
    int factor;
};

struct schedule {
    int ndims;
    struct dim dims[MAX_DIMS];
    int fused;   /* index of the outer half of a fused pair, or -1 */
};

struct stage {
    const char *name;
    int body;      /* expression index, -1 for an extern stage */
    int is_extern;
    struct schedule sched;
};

static const struct schedule default_schedule = {
    2,
    {{DY, L_UNSPLIT, 1}, {DX, L_UNSPLIT, 1}},
    -1,
};

/* Two 4x4 tiles per dimension, walked y-outer then x-outer. */
static const struct schedule split_schedule = {
    4,
    {{DY, L_OUTER, 4}, {DX, L_OUTER, 4}, {DX, L_INNER, 4}, {DY, L_INNER, 4}},
    -1,
};

/* The same order, with the two inner split loops fused into one. */
static const struct schedule tiled_schedule = {
    4,
    {{DY, L_OUTER, 4}, {DX, L_OUTER, 4}, {DX, L_INNER, 4}, {DY, L_INNER, 4}},
    2,
};

static const char *const dimname[2][3] = {
    {"x", "xo", "xi"},
    {"y", "yo", "yi"},
};

enum out_mode { OUT_ROWS, OUT_VALUE, OUT_CHECKSUM, OUT_TEXT };

enum example_id {
    EX_HELLO,
    EX_ARITHMETIC,
    EX_BRANCH,
    EX_CALL,
    EX_LOOP,
    EX_BLUR,
    EX_SCHEDULE,
};

struct example {
    const char *name;
    enum example_id id;
    enum out_mode mode;
    const char *text;
    struct region out;      /* the region the pipeline is asked to produce */
    int in_w, in_h;         /* the declared input buffer, in pixels */
    int in_x, in_y;         /* its minimum coordinate */
    int in_a, in_b, in_c;   /* in(x, y) = (a*x + b*y + c) % m */
    int in_m;
    int compare;            /* run the default schedule too and count the differences */
};

static const struct example examples[] = {
    {"hello", EX_HELLO, OUT_TEXT, "Hello, world!", {{0, 0}, {0, 0}}, 1, 1, 0, 0, 0, 0, 0, 1, 0},
    {"arithmetic", EX_ARITHMETIC, OUT_VALUE, NULL, {{0, 0}, {0, 0}}, 1, 1, 0, 0, 0, 0, 2, 100, 0},
    {"branch", EX_BRANCH, OUT_VALUE, NULL, {{0, 0}, {0, 0}}, 1, 1, 0, 0, 0, 0, 3, 100, 0},
    {"call", EX_CALL, OUT_VALUE, NULL, {{0, 0}, {0, 0}}, 1, 1, 0, 0, 0, 0, 3, 100, 0},
    {"loop", EX_LOOP, OUT_CHECKSUM, NULL, {{0, 0}, {9, 0}}, 1, 1, 0, 0, 0, 0, 0, 1, 0},
    {"blur", EX_BLUR, OUT_ROWS, NULL, {{0, 0}, {7, 7}}, 10, 10, -1, -1, 7, 3, 50, 10, 0},
    {"schedule", EX_SCHEDULE, OUT_ROWS, NULL, {{1, 1}, {6, 6}}, 12, 12, 0, 0, 3, 5, 0, 11, 1},
};

struct pipeline {
    const struct example *ex;
    struct stage stage[MAX_STAGES];
    int nstages;   /* includes the input image at index 0 */
    int in_minx, in_miny;
};

static struct pipeline pipe;

/* The buffers, indexed by coordinate minus the stage's base coordinate. */
static int buf[MAX_STAGES][MAX_EXT][MAX_EXT];

/* The computed region of the run in progress, for eval_expr and base_coord. */
static struct region g_comp[MAX_STAGES];

static int extent(const struct region *r, int v) { return r->hi[v] - r->lo[v] + 1; }

static int region_empty(const struct region *r) { return r->lo[0] > r->hi[0]; }

static void union_region(struct region *a, const struct region *b)
{
    if (region_empty(a)) {
        *a = *b;
        return;
    }
    for (int v = 0; v < 2; v++) {
        if (b->lo[v] < a->lo[v]) {
            a->lo[v] = b->lo[v];
        }
        if (b->hi[v] > a->hi[v]) {
            a->hi[v] = b->hi[v];
        }
    }
}

static int split_factor(const struct schedule *s, int var)
{
    for (int d = 0; d < s->ndims; d++) {
        if (s->dims[d].var == var && s->dims[d].kind == L_INNER) {
            return s->dims[d].factor;
        }
    }
    return 0;
}

static void round_region(const struct region *in, const struct schedule *s, struct region *out)
{
    *out = *in;
    for (int v = 0; v < 2; v++) {
        int f = split_factor(s, v);
        if (f > 1) {
            int ext = extent(out, v);
            int rounded = ((ext + f - 1) / f) * f;
            out->hi[v] = out->lo[v] + rounded - 1;
        }
    }
}

static int same_region(const struct region *a, const struct region *b)
{
    int same = 1;
    for (int v = 0; v < 2; v++) {
        same &= a->lo[v] == b->lo[v];
        same &= a->hi[v] == b->hi[v];
    }
    return same;
}

static void empty_region(struct region *r)
{
    r->lo[DX] = 1;
    r->hi[DX] = 0;
    r->lo[DY] = 1;
    r->hi[DY] = 0;
}

static void print_region(const struct region *r)
{
    P("x %d..%d, y %d..%d (%dx%d)", r->lo[0], r->hi[0], r->lo[1], r->hi[1], extent(r, DX),
      extent(r, DY));
}

static int in_value(int x, int y)
{
    return (pipe.ex->in_a * x + pipe.ex->in_b * y + pipe.ex->in_c) % pipe.ex->in_m;
}

/* ------------------------------------------------------------------------------------------
 * Stage 1: the pipeline. The five standard programs are written as small pipelines too: a
 * scalar Func for arithmetic, a select for the branch, a two-stage chain for the call, and a
 * checksummed row for the loop. hello is an extern stage that only prints, so it has no body.
 * ---------------------------------------------------------------------------------------- */

static void add_stage(const char *name, int body, const struct schedule *s)
{
    int i = pipe.nstages;
    pipe.stage[i].name = name;
    pipe.stage[i].body = body;
    pipe.stage[i].is_extern = 0;
    pipe.stage[i].sched = *s;
    pipe.nstages++;
}

static void add_extern_stage(const char *name)
{
    int i = pipe.nstages;
    pipe.stage[i].name = name;
    pipe.stage[i].body = -1;
    pipe.stage[i].is_extern = 1;
    pipe.stage[i].sched = default_schedule;
    pipe.nstages++;
}

static void build_hello(void)
{
    add_extern_stage("out");
}

static void build_arithmetic(void)
{
    int in = e_call(0, 0, 0);
    int three = e_const(3);
    int plus = e_add(in, three);
    int four = e_const(4);
    int times = e_mul(plus, four);
    int six = e_const(6);
    int body = e_sub(times, six);
    add_stage("out", body, &default_schedule);
}

static void build_branch(void)
{
    int in = e_call(0, 0, 0);
    int five = e_const(5);
    int test = e_lt(in, five);
    int three = e_const(3);
    int body = e_select(test, five, three);
    add_stage("out", body, &default_schedule);
}

static void build_call(void)
{
    int in = e_call(0, 0, 0);
    int two = e_const(2);
    int abody = e_add(in, two);
    add_stage("a", abody, &default_schedule);

    int a1 = e_call(1, 0, 0);
    int a2 = e_call(1, 0, 0);
    int aa = e_mul(a1, a2);
    int a3 = e_call(1, 0, 0);
    int aaa = e_mul(aa, a3);
    int a4 = e_call(1, 0, 0);
    int bbody = e_sub(aaa, a4);
    add_stage("out", bbody, &default_schedule);
}

static void build_loop(void)
{
    int x = e_var(DX);
    int one = e_const(1);
    int body = e_add(x, one);
    add_stage("out", body, &default_schedule);
}

static void build_blur(void)
{
    /* The centre first, then the eight neighbours, so that the bounds union grows on both
     * sides: a call at -1 pushes the low edge out, and a call at +1 pushes the high edge. */
    int acc = e_call(0, 0, 0);
    for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -1; dx <= 1; dx++) {
            if (dx == 0 && dy == 0) {
                continue;
            }
            int c = e_call(0, dx, dy);
            int sum = e_add(acc, c);
            acc = sum;
        }
    }
    int nine = e_const(9);
    int body = e_div(acc, nine);
    add_stage("out", body, &default_schedule);
}

static void build_schedule(void)
{
    int in = e_call(0, 0, 0);
    int two = e_const(2);
    int twice = e_mul(in, two);
    int one = e_const(1);
    int mbody = e_add(twice, one);
    add_stage("mid", mbody, &tiled_schedule);

    int c0 = e_call(1, -1, 0);
    int c1 = e_call(1, 0, 0);
    int c2 = e_call(1, 1, 0);
    int s01 = e_add(c0, c1);
    int s012 = e_add(s01, c2);
    int three = e_const(3);
    int obody = e_div(s012, three);
    add_stage("out", obody, &split_schedule);
}

static void build_pipeline(const struct example *ex)
{
    memset(&pipe, 0, sizeof pipe);
    memset(nodes, 0, sizeof nodes);
    nnodes = 0;

    pipe.ex = ex;
    pipe.nstages = 1;
    pipe.stage[0].name = "in";
    pipe.stage[0].body = -1;
    pipe.stage[0].is_extern = 0;
    pipe.stage[0].sched = default_schedule;
    pipe.in_minx = ex->in_x;
    pipe.in_miny = ex->in_y;

    switch (ex->id) { // GCOVR_EXCL_BR_LINE: every example has a case
    case EX_HELLO:
        build_hello();
        break;
    case EX_ARITHMETIC:
        build_arithmetic();
        break;
    case EX_BRANCH:
        build_branch();
        break;
    case EX_CALL:
        build_call();
        break;
    case EX_LOOP:
        build_loop();
        break;
    case EX_BLUR:
        build_blur();
        break;
    case EX_SCHEDULE:
        build_schedule();
        break;
    }
}

static void print_op_call(int stage, int dx, int dy)
{
    P("%s(", pipe.stage[stage].name);
    print_operand(DX, dx);
    P(", ");
    print_operand(DY, dy);
    P(")");
}

static void print_body(int ei)
{
    const struct expr *e = &nodes[ei];
    switch (e->kind) { // GCOVR_EXCL_BR_LINE: every expression kind has a case
    case E_CONST:
        P("%d", e->value);
        break;
    case E_VAR:
        P("%s", varname[e->var]);
        break;
    case E_CALL:
        print_op_call(e->stage, e->dx, e->dy);
        break;
    case E_ADD:
        P("(");
        print_body(e->a);
        P(" + ");
        print_body(e->b);
        P(")");
        break;
    case E_SUB:
        P("(");
        print_body(e->a);
        P(" - ");
        print_body(e->b);
        P(")");
        break;
    case E_MUL:
        P("(");
        print_body(e->a);
        P(" * ");
        print_body(e->b);
        P(")");
        break;
    case E_DIV:
        P("(");
        print_body(e->a);
        P(" / ");
        print_body(e->b);
        P(")");
        break;
    case E_LT:
        P("(");
        print_body(e->a);
        P(" < ");
        print_body(e->b);
        P(")");
        break;
    case E_SELECT:
        P("select(");
        print_body(e->c);
        P(", ");
        print_body(e->a);
        P(", ");
        print_body(e->b);
        P(")");
        break;
    }
}

static int same_dim(const struct dim *a, const struct dim *b)
{
    return (a->var == b->var) & (a->kind == b->kind);
}

static void natural_dims(const struct schedule *s, struct dim *out, int *n)
{
    int k = 0;
    for (int v = DY; v >= DX; v--) {
        int f = split_factor(s, v);
        if (f > 0) {
            out[k].var = v;
            out[k].kind = L_OUTER;
            out[k].factor = f;
            k++;
            out[k].var = v;
            out[k].kind = L_INNER;
            out[k].factor = f;
            k++;
        } else {
            out[k].var = v;
            out[k].kind = L_UNSPLIT;
            out[k].factor = 1;
            k++;
        }
    }
    *n = k;
}

static void print_sep(int *have)
{
    if (*have) {
        P("; ");
    }
    *have = 1;
}

static void print_schedule(const struct schedule *s)
{
    int have = 0;
    for (int v = DX; v <= DY; v++) {
        int f = split_factor(s, v);
        if (f > 0) {
            print_sep(&have);
            P("split %s by %d into %so, %si", varname[v], f, varname[v], varname[v]);
        }
    }

    struct dim nat[MAX_DIMS];
    int nn = 0;
    natural_dims(s, nat, &nn);
    int reordered = 0;
    for (int d = 0; d < s->ndims; d++) {
        if (!same_dim(&nat[d], &s->dims[d])) {
            reordered = 1;
        }
    }
    if (reordered) {
        print_sep(&have);
        P("reorder ");
        for (int d = 0; d < s->ndims; d++) {
            if (d) {
                P(", ");
            }
            P("%s", dimname[s->dims[d].var][s->dims[d].kind]);
        }
    }

    if (s->fused >= 0) {
        print_sep(&have);
        P("fuse %s and %s into f", dimname[s->dims[s->fused].var][s->dims[s->fused].kind],
          dimname[s->dims[s->fused + 1].var][s->dims[s->fused + 1].kind]);
    }

    if (!have) {
        P("default y, x");
    }
}

static void stage_pipeline(void)
{
    P("== stage_pipeline: the Funcs and their schedules, and the requested output ==\n");
    P("input in: int32[%d][%d] at x %d..%d, y %d..%d\n", pipe.ex->in_w, pipe.ex->in_h,
      pipe.in_minx, pipe.in_minx + pipe.ex->in_w - 1, pipe.in_miny,
      pipe.in_miny + pipe.ex->in_h - 1);
    for (int y = 0; y < pipe.ex->in_h; y++) {
        P(" ");
        for (int x = 0; x < pipe.ex->in_w; x++) {
            P(" %2d", in_value(pipe.in_minx + x, pipe.in_miny + y));
        }
        P("\n");
    }

    for (int s = 1; s < pipe.nstages; s++) {
        const struct stage *st = &pipe.stage[s];
        if (st->is_extern) {
            P("stage %s: extern print_str(\"%s\")\n", st->name, pipe.ex->text);
            P("  schedule: none, an extern stage has no loop nest\n");
        } else {
            P("stage %s: %s(x, y) = ", st->name, st->name);
            print_body(st->body);
            P("\n  schedule: ");
            print_schedule(&st->sched);
            P("\n");
        }
    }

    P("requested output: ");
    print_region(&pipe.ex->out);
    P("\n");
}

/* ------------------------------------------------------------------------------------------
 * Stage 2: bounds inference. Work backwards from the requested output. A stage must compute the
 * union, over every consumer's computed region, of that region shifted by the stencil offset of
 * each call to it. A split then rounds the stage's computed region up to a whole number of
 * tiles, and the next producer must cover the rounded region, because the loop nest really does
 * evaluate those extra points.
 * ---------------------------------------------------------------------------------------- */

static int calls_region(int ei, int target, const struct region *dom, struct region *out)
{
    if (ei < 0) {
        return 0;
    }
    const struct expr *e = &nodes[ei];
    if (e->kind == E_CALL) {
        if (e->stage != target) {
            return 0;
        }
        struct region shifted;
        shifted.lo[DX] = dom->lo[DX] + e->dx;
        shifted.hi[DX] = dom->hi[DX] + e->dx;
        shifted.lo[DY] = dom->lo[DY] + e->dy;
        shifted.hi[DY] = dom->hi[DY] + e->dy;
        union_region(out, &shifted);
        return 1;
    }
    int fa = calls_region(e->a, target, dom, out);
    int fb = calls_region(e->b, target, dom, out);
    int fc = calls_region(e->c, target, dom, out);
    return fa + fb + fc;
}

static void print_producer_uses(int target, int first, int last, const struct region *comp)
{
    for (int c = first; c <= last; c++) {
        struct region used;
        empty_region(&used);
        int found = calls_region(pipe.stage[c].body, target, &comp[c], &used);
        if (found) {
            int x0 = used.lo[DX] - comp[c].lo[DX];
            int x1 = used.hi[DX] - comp[c].hi[DX];
            int y0 = used.lo[DY] - comp[c].lo[DY];
            int y1 = used.hi[DY] - comp[c].hi[DY];
            P("  from %s, offsets x %d..%d, y %d..%d over ", pipe.stage[c].name, x0, x1, y0, y1);
            print_region(&comp[c]);
            P("\n");
        }
    }
}

static void infer_bounds(const struct schedule *scheds, struct region *req, struct region *comp)
{
    for (int s = 0; s < pipe.nstages; s++) {
        req[s].lo[DX] = 1;
        req[s].hi[DX] = 0;
        req[s].lo[DY] = 1;
        req[s].hi[DY] = 0;
    }

    int last = pipe.nstages - 1;
    req[last] = pipe.ex->out;
    round_region(&req[last], &scheds[last], &comp[last]);

    for (int s = last - 1; s >= 0; s--) {
        for (int c = s + 1; c <= last; c++) {
            calls_region(pipe.stage[c].body, s, &comp[c], &req[s]);
        }
        if (s == 0) {
            comp[s] = req[s];
        } else {
            round_region(&req[s], &scheds[s], &comp[s]);
        }
    }
}

static void stage_bounds(void)
{
    P("== stage_bounds: the region every stage computes, inferred backwards from the output ==\n");

    struct schedule scheds[MAX_STAGES];
    for (int s = 0; s < pipe.nstages; s++) {
        scheds[s] = pipe.stage[s].sched;
    }
    struct region req[MAX_STAGES];
    struct region comp[MAX_STAGES];
    infer_bounds(scheds, req, comp);

    int last = pipe.nstages - 1;
    P("%s: requested ", pipe.stage[last].name);
    print_region(&pipe.ex->out);
    P("\n");

    for (int s = last; s >= 1; s--) {
        if (s < last) {
            P("%s: required  ", pipe.stage[s].name);
            print_region(&req[s]);
            P("\n");
            print_producer_uses(s, s + 1, last, comp);
        }
        P("%s: computed  ", pipe.stage[s].name);
        print_region(&comp[s]);
        if (!same_region(&req[s], &comp[s])) {
            P(", the split rounds the extent up");
        }
        P("\n");
    }

    P("in: required  ");
    if (region_empty(&req[0])) {
        P("none, no stage reads it\n");
    } else {
        print_region(&req[0]);
        P("\n");
        print_producer_uses(0, 1, last, comp);
    }
    P("in: buffer    x %d..%d, y %d..%d (%dx%d)\n", pipe.in_minx,
      pipe.in_minx + pipe.ex->in_w - 1, pipe.in_miny, pipe.in_miny + pipe.ex->in_h - 1,
      pipe.ex->in_w, pipe.ex->in_h);
}

/* ------------------------------------------------------------------------------------------
 * Stage 3: loop-nest synthesis and allocation. Each dim of the schedule becomes one for loop; a
 * split gives an outer loop and an inner loop, whose extent is the split factor. A fused pair
 * is one loop over the product, with the two split indices recovered by division and modulo.
 * ---------------------------------------------------------------------------------------- */

/* The bounds of dim d of a nest. An inner dim runs 0..factor-1: the split rounds the region up,
 * so every tile is full. The caller handles a fused pair, which is one loop, before it gets
 * here. */
static void loop_bounds(const struct region *reg, const struct dim *dm, int *lo, int *hi)
{
    if (dm->kind == L_UNSPLIT) {
        *lo = reg->lo[dm->var];
        *hi = reg->hi[dm->var];
    } else if (dm->kind == L_OUTER) {
        int ext = extent(reg, dm->var);
        *lo = 0;
        *hi = (ext + dm->factor - 1) / dm->factor - 1;
    } else {
        *lo = 0;
        *hi = dm->factor - 1;
    }
}

static void print_coord_lets(const struct region *reg, const struct schedule *s, int indent)
{
    for (int v = DX; v <= DY; v++) {
        int f = split_factor(s, v);
        if (f > 0) {
            P("%*slet %s = ", indent, "", varname[v]);
            if (reg->lo[v] != 0) {
                P("%d + ", reg->lo[v]);
            }
            int first = 1;
            for (int d = 0; d < s->ndims; d++) {
                const struct dim *dm = &s->dims[d];
                if (dm->var != v) {
                    continue;
                }
                if (!first) {
                    P(" + ");
                }
                if (dm->kind == L_OUTER) {
                    P("%s*%d", dimname[dm->var][dm->kind], dm->factor);
                } else {
                    P("%s", dimname[dm->var][dm->kind]);
                }
                first = 0;
            }
            P("\n");
        }
    }
}

static void print_nest(int s, const struct region *reg, const struct schedule *sched, int d,
                       int indent)
{
    if (d == sched->ndims) {
        print_coord_lets(reg, sched, indent);
        P("%*s%s(x, y) = ", indent, "", pipe.stage[s].name);
        print_body(pipe.stage[s].body);
        P("\n");
        return;
    }

    if (d == sched->fused) {
        int fa = sched->dims[d].factor;
        int fb = sched->dims[d + 1].factor;
        P("%*sfor f in 0..%d:\n", indent, "", fa * fb - 1);
        P("%*slet %s = f / %d\n", indent + 2, "",
          dimname[sched->dims[d].var][sched->dims[d].kind], fb);
        P("%*slet %s = f %% %d\n", indent + 2, "",
          dimname[sched->dims[d + 1].var][sched->dims[d + 1].kind], fb);
        print_nest(s, reg, sched, d + 2, indent + 2);
        return;
    }

    int lo;
    int hi;
    loop_bounds(reg, &sched->dims[d], &lo, &hi);
    P("%*sfor %s in %d..%d:\n", indent, "", dimname[sched->dims[d].var][sched->dims[d].kind], lo,
      hi);
    print_nest(s, reg, sched, d + 1, indent + 2);
}

static void print_pipeline_nests(const char *label, const struct schedule *scheds,
                                 const struct region *comp)
{
    P("%s:\n", label);
    int last = pipe.nstages - 1;
    for (int s = 1; s <= last; s++) {
        const struct stage *st = &pipe.stage[s];
        if (st->is_extern) {
            P("  %s: extern stage, no loop nest and no allocation\n", st->name);
        } else if (s < last) {
            P("  realize %s([%d, %d], [%d, %d]) at x %d..%d, y %d..%d:\n", st->name,
              comp[s].lo[DX], extent(&comp[s], DX), comp[s].lo[DY], extent(&comp[s], DY),
              comp[s].lo[DX], comp[s].hi[DX], comp[s].lo[DY], comp[s].hi[DY]);
            P("    allocate %s[int32 * %d * %d]\n", st->name, extent(&comp[s], DX),
              extent(&comp[s], DY));
            print_nest(s, &comp[s], &scheds[s], 0, 4);
        } else {
            P("  produce %s:\n", st->name);
            print_nest(s, &comp[s], &scheds[s], 0, 4);
        }
    }
}

static void stage_loopnest(void)
{
    P("== stage_loopnest: a loop nest per stage from its schedule, and its buffers ==\n");

    struct schedule actual[MAX_STAGES];
    struct schedule plain[MAX_STAGES];
    for (int s = 0; s < pipe.nstages; s++) {
        actual[s] = pipe.stage[s].sched;
        plain[s] = default_schedule;
    }

    struct region req[MAX_STAGES];
    struct region comp[MAX_STAGES];
    infer_bounds(actual, req, comp);
    print_pipeline_nests("scheduled", actual, comp);

    if (pipe.ex->compare) {
        infer_bounds(plain, req, comp);
        print_pipeline_nests("default (no splits, y then x)", plain, comp);
    }
}

/* ------------------------------------------------------------------------------------------
 * Stage 4: run. Interpret each loop nest in stage order, storing every stage into a buffer at
 * an offset base, then print the requested region (or a checksum, a single value, or a string).
 * ---------------------------------------------------------------------------------------- */

static int base_coord(int s, int v)
{
    if (s == 0) {
        return v == DX ? pipe.in_minx : pipe.in_miny;
    }
    return g_comp[s].lo[v];
}

static int eval_expr(int ei, int x, int y)
{
    const struct expr *e = &nodes[ei];
    switch (e->kind) { // GCOVR_EXCL_BR_LINE: every expression kind returns above
    case E_CONST:
        return e->value;
    case E_VAR: {
        int coord[2] = {x, y};
        return coord[e->var];
    }
    case E_CALL: {
        int t = e->stage;
        int bx = base_coord(t, DX);
        int by = base_coord(t, DY);
        return buf[t][x + e->dx - bx][y + e->dy - by];
    }
    case E_ADD: {
        int a = eval_expr(e->a, x, y);
        int b = eval_expr(e->b, x, y);
        return a + b;
    }
    case E_SUB: {
        int a = eval_expr(e->a, x, y);
        int b = eval_expr(e->b, x, y);
        return a - b;
    }
    case E_MUL: {
        int a = eval_expr(e->a, x, y);
        int b = eval_expr(e->b, x, y);
        return a * b;
    }
    case E_DIV: {
        int a = eval_expr(e->a, x, y);
        int b = eval_expr(e->b, x, y);
        return a / b;
    }
    case E_LT: {
        int a = eval_expr(e->a, x, y);
        int b = eval_expr(e->b, x, y);
        return a < b;
    }
    case E_SELECT: {
        int c = eval_expr(e->c, x, y);
        int a = eval_expr(e->a, x, y);
        int b = eval_expr(e->b, x, y);
        return b + c * (a - b);
    }
    }
    return 0; // GCOVR_EXCL_LINE: every expression kind returns above
}

static void run_nest(int s, const struct schedule *sched, const struct region *reg, int d,
                     int idx[MAX_DIMS])
{
    if (d == sched->ndims) {
        int coord[2] = {reg->lo[DX], reg->lo[DY]};
        for (int k = 0; k < sched->ndims; k++) {
            const struct dim *dm = &sched->dims[k];
            if (dm->kind == L_UNSPLIT) {
                coord[dm->var] = idx[k];
            } else if (dm->kind == L_OUTER) {
                coord[dm->var] += idx[k] * dm->factor;
            } else {
                coord[dm->var] += idx[k];
            }
        }
        int x = coord[DX];
        int y = coord[DY];
        int bx = base_coord(s, DX);
        int by = base_coord(s, DY);
        buf[s][x - bx][y - by] = eval_expr(pipe.stage[s].body, x, y);
        return;
    }

    if (d == sched->fused) {
        int fa = sched->dims[d].factor;
        int fb = sched->dims[d + 1].factor;
        for (int f = 0; f < fa * fb; f++) {
            idx[d] = f / fb;
            idx[d + 1] = f % fb;
            run_nest(s, sched, reg, d + 2, idx);
        }
        return;
    }

    int lo;
    int hi;
    loop_bounds(reg, &sched->dims[d], &lo, &hi);
    for (int i = lo; i <= hi; i++) {
        idx[d] = i;
        run_nest(s, sched, reg, d + 1, idx);
    }
}

static void run_pipeline(const struct schedule *scheds, const struct region *req,
                         const struct region *comp, int out[MAX_EXT][MAX_EXT])
{
    for (int s = 0; s < pipe.nstages; s++) {
        g_comp[s] = comp[s];
    }

    for (int y = 0; y < pipe.ex->in_h; y++) {
        for (int x = 0; x < pipe.ex->in_w; x++) {
            buf[0][x][y] = in_value(pipe.in_minx + x, pipe.in_miny + y);
        }
    }

    int idx[MAX_DIMS] = {0, 0, 0, 0};
    for (int s = 1; s < pipe.nstages; s++) {
        if (!pipe.stage[s].is_extern) {
            run_nest(s, &scheds[s], &comp[s], 0, idx);
        }
    }

    int last = pipe.nstages - 1;
    if (!pipe.stage[last].is_extern) {
        for (int y = 0; y < extent(&req[last], DY); y++) {
            for (int x = 0; x < extent(&req[last], DX); x++) {
                int bx = base_coord(last, DX);
                int by = base_coord(last, DY);
                out[x][y] = buf[last][req[last].lo[DX] + x - bx][req[last].lo[DY] + y - by];
            }
        }
    }
}

static int buffer_checksum(int s)
{
    int sum = 0;
    for (int y = 0; y < extent(&g_comp[s], DY); y++) {
        for (int x = 0; x < extent(&g_comp[s], DX); x++) {
            sum += buf[s][x][y];
        }
    }
    return sum;
}

static void stage_run(void)
{
    P("== stage_run: the loop nests interpreted over the input image ==\n");

    struct schedule actual[MAX_STAGES];
    struct schedule plain[MAX_STAGES];
    for (int s = 0; s < pipe.nstages; s++) {
        actual[s] = pipe.stage[s].sched;
        plain[s] = default_schedule;
    }

    struct region req[MAX_STAGES];
    struct region comp[MAX_STAGES];
    infer_bounds(actual, req, comp);

    int out1[MAX_EXT][MAX_EXT];
    memset(out1, 0, sizeof out1);
    run_pipeline(actual, req, comp, out1);

    P("in: %dx%d buffer, checksum %d\n", pipe.ex->in_w, pipe.ex->in_h, buffer_checksum(0));
    int last = pipe.nstages - 1;
    for (int s = 1; s <= last; s++) {
        if (pipe.stage[s].is_extern) {
            P("%s: extern stage, nothing stored\n", pipe.stage[s].name);
        } else {
            P("%s: %d values, checksum %d\n", pipe.stage[s].name, extent(&comp[s], DX) *
                  extent(&comp[s], DY), buffer_checksum(s));
        }
    }

    if (pipe.ex->compare) {
        struct region req2[MAX_STAGES];
        struct region comp2[MAX_STAGES];
        infer_bounds(plain, req2, comp2);
        int out2[MAX_EXT][MAX_EXT];
        memset(out2, 0, sizeof out2);
        run_pipeline(plain, req2, comp2, out2);

        int differ = 0;
        for (int y = 0; y < extent(&req[last], DY); y++) {
            for (int x = 0; x < extent(&req[last], DX); x++) {
                differ += out1[x][y] != out2[x][y];
            }
        }
        P("default schedule: %d of %d output pixels differ\n", differ,
          extent(&req[last], DX) * extent(&req[last], DY));
    }

    if (pipe.ex->mode == OUT_TEXT) {
        P("output: text\n");
        printf("%s\n", pipe.ex->text);
        return;
    }

    int sum = 0;
    for (int y = 0; y < extent(&req[last], DY); y++) {
        for (int x = 0; x < extent(&req[last], DX); x++) {
            sum += out1[x][y];
        }
    }

    if (pipe.ex->mode == OUT_VALUE) {
        P("output: one pixel\n");
        printf("%d\n", out1[0][0]);
    } else if (pipe.ex->mode == OUT_CHECKSUM) {
        P("output: checksum\n");
        printf("%d\n", sum);
    } else {
        P("output: %d rows of %d pixels\n", extent(&req[last], DY), extent(&req[last], DX));
        for (int y = 0; y < extent(&req[last], DY); y++) {
            for (int x = 0; x < extent(&req[last], DX); x++) {
                if (x) {
                    printf(" ");
                }
                printf("%d", out1[x][y]);
            }
            printf("\n");
        }
    }
}

/* ------------------------------------------------------------------------------------------
 * Examples and main.
 * ---------------------------------------------------------------------------------------- */

static const struct example *find_example(const char *name)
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
    const struct example *ex = NULL;
    if (argc >= 2) {
        ex = find_example(argv[1]);
    }
    if (ex == NULL) {
        fprintf(stderr, "usage: %s <example> [code.bin]\n", argv[0]);
        return 2;
    }

    build_pipeline(ex);
    stage_pipeline();
    stage_bounds();
    stage_loopnest();
    stage_run();
    return 0;
}
