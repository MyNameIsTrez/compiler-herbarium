/*
 * regex: a cut-down regular expression engine, after google/re2.
 *
 * A pattern is parsed into a tree, the tree is simplified and compiled by
 * Thompson construction to an NFA program, and the program is run two ways:
 * as a Pike VM (linear, no backtracking) and as a recursive backtracker (the
 * contrast). Examples are a pattern and its haystacks, not Lua programs.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_NODES 256
#define MAX_INST 512
#define MAX_GROUPS 8
#define MAX_CP (2 * (MAX_GROUPS + 1))
#define MAX_HAYSTACKS 4
#define MAX_HAYLEN 64
#define MAX_PATH (MAX_INST * (MAX_HAYLEN + 1))
#define MAX_KIDS 128
#define MAX_RANGES 32

/* ------------------------------------------------------------------ */
/* Pattern tree                                                        */
/* ------------------------------------------------------------------ */

typedef enum {
    N_EMPTY,    /* matches the empty string */
    N_LIT,      /* one byte */
    N_ANY,      /* . : any byte */
    N_CLASS,    /* [..] : a union of byte ranges */
    N_CONCAT,
    N_ALT,
    N_STAR,
    N_PLUS,
    N_QUEST,
    N_REPEAT,   /* {n} : exact counted repetition */
    N_CAPTURE,
    N_BOL,      /* ^ */
    N_EOL       /* $ */
} NodeKind;

typedef struct {
    int lo;
    int hi;
} Range;

typedef struct {
    NodeKind kind;
    int kid[MAX_KIDS];
    int nkids;
    int lo;             /* N_LIT */
    int cap;            /* N_CAPTURE: group number */
    int count;          /* N_REPEAT */
    int nullable;       /* computed by the simplifier */
    int nranges;        /* N_CLASS */
    Range range[MAX_RANGES];
} Node;

static Node nodes[MAX_NODES];
static int nnodes;
static int ngroups;

static int new_node(NodeKind kind)
{
    int id = nnodes;
    nnodes++;
    memset(&nodes[id], 0, sizeof nodes[id]);
    nodes[id].kind = kind;
    return id;
}

static const char *pat_src;
static int pat_pos;

/* Parse a byte range of the pattern language. */
static int parse_alt(void);

static int class_contains(const Node *n, int c)
{
    int i;
    for (i = 0; i < n->nranges; i++) {
        if (n->range[i].lo <= c && c <= n->range[i].hi)
            return 1;
    }
    return 0;
}

/* Replace a class with the complement of its ranges over 0..255. */
static void class_negate(Node *n)
{
    Range out[MAX_RANGES];
    int nout = 0;
    int c = 0;
    while (c <= 255) {
        if (class_contains(n, c)) {
            c++;
        } else {
            int lo = c;
            while (c <= 255 && !class_contains(n, c))
                c++;
            out[nout].lo = lo;
            out[nout].hi = c - 1;
            nout++;
        }
    }
    n->nranges = nout;
    memcpy(n->range, out, sizeof out);
}

static int parse_class(void)
{
    int id = new_node(N_CLASS);
    Node *n = &nodes[id];
    int negate = 0;

    if (pat_src[pat_pos] == '^') {
        negate = 1;
        pat_pos++;
    }
    while (pat_src[pat_pos] != ']') {
        int lo = (unsigned char)pat_src[pat_pos];
        int hi = lo;
        pat_pos++;
        if (pat_src[pat_pos] == '-') {
            pat_pos++;
            hi = (unsigned char)pat_src[pat_pos];
            pat_pos++;
        }
        n->range[n->nranges].lo = lo;
        n->range[n->nranges].hi = hi;
        n->nranges++;
    }
    pat_pos++; /* every example class is closed */
    if (negate)
        class_negate(n);
    return id;
}

static int parse_atom(void)
{
    char c = pat_src[pat_pos];
    int id;

    if (c == '(') {
        int sub;
        pat_pos++;
        sub = parse_alt();
        pat_pos++; /* every example group is closed */
        id = new_node(N_CAPTURE);
        nodes[id].cap = 0; /* filled in by number_captures */
        nodes[id].kid[0] = sub;
        nodes[id].nkids = 1;
        return id;
    }
    if (c == '[') {
        pat_pos++;
        return parse_class();
    }
    if (c == '.') {
        pat_pos++;
        return new_node(N_ANY);
    }
    if (c == '^') {
        pat_pos++;
        return new_node(N_BOL);
    }
    if (c == '$') {
        pat_pos++;
        return new_node(N_EOL);
    }
    pat_pos++;
    id = new_node(N_LIT);
    nodes[id].lo = (unsigned char)c;
    return id;
}

static int parse_rep(void)
{
    int id = parse_atom();
    for (;;) {
        char c = pat_src[pat_pos];
        NodeKind kind;
        int wrap;
        if (c == '*') {
            kind = N_STAR;
        } else if (c == '+') {
            kind = N_PLUS;
        } else if (c == '?') {
            kind = N_QUEST;
        } else if (c == '{') {
            int n = 0;
            pat_pos++;
            while (pat_src[pat_pos] != '}') {
                n = n * 10 + (pat_src[pat_pos] - '0');
                pat_pos++;
            }
            pat_pos++;
            wrap = new_node(N_REPEAT);
            nodes[wrap].count = n;
            nodes[wrap].kid[0] = id;
            nodes[wrap].nkids = 1;
            id = wrap;
            continue;
        } else {
            break;
        }
        pat_pos++;
        wrap = new_node(kind);
        nodes[wrap].kid[0] = id;
        nodes[wrap].nkids = 1;
        id = wrap;
    }
    return id;
}

static int parse_cat(void)
{
    int kids[MAX_KIDS];
    int n = 0;
    int id;

    while (pat_src[pat_pos] != '\0' && pat_src[pat_pos] != '|' &&
           pat_src[pat_pos] != ')') {
        kids[n] = parse_rep();
        n++;
    }
    if (n == 0)
        return new_node(N_EMPTY);
    if (n == 1)
        return kids[0];
    id = new_node(N_CONCAT);
    memcpy(nodes[id].kid, kids, (size_t)n * sizeof kids[0]);
    nodes[id].nkids = n;
    return id;
}

static int parse_alt(void)
{
    int kids[MAX_KIDS];
    int n = 0;
    int id;

    kids[n] = parse_cat();
    n++;
    while (pat_src[pat_pos] == '|') {
        pat_pos++;
        kids[n] = parse_cat();
        n++;
    }
    if (n == 1)
        return kids[0];
    id = new_node(N_ALT);
    memcpy(nodes[id].kid, kids, (size_t)n * sizeof kids[0]);
    nodes[id].nkids = n;
    return id;
}

/* Number capturing groups left to right, as the parser meets them. */
static void number_captures(int id, int *next)
{
    int i;
    if (nodes[id].kind == N_CAPTURE) {
        nodes[id].cap = *next;
        (*next)++;
    }
    for (i = 0; i < nodes[id].nkids; i++)
        number_captures(nodes[id].kid[i], next);
}

static int parse_pattern(const char *src)
{
    int next = 1;
    int root;

    pat_src = src;
    pat_pos = 0;
    nnodes = 0;
    root = parse_alt();
    number_captures(root, &next);
    ngroups = next - 1;
    return root;
}

/* ------------------------------------------------------------------ */
/* Printing the pattern tree                                           */
/* ------------------------------------------------------------------ */

static void print_indent(int depth)
{
    int i;
    for (i = 0; i < depth; i++)
        fprintf(stderr, "  ");
}

static void print_class(const Node *n)
{
    int i;
    fprintf(stderr, "class [");
    for (i = 0; i < n->nranges; i++) {
        if (i > 0)
            fprintf(stderr, " ");
        fprintf(stderr, "%02x-%02x", n->range[i].lo, n->range[i].hi);
    }
    fprintf(stderr, "]");
}

static void print_node_brief(int id)
{
    const Node *n = &nodes[id];
    switch (n->kind) { // GCOVR_EXCL_BR_LINE (every NodeKind has a case)
    case N_EMPTY:
        fprintf(stderr, "empty");
        break;
    case N_LIT:
        fprintf(stderr, "literal '%c'", n->lo);
        break;
    case N_ANY:
        fprintf(stderr, "any");
        break;
    case N_CLASS:
        print_class(n);
        break;
    case N_CONCAT:
        fprintf(stderr, "concat (%d)", n->nkids);
        break;
    case N_ALT:
        fprintf(stderr, "alt (%d)", n->nkids);
        break;
    case N_STAR:
        fprintf(stderr, "star");
        break;
    case N_PLUS:
        fprintf(stderr, "plus");
        break;
    case N_QUEST:
        fprintf(stderr, "quest");
        break;
    case N_REPEAT:
        fprintf(stderr, "repeat {%d}", n->count);
        break;
    case N_CAPTURE:
        fprintf(stderr, "capture %d", n->cap);
        break;
    case N_BOL:
        fprintf(stderr, "begin-text");
        break;
    case N_EOL:
        fprintf(stderr, "end-text");
        break;
    }
}

static void print_tree(int id, int depth)
{
    int i;
    print_indent(depth);
    fprintf(stderr, "%d: ", id);
    print_node_brief(id);
    if (nodes[id].nkids > 0) {
        fprintf(stderr, " ->");
        for (i = 0; i < nodes[id].nkids; i++)
            fprintf(stderr, " %d", nodes[id].kid[i]);
    }
    fprintf(stderr, "\n");
    for (i = 0; i < nodes[id].nkids; i++)
        print_tree(nodes[id].kid[i], depth + 1);
}

/* ------------------------------------------------------------------ */
/* Simplification: expand {n}, flatten concat and alt, drop empties    */
/* ------------------------------------------------------------------ */

/* Recompute nullability bottom up. simp() visits children first, so a
 * simplified node can read its children's flag. */
static void set_nullable(int id)
{
    Node *n = &nodes[id];
    int i;
    switch (n->kind) { // GCOVR_EXCL_BR_LINE (every NodeKind has a case)
    case N_EMPTY:
    case N_STAR:
    case N_QUEST:
    case N_BOL:
    case N_EOL:
        n->nullable = 1;
        break;
    case N_LIT:
    case N_ANY:
    case N_CLASS:
        n->nullable = 0;
        break;
    case N_PLUS:
    case N_CAPTURE:
        n->nullable = nodes[n->kid[0]].nullable;
        break;
    case N_CONCAT:
        n->nullable = 1;
        for (i = 0; i < n->nkids; i++) {
            if (!nodes[n->kid[i]].nullable)
                n->nullable = 0;
        }
        break;
    case N_ALT:
        n->nullable = 0;
        for (i = 0; i < n->nkids; i++) {
            if (nodes[n->kid[i]].nullable)
                n->nullable = 1;
        }
        break;
    case N_REPEAT: // GCOVR_EXCL_LINE (simp expands every repeat first)
        n->nullable = 0; // GCOVR_EXCL_LINE
        break; // GCOVR_EXCL_LINE
    }
}

static int simp(int id)
{
    const Node *n = &nodes[id];
    int r;

    switch (n->kind) {
    case N_REPEAT: {
        int c = simp(n->kid[0]);
        if (n->count == 0) {
            r = new_node(N_EMPTY);
        } else if (n->count == 1) {
            r = c;
        } else {
            int i;
            r = new_node(N_CONCAT);
            for (i = 0; i < n->count; i++)
                nodes[r].kid[i] = c;
            nodes[r].nkids = n->count;
        }
        break;
    }
    case N_CONCAT:
    case N_ALT: {
        NodeKind kind = n->kind;
        int flat[MAX_KIDS];
        int nf = 0;
        int i;
        int j;
        for (i = 0; i < n->nkids; i++) {
            int c = simp(n->kid[i]);
            if (nodes[c].kind == kind) {
                for (j = 0; j < nodes[c].nkids; j++) {
                    flat[nf] = nodes[c].kid[j];
                    nf++;
                }
            } else if (kind == N_CONCAT && nodes[c].kind == N_EMPTY) {
                /* the empty string is the identity of concatenation */
            } else {
                flat[nf] = c;
                nf++;
            }
        }
        if (nf == 0) {
            r = new_node(N_EMPTY);
        } else if (nf == 1) {
            r = flat[0];
        } else {
            r = new_node(kind);
            memcpy(nodes[r].kid, flat, (size_t)nf * sizeof flat[0]);
            nodes[r].nkids = nf;
        }
        break;
    }
    case N_STAR:
    case N_PLUS:
    case N_QUEST:
    case N_CAPTURE: {
        int c = simp(n->kid[0]);
        r = new_node(n->kind);
        nodes[r].kid[0] = c;
        nodes[r].nkids = 1;
        nodes[r].cap = n->cap;
        break;
    }
    default:
        r = id;
        break;
    }
    set_nullable(r);
    return r;
}

static int reachable[MAX_NODES];

static void mark_reachable(int id)
{
    int i;
    if (reachable[id])
        return;
    reachable[id] = 1;
    for (i = 0; i < nodes[id].nkids; i++)
        mark_reachable(nodes[id].kid[i]);
}

static void print_flat_tree(int root)
{
    int i;
    memset(reachable, 0, sizeof reachable);
    mark_reachable(root);
    fprintf(stderr, "simplified tree (each node once, with child ids):\n");
    for (i = 0; i < nnodes; i++) {
        if (!reachable[i])
            continue;
        fprintf(stderr, "  %3d  ", i);
        print_node_brief(i);
        if (nodes[i].nkids > 0) {
            int j;
            fprintf(stderr, " ->");
            for (j = 0; j < nodes[i].nkids; j++)
                fprintf(stderr, " %d", nodes[i].kid[j]);
        }
        fprintf(stderr, "\n");
    }
}
/* ------------------------------------------------------------------ */
/* Program: the NFA instruction set                                    */
/* ------------------------------------------------------------------ */

typedef enum {
    I_BYTE,     /* consume one byte in [lo,hi] */
    I_ALT,      /* try out, then out1 */
    I_JMP,      /* continue at out */
    I_SAVE,     /* record the position in a capture slot */
    I_ASSERT,   /* continue at out only if an empty-width assertion holds */
    I_NOP,      /* continue at out */
    I_MATCH
} InstKind;

typedef enum {
    A_BEGIN_TEXT,
    A_END_TEXT
} AssertKind;

typedef struct {
    InstKind kind;
    int out;
    int out1;
    int lo;
    int hi;
    int slot;
    AssertKind assert_kind;
} Inst;

static Inst insts[MAX_INST];
static int ninst;
static int start_pc;

/* A patch list is a chain of not-yet-filled out fields, encoded as
 * (instruction index << 1) | (0 for out, 1 for out1). -1 is the empty list,
 * so instruction 0 is an ordinary instruction. */
typedef struct {
    int head;
    int tail;
} PatchList;

typedef struct {
    int begin;
    PatchList end;
} Frag;

static int new_inst(InstKind kind)
{
    int id = ninst;
    ninst++;
    memset(&insts[id], 0, sizeof insts[id]);
    insts[id].kind = kind;
    /* A not-yet-patched out field holds -1, the empty patch list. */
    insts[id].out = -1;
    insts[id].out1 = -1;
    return id;
}

static PatchList pl_one(int id, int which)
{
    PatchList l;
    l.head = (id << 1) | which;
    l.tail = l.head;
    return l;
}

static PatchList pl_none(void)
{
    PatchList l;
    l.head = -1;
    l.tail = -1;
    return l;
}

static PatchList pl_append(PatchList a, PatchList b)
{
    PatchList r;
    int id;
    int which;
    id = a.tail >> 1;
    which = a.tail & 1;
    if (which)
        insts[id].out1 = b.head;
    else
        insts[id].out = b.head;
    r.head = a.head;
    r.tail = b.tail;
    return r;
}

static void pl_patch(PatchList l, int target)
{
    int e = l.head;
    while (e != -1) {
        int id = e >> 1;
        int which = e & 1;
        if (which) {
            e = insts[id].out1;
            insts[id].out1 = target;
        } else {
            e = insts[id].out;
            insts[id].out = target;
        }
    }
}

static Frag frag_at(int begin, PatchList end)
{
    Frag f;
    f.begin = begin;
    f.end = end;
    return f;
}

static Frag frag_byte(int lo, int hi)
{
    int id = new_inst(I_BYTE);
    insts[id].lo = lo;
    insts[id].hi = hi;
    return frag_at(id, pl_one(id, 0));
}

static Frag frag_nop(void)
{
    int id = new_inst(I_NOP);
    return frag_at(id, pl_one(id, 0));
}

static Frag frag_assert(AssertKind kind)
{
    int id = new_inst(I_ASSERT);
    insts[id].assert_kind = kind;
    return frag_at(id, pl_one(id, 0));
}

/* ab: the dangling ends of a point at the start of b. */
static Frag cat(Frag a, Frag b)
{
    pl_patch(a.end, b.begin);
    return frag_at(a.begin, b.end);
}

static Frag compile_node(int id);

/* e*: split, body, jump back. The jump is the loop's back edge. */
static Frag compile_star(int kid)
{
    int alt = new_inst(I_ALT);
    Frag body = compile_node(kid);
    int jmp = new_inst(I_JMP);
    insts[alt].out = body.begin;
    pl_patch(body.end, jmp);
    insts[jmp].out = alt;
    return frag_at(alt, pl_one(alt, 1));
}

/* e+: body, then a split whose first arm repeats the body. */
static Frag compile_plus(int kid)
{
    Frag body = compile_node(kid);
    int alt = new_inst(I_ALT);
    insts[alt].out = body.begin;
    pl_patch(body.end, alt);
    return frag_at(body.begin, pl_one(alt, 1));
}

/* e?: split before the body, with the empty path second. */
static Frag wrap_quest(int alt, Frag body)
{
    insts[alt].out = body.begin;
    return frag_at(alt, pl_append(pl_one(alt, 1), body.end));
}

static Frag compile_quest(int kid)
{
    int alt = new_inst(I_ALT);
    Frag body = compile_node(kid);
    return wrap_quest(alt, body);
}

/* (e): save 2n, body, save 2n+1. */
static Frag compile_capture(int kid, int cap)
{
    int open = new_inst(I_SAVE);
    Frag body;
    int close;
    insts[open].slot = 2 * cap;
    body = compile_node(kid);
    close = new_inst(I_SAVE);
    insts[close].slot = 2 * cap + 1;
    pl_patch(body.end, close);
    insts[open].out = body.begin;
    return frag_at(open, pl_one(close, 0));
}

/* [..]: one ByteRange per range, chained by Alt in priority order. */
static Frag compile_class(int id)
{
    const Node *n = &nodes[id];
    Frag f = frag_byte(n->range[0].lo, n->range[0].hi);
    int i;
    for (i = 1; i < n->nranges; i++) {
        Frag g = frag_byte(n->range[i].lo, n->range[i].hi);
        int alt = new_inst(I_ALT);
        insts[alt].out = f.begin;
        insts[alt].out1 = g.begin;
        f.begin = alt;
        f.end = pl_append(f.end, g.end);
    }
    return f;
}

/* e1|e2|...: the first arm, then an Alt, a Jump over the next arm, and the
 * next arm. The arms are chained left to right. */
static Frag compile_alt(int id)
{
    const Node *n = &nodes[id];
    Frag f = compile_node(n->kid[0]);
    int i;
    for (i = 1; i < n->nkids; i++) {
        int alt = new_inst(I_ALT);
        int jmp;
        Frag g;
        insts[alt].out = f.begin;
        jmp = new_inst(I_JMP);
        pl_patch(f.end, jmp);
        g = compile_node(n->kid[i]);
        insts[alt].out1 = g.begin;
        f.begin = alt;
        f.end = pl_append(pl_one(jmp, 0), g.end);
    }
    return f;
}

static Frag compile_node(int id)
{
    const Node *n = &nodes[id];
    switch (n->kind) { // GCOVR_EXCL_BR_LINE (every NodeKind has a case)
    case N_EMPTY:
        return frag_nop();
    case N_LIT:
        return frag_byte(n->lo, n->lo);
    case N_ANY:
        return frag_byte(0, 255);
    case N_CLASS:
        return compile_class(id);
    case N_CONCAT: {
        Frag f = compile_node(n->kid[0]);
        int i;
        for (i = 1; i < n->nkids; i++) {
            Frag g = compile_node(n->kid[i]);
            f = cat(f, g);
        }
        return f;
    }
    case N_ALT:
        return compile_alt(id);
    case N_STAR:
        if (nodes[n->kid[0]].nullable) {
            /* RE2: a nullable body is (a+)?, which gives the closure the
             * second Alt it needs for correct priority. */
            int alt = new_inst(I_ALT);
            Frag plus = compile_plus(n->kid[0]);
            return wrap_quest(alt, plus);
        }
        return compile_star(n->kid[0]);
    case N_PLUS:
        return compile_plus(n->kid[0]);
    case N_QUEST:
        return compile_quest(n->kid[0]);
    case N_CAPTURE:
        return compile_capture(n->kid[0], n->cap);
    case N_BOL:
        return frag_assert(A_BEGIN_TEXT);
    case N_EOL:
        return frag_assert(A_END_TEXT);
    case N_REPEAT: // GCOVR_EXCL_LINE (simp expands every repeat before this)
        return frag_nop(); // GCOVR_EXCL_LINE
    }
    return frag_nop(); // GCOVR_EXCL_LINE (every node kind returns above)
}

/* ------------------------------------------------------------------ */
/* Printing the program                                                */
/* ------------------------------------------------------------------ */

static void print_inst(int id)
{
    const Inst *in = &insts[id];
    fprintf(stderr, "  %3d  ", id);
    switch (in->kind) { // GCOVR_EXCL_BR_LINE (every InstKind has a case)
    case I_BYTE:
        fprintf(stderr, "byte [%02x-%02x] -> %d", in->lo, in->hi, in->out);
        break;
    case I_ALT:
        fprintf(stderr, "alt -> %d | %d", in->out, in->out1);
        break;
    case I_JMP:
        fprintf(stderr, "jmp -> %d", in->out);
        break;
    case I_SAVE:
        fprintf(stderr, "save %d -> %d", in->slot, in->out);
        break;
    case I_ASSERT:
        if (in->assert_kind == A_BEGIN_TEXT)
            fprintf(stderr, "assert begin-text -> %d", in->out);
        else
            fprintf(stderr, "assert end-text -> %d", in->out);
        break;
    case I_NOP:
        fprintf(stderr, "nop -> %d", in->out);
        break;
    case I_MATCH:
        fprintf(stderr, "match");
        break;
    }
    fprintf(stderr, "\n");
}

static void stage_program(int root)
{
    int sroot;
    Frag all;
    int match;
    int i;

    fprintf(stderr, "== program ==\n");
    sroot = simp(root);
    print_flat_tree(sroot);
    ninst = 0;
    memset(insts, 0, sizeof insts);
    all = compile_node(sroot);
    match = new_inst(I_MATCH);
    all = cat(all, frag_at(match, pl_none()));
    start_pc = all.begin;
    fprintf(stderr, "program: %d instructions, start %d\n", ninst, start_pc);
    for (i = 0; i < ninst; i++)
        print_inst(i);
    fprintf(stderr, "\n");
}

/* ------------------------------------------------------------------ */
/* Pike VM                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    int pc;
    int cap[MAX_CP];
} Thread;

typedef struct {
    Thread t[MAX_INST];
    int n;
    unsigned char seen[MAX_INST];
} ThreadList;

typedef struct {
    int pc;
    int cap[MAX_CP];
} Pending;

typedef struct {
    int len;
    int steps;
    int have_cand;
    int cand_start;
    int cand_end;
    int cand_cap[MAX_CP];
} Pike;

typedef struct {
    int found;
    int start;
    int end;
    int cap[MAX_CP];
    int steps;
} MatchResult;

static int assert_holds(AssertKind kind, int pos, int len)
{
    if (kind == A_BEGIN_TEXT)
        return pos == 0;
    return pos == len;
}

/* Follow every empty transition from pc and append the ByteRange and Match
 * states it reaches, in priority order. The stack is explicit, so a long
 * a* cannot overflow the C stack. */
static void add_thread(Pike *pk, ThreadList *l, int pc, const int *cap, int pos)
{
    Pending stack[MAX_INST];
    int sp = 0;
    int cur[MAX_CP];

    memcpy(cur, cap, sizeof cur);
    for (;;) {
        pk->steps++;
        if (!l->seen[pc]) {
            l->seen[pc] = 1;
            switch (insts[pc].kind) { // GCOVR_EXCL_BR_LINE (every InstKind has a case)
            case I_BYTE:
                l->t[l->n].pc = pc;
                memcpy(l->t[l->n].cap, cur, sizeof cur);
                l->n++;
                break;
            case I_ALT:
                stack[sp].pc = insts[pc].out1;
                memcpy(stack[sp].cap, cur, sizeof cur);
                sp++;
                pc = insts[pc].out;
                continue;
            case I_JMP:
                pc = insts[pc].out;
                continue;
            case I_SAVE:
                cur[insts[pc].slot] = pos;
                pc = insts[pc].out;
                continue;
            case I_ASSERT:
                if (assert_holds(insts[pc].assert_kind, pos, pk->len)) {
                    pc = insts[pc].out;
                    continue;
                }
                break;
            case I_NOP:
                pc = insts[pc].out;
                continue;
            case I_MATCH:
                /* The program has one Match instruction and the list is
                 * deduplicated, so this position has one candidate. */
                pk->have_cand = 1;
                pk->cand_start = cur[0];
                pk->cand_end = pos;
                memcpy(pk->cand_cap, cur, sizeof cur);
                break;
            }
        }
        if (sp == 0)
            break;
        sp--;
        pc = stack[sp].pc;
        memcpy(cur, stack[sp].cap, sizeof cur);
    }
}

static void print_caps(const int *cap)
{
    int g;
    for (g = 1; g <= ngroups; g++) {
        fprintf(stderr, " g%d=(", g);
        if (cap[2 * g] < 0)
            fprintf(stderr, "?");
        else
            fprintf(stderr, "%d", cap[2 * g]);
        fprintf(stderr, ",");
        if (cap[2 * g + 1] < 0)
            fprintf(stderr, "?");
        else
            fprintf(stderr, "%d", cap[2 * g + 1]);
        fprintf(stderr, ")");
    }
}

static void print_list(const ThreadList *l, int pos)
{
    int i;
    fprintf(stderr, "  pos %d  threads %d:", pos, l->n);
    if (l->n == 0)
        fprintf(stderr, " -");
    for (i = 0; i < l->n; i++) {
        fprintf(stderr, " %d(start=%d", l->t[i].pc, l->t[i].cap[0]);
        print_caps(l->t[i].cap);
        fprintf(stderr, ")");
    }
    fprintf(stderr, "\n");
}

static void pike_run(const char *hay, int len, MatchResult *res)
{
    Pike pk;
    ThreadList run;
    ThreadList list;
    ThreadList next;
    int pos;
    int i;

    memset(&pk, 0, sizeof pk);
    pk.len = len;
    memset(&run, 0, sizeof run);
    memset(&list, 0, sizeof list);
    memset(&next, 0, sizeof next);
    res->found = 0;
    res->steps = 0;

    for (pos = 0;; pos++) {
        if (!res->found) {
            /* a new start thread goes at the end, so it has the lowest
             * priority and cannot beat a match that started earlier */
            run.t[run.n].pc = start_pc;
            memset(run.t[run.n].cap, -1, sizeof run.t[run.n].cap);
            run.t[run.n].cap[0] = pos;
            run.n++;
        }

        memset(list.seen, 0, sizeof list.seen);
        list.n = 0;
        pk.have_cand = 0;
        for (i = 0; i < run.n; i++)
            add_thread(&pk, &list, run.t[i].pc, run.t[i].cap, pos);

        print_list(&list, pos);
        if (pk.have_cand) {
            fprintf(stderr, "  pos %d  match start=%d end=%d", pos, pk.cand_start,
                   pk.cand_end);
            print_caps(pk.cand_cap);
            fprintf(stderr, "\n");
            /* Leftmost is fixed by the seed order and the cull, and the
             * end only grows, so every candidate is at least as good. */
            res->found = 1;
            res->start = pk.cand_start;
            res->end = pk.cand_end;
            memcpy(res->cap, pk.cand_cap, sizeof res->cap);
        }

        if (pos == len)
            break;

        next.n = 0;
        for (i = 0; i < list.n; i++) {
            const Thread *t = &list.t[i];
            unsigned char c = (unsigned char)hay[pos];
            if (res->found && t->cap[0] > res->start) {
                pk.steps++;
                continue;
            }
            if (insts[t->pc].lo <= c && c <= insts[t->pc].hi) {
                pk.steps++;
                next.t[next.n].pc = insts[t->pc].out;
                memcpy(next.t[next.n].cap, t->cap, sizeof t->cap);
                next.n++;
            }
        }
        run = next;
    }
    res->steps = pk.steps;
}

/* ------------------------------------------------------------------ */
/* Backtracking matcher                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *hay;
    int len;
    int steps;
    int found;
    int best_end;
    int best_cap[MAX_CP];
    int depth;
    int path_pc[MAX_PATH];
    int path_pos[MAX_PATH];
} Bt;

/* Try both arms of every Alt, depth first, out before out1. This is the
 * Spencer style recursive engine; the only addition is the empty-loop guard,
 * which stops a path that reaches the same instruction at the same position
 * twice (for example the inner loop of (a*)*). */
static void bt_run(Bt *b, int pc, int pos, int *cap)
{
    int i;
    b->steps++;
    for (i = 0; i < b->depth; i++) {
        if (b->path_pc[i] == pc && b->path_pos[i] == pos)
            return;
    }
    b->path_pc[b->depth] = pc;
    b->path_pos[b->depth] = pos;
    b->depth++;

    switch (insts[pc].kind) { // GCOVR_EXCL_BR_LINE (every InstKind has a case)
    case I_BYTE:
        if (pos < b->len && insts[pc].lo <= (unsigned char)b->hay[pos] &&
            (unsigned char)b->hay[pos] <= insts[pc].hi)
            bt_run(b, insts[pc].out, pos + 1, cap);
        break;
    case I_ALT:
        bt_run(b, insts[pc].out, pos, cap);
        bt_run(b, insts[pc].out1, pos, cap);
        break;
    case I_JMP:
        bt_run(b, insts[pc].out, pos, cap);
        break;
    case I_SAVE: {
        int slot = insts[pc].slot;
        int old = cap[slot];
        cap[slot] = pos;
        bt_run(b, insts[pc].out, pos, cap);
        cap[slot] = old;
        break;
    }
    case I_ASSERT:
        if (assert_holds(insts[pc].assert_kind, pos, b->len))
            bt_run(b, insts[pc].out, pos, cap);
        break;
    case I_NOP:
        bt_run(b, insts[pc].out, pos, cap);
        break;
    case I_MATCH:
        b->found = 1;
        if (pos > b->best_end) {
            b->best_end = pos;
            memcpy(b->best_cap, cap, sizeof b->best_cap);
        }
        break;
    }
    b->depth--;
}

static void bt_search(const char *hay, int len, MatchResult *res)
{
    int total = 0;
    int start;
    int cap[MAX_CP];

    res->found = 0;
    for (start = 0; start <= len; start++) {
        Bt b;
        memset(&b, 0, sizeof b);
        b.hay = hay;
        b.len = len;
        b.best_end = -1;
        memset(cap, -1, sizeof cap);
        cap[0] = start;
        bt_run(&b, start_pc, start, cap);
        total += b.steps;
        if (b.found) {
            res->found = 1;
            res->start = start;
            res->end = b.best_end;
            memcpy(res->cap, b.best_cap, sizeof res->cap);
            break;
        }
    }
    res->steps = total;
}

/* ------------------------------------------------------------------ */
/* Stages                                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *name;
    const char *pattern;
    int nhay;
    const char *hay[MAX_HAYSTACKS];
} Example;

static MatchResult pike_res[MAX_HAYSTACKS];
static MatchResult bt_res[MAX_HAYSTACKS];

static void stage_pattern(int root, const char *pattern)
{
    fprintf(stderr, "== pattern ==\n");
    fprintf(stderr, "pattern \"%s\"\n", pattern);
    fprintf(stderr, "capture groups %d\n", ngroups);
    print_tree(root, 1);
    fprintf(stderr, "\n");
}

static void stage_pike(const Example *ex)
{
    int i;
    fprintf(stderr, "== pike ==\n");
    for (i = 0; i < ex->nhay; i++) {
        int len = (int)strlen(ex->hay[i]);
        fprintf(stderr, "haystack %d \"%s\"\n", i, ex->hay[i]);
        pike_run(ex->hay[i], len, &pike_res[i]);
        if (pike_res[i].found)
            fprintf(stderr, "pike: %d steps, match %d %d\n", pike_res[i].steps,
                    pike_res[i].start, pike_res[i].end);
        else
            fprintf(stderr, "pike: %d steps, no match\n", pike_res[i].steps);
    }
}

static void stage_backtrack(const Example *ex)
{
    int i;
    fprintf(stderr, "== backtrack ==\n");
    for (i = 0; i < ex->nhay; i++) {
        int len = (int)strlen(ex->hay[i]);
        bt_search(ex->hay[i], len, &bt_res[i]);
        if (bt_res[i].found)
            fprintf(stderr, "backtrack: %d steps, match %d %d\n",
                    bt_res[i].steps, bt_res[i].start, bt_res[i].end);
        else
            fprintf(stderr, "backtrack: %d steps, no match\n",
                    bt_res[i].steps);
        fprintf(stderr, "compare: pike %d steps, backtrack %d steps\n",
                pike_res[i].steps, bt_res[i].steps);
    }
}

static void stage_run(const Example *ex)
{
    int i;
    for (i = 0; i < ex->nhay; i++) {
        if (pike_res[i].found)
            printf("pattern %d %d %d\n", i, pike_res[i].start,
                   pike_res[i].end);
        else
            printf("pattern %d none\n", i);
    }
}

static const Example examples[] = {
    {"literal", "he{2}l{1}lo",
     3, {"heello", "say heello!", "hello"}},
    {"classes", "[a-cx]+[^0-9]",
     3, {"abx!", "zz9", "9ab!"}},
    {"alternation", "a|ab|z{0}(c)",
     3, {"ab", "xab", "zc"}},
    {"star", "(a?b|c?)*d",
     2, {"ababababababababababd", "abababababababababab"}},
    {"captures", "(a+)(b+|x{0}y{0}|)",
     3, {"aabbbb", "aa", "bb"}},
    {"anchors", "^a.b$",
     3, {"axb", "xaxb", "axbx"}},
    {"blowup", "(a?){18}a{18}|x*",
     1, {"aaaaaaaaaaaaaaaaaa"}},
    {"threads",
     "((a|b|c|d|e|f|g|h|i|j|k|l|m|n|o|p|q|r|s|t|u|v|w|x|y|z|"
     "A|B|C|D|E|F|G|H|I|J|K|L|M|N|O|P|Q|R|S|T|U|V|W|X|Y|Z|"
     "0|1|2|3|4|5|6|7|8|9|!|#|%|&|'|,|-|/|:|;|<|=|>|_|~)*)@",
     3, {"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!#",
         "abcdefghijklmnopqrstuvwxyzABCDEF",
         "abc?def@gh"}},
};

int main(int argc, char **argv)
{
    const Example *ex = NULL;
    size_t i;
    int root;

    if (argc < 2)
        return 2;
    for (i = 0; i < sizeof examples / sizeof examples[0]; i++) {
        if (strcmp(examples[i].name, argv[1]) == 0)
            ex = &examples[i];
    }
    if (ex == NULL)
        return 2;

    root = parse_pattern(ex->pattern);
    stage_pattern(root, ex->pattern);
    stage_program(root);
    stage_pike(ex);
    stage_backtrack(ex);
    stage_run(ex);
    return 0;
}
