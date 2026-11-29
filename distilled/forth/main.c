/*
 * forth: a cut-down version of jonesforth, Richard W.M. Jones's commented indirect-threaded
 * Forth for Linux.
 *
 * The whole language is a dictionary of words. A word's code field is either a primitive or
 * the interpreter DOCOL; a colon definition after it is a thread, a list of code-field
 * addresses. NEXT fetches the next cell of the current thread, EXECUTE jumps through its code
 * field, a colon word pushes the instruction pointer on the return stack, EXIT pops it.
 *
 * The compiler is made of the same words: `:` and `;` switch the STATE variable, and IF,
 * ELSE, THEN, BEGIN and UNTIL are ordinary colon definitions in the prelude below. They are
 * IMMEDIATE, so they run while another word is being compiled and use `,`, HERE, @ and ! to
 * append branch cells and back-fill their offsets. A user immediate word (POSTPONE) and a
 * defining word built from CREATE and DOES> work the same way.
 *
 * Usage: ./a.out <example> [code.bin]
 *   Prints the program's output on stdout and the intermediate form after each stage on
 *   stderr. The threaded code is the program; nothing is generated beyond it, so the code.bin
 *   argument is accepted and ignored.
 *
 * Stages:
 *   stage_dictionary  build the primitive dictionary and print it
 *   stage_compile     interpret the load tokens and compile the top-level thread, printing
 *                     every definition, its thread and the dictionary
 *   stage_execute     run the top-level thread in the inner interpreter, with a trace
 *   stage_run         write the collected program output
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------------------------------
 * Machine
 * ---------------------------------------------------------------------------------------- */

enum {
    MEM_SIZE = 4096,
    MAX_WORDS = 128,
    MAX_CODE = 160,
    MAX_TOKENS = 256,
    DSTACK_SIZE = 256,
    RSTACK_SIZE = 256,
    OUT_SIZE = 4096,
    TRACE_MAX = 48,

    /* Cell 0 of memory holds the compilation pointer, the Forth variable HERE. */
    VAR_HERE = 0,

    /* The flags live in the top bits of jonesforth's length byte. */
    F_IMMEDIATE = 0x80,
    F_HIDDEN = 0x20
};

enum code_kind {
    CF_PRIM,      /* the code field points at a primitive written in C */
    CF_COLON,     /* DOCOL and a thread, as in `: NAME ... ;` */
    CF_CREATE,    /* a word made by CREATE, whose code pushes its data address */
    CF_DOES_DEF,  /* the DOES> cell compiled into a defining word */
    CF_DOES       /* a word made by CREATE and then patched by DOES> */
};

enum prim {
    P_DUP, P_DROP, P_SWAP, P_OVER, P_ROT,
    P_ADD, P_SUB, P_MUL, P_DIV, P_MOD,
    P_EQ, P_LT, P_GT, P_ZEQ,
    P_FETCH, P_STORE, P_DOT, P_EMIT, P_CR,
    P_TOR, P_FROMR, P_RFETCH,
    P_COLON, P_SEMI, P_IMMEDIATE, P_LIT, P_BRANCH, P_ZBRANCH, P_EXIT,
    P_BACKSLASH, P_LPAREN,
    P_TICK, P_COMMA, P_CREATE, P_DOES, P_POSTPONE, P_RECURSE, P_HERE
};

struct code_field {
    const char *name;
    enum code_kind kind;
    enum prim prim;
    int body;    /* thread start, or the data address of a created word */
    int len;     /* thread length in cells, set by ; */
    int target;  /* the does-code of a DOES> cell or of a created word */
    int thread;  /* thread number, for the dump */
};

struct word {
    const char *name;
    int flags;
    int cfa;
    int link;    /* the previous word, the linked list of the dictionary */
};

struct example {
    const char *name;
    const char *const *load;
    const char *const *body;
};

struct forth {
    int mem[MEM_SIZE];
    struct word words[MAX_WORDS];
    int word_count;
    struct code_field code[MAX_CODE];
    int code_count;
    int latest;
    int state;
    int thread_count;

    int dstack[DSTACK_SIZE];
    int dsp;
    int rstack[RSTACK_SIZE];
    int rsp;

    int ip;
    int lit_cfa;
    int exit_cfa;
    int comma_cfa;

    const char *const *tokens;
    int token_count;
    int token_pos;

    char out[OUT_SIZE];
    int out_len;

    int main_start;
    int main_len;

    int trace;
    int steps;
    int branch;       /* -1 not a branch, 0 not taken, 1 taken */
    int branch_target;
};

/* ------------------------------------------------------------------------------------------
 * Small helpers
 * ---------------------------------------------------------------------------------------- */

static void push(struct forth *f, int value)
{
    f->dstack[f->dsp] = value;
    f->dsp = f->dsp + 1;
}

static int pop(struct forth *f)
{
    f->dsp = f->dsp - 1;
    return f->dstack[f->dsp];
}

static void rpush(struct forth *f, int value)
{
    f->rstack[f->rsp] = value;
    f->rsp = f->rsp + 1;
}

static int rpop(struct forth *f)
{
    f->rsp = f->rsp - 1;
    return f->rstack[f->rsp];
}

static void out_char(struct forth *f, int c)
{
    f->out[f->out_len] = (char)c;
    f->out_len = f->out_len + 1;
}

/* Only non-negative values are printed, as the examples never produce a negative one. */
static void out_number(struct forth *f, int value)
{
    char digits[16];
    int count = 0;
    unsigned int rest = (unsigned int)value;

    do {
        digits[count] = (char)('0' + (int)(rest % 10u));
        count = count + 1;
        rest = rest / 10u;
    } while (rest != 0u);

    while (count > 0) {
        count = count - 1;
        out_char(f, digits[count]);
    }
}

static const char *next_token(struct forth *f)
{
    const char *token = f->tokens[f->token_pos];
    f->token_pos = f->token_pos + 1;
    return token;
}

static int new_code(struct forth *f, const char *name, enum code_kind kind)
{
    int cfa = f->code_count;
    struct code_field *cf = &f->code[cfa];

    cf->name = name;
    cf->kind = kind;
    cf->prim = P_DUP;
    cf->body = 0;
    cf->len = 0;
    cf->target = 0;
    cf->thread = 0;
    f->code_count = cfa + 1;
    return cfa;
}

static int new_word(struct forth *f, const char *name, int flags, int cfa)
{
    int index = f->word_count;
    struct word *w = &f->words[index];

    w->name = name;
    w->flags = flags;
    w->cfa = cfa;
    w->link = f->latest;
    f->word_count = index + 1;
    f->latest = index;
    return index;
}

static int add_prim(struct forth *f, const char *name, int flags, enum prim prim)
{
    int cfa = new_code(f, name, CF_PRIM);
    f->code[cfa].prim = prim;
    new_word(f, name, flags, cfa);
    return cfa;
}

/* FIND: walk LATEST's linked list backwards, skipping hidden words. */
static int find_word(struct forth *f, const char *name)
{
    int index = f->latest;

    while (index >= 0) {
        if ((f->words[index].flags & F_HIDDEN) == 0) {
            if (strcmp(f->words[index].name, name) == 0) {
                return index;
            }
        }
        index = f->words[index].link;
    }
    return -1;
}

/* , (COMMA): append one cell at HERE and advance it, as jonesforth's comma does. */
static void append(struct forth *f, int cell)
{
    int here = f->mem[VAR_HERE];
    f->mem[here] = cell;
    f->mem[VAR_HERE] = here + 1;
}

/* ------------------------------------------------------------------------------------------
 * The dump: dictionary, threads and state
 * ---------------------------------------------------------------------------------------- */

static void print_state(struct forth *f)
{
    if (f->state != 0) {
        fprintf(stderr, "state=compiling\n");
    } else {
        fprintf(stderr, "state=interpreting\n");
    }
}

static void print_word(struct forth *f, int index)
{
    struct word *w = &f->words[index];
    struct code_field *cf = &f->code[w->cfa];
    int flags = w->flags;

    fprintf(stderr, "  %2d  %-10s flags=", index, w->name);
    if ((flags & F_IMMEDIATE) != 0) {
        fprintf(stderr, "immediate ");
    }
    if ((flags & F_HIDDEN) != 0) {
        fprintf(stderr, "hidden");
    }
    if ((flags & (F_IMMEDIATE | F_HIDDEN)) == 0) {
        fprintf(stderr, "-");
    }
    fprintf(stderr, "  cfa=%d", w->cfa);
    if (cf->kind == CF_COLON) {
        fprintf(stderr, " (colon, thread=%d)", cf->thread);
    } else if (cf->kind == CF_CREATE) {
        fprintf(stderr, " (create, data=%d)", cf->body);
    } else if (cf->kind == CF_DOES) {
        fprintf(stderr, " (does, code=cell %d, data=%d)", cf->target, cf->body);
    } else {
        fprintf(stderr, " (primitive)");
    }
    fprintf(stderr, "\n");
}

static void print_dictionary(struct forth *f)
{
    int index;

    fprintf(stderr, "  dictionary: %d words, latest=%d, here=%d, ", f->word_count, f->latest, f->mem[VAR_HERE]);
    print_state(f);
    for (index = 0; index < f->word_count; index = index + 1) {
        print_word(f, index);
    }
}

/*
 * Print the cells of a thread. A cell is a code-field index, except the cell after LIT, ' or
 * a branch, which is an inline value or offset; the walk decodes them the way NEXT does. The
 * return value is the target of a DOES> cell found in the thread, or -1.
 */
static int print_cells(struct forth *f, int start, int end, const char *label)
{
    int at = start;
    int does_target = -1;

    fprintf(stderr, "  %s:", label);
    while (at < end) {
        int cell = f->mem[at];
        struct code_field *cf = &f->code[cell];

        if (cf->kind == CF_PRIM && (cf->prim == P_LIT || cf->prim == P_TICK)) {
            int value = f->mem[at + 1];
            if (cf->prim == P_LIT) {
                fprintf(stderr, " %d:LIT{#%d}", cell, value);
            } else {
                fprintf(stderr, " %d:'{%d}", cell, value);
            }
            at = at + 2;
        } else if (cf->kind == CF_PRIM && (cf->prim == P_BRANCH || cf->prim == P_ZBRANCH)) {
            int offset = f->mem[at + 1];
            fprintf(stderr, " %d:", cell);
            if (cf->prim == P_BRANCH) {
                fprintf(stderr, "BRANCH");
            } else {
                fprintf(stderr, "0BRANCH");
            }
            fprintf(stderr, "{%+d}", offset);
            at = at + 2;
        } else {
            fprintf(stderr, " %d:%s", cell, cf->name);
            if (cf->kind == CF_DOES_DEF) {
                does_target = cf->target;
            }
            at = at + 1;
        }
    }
    fprintf(stderr, "\n");
    return does_target;
}

static void print_thread(struct forth *f, int cfa)
{
    struct code_field *cf = &f->code[cfa];
    char label[32];
    int does_target;

    snprintf(label, sizeof label, "thread %d", cf->thread);
    does_target = print_cells(f, cf->body, cf->body + cf->len, label);
    if (does_target >= 0) {
        print_cells(f, does_target, cf->body + cf->len, "does-code");
    }
}

/* ------------------------------------------------------------------------------------------
 * The inner interpreter
 * ---------------------------------------------------------------------------------------- */

static void dispatch(struct forth *f, int cfa)
{
    struct code_field *cf = &f->code[cfa];
    int a;
    int b;

    f->branch = -1;

    if (cf->kind == CF_COLON) {
        rpush(f, f->ip);
        f->ip = cf->body;
        return;
    }
    if (cf->kind == CF_CREATE) {
        push(f, cf->body);
        return;
    }
    if (cf->kind == CF_DOES) {
        push(f, cf->body);
        rpush(f, f->ip);
        f->ip = cf->target;
        return;
    }
    if (cf->kind == CF_DOES_DEF) {
        int made = f->latest;
        struct code_field *cc = &f->code[f->words[made].cfa];
        cc->kind = CF_DOES;
        cc->target = cf->target;
        f->ip = rpop(f);
        return;
    }

    switch (cf->prim) { // GCOVR_EXCL_BR_LINE: the default is unreachable; add_prim sets every primitive's prim
    case P_DUP:
        a = pop(f);
        push(f, a);
        push(f, a);
        break;
    case P_DROP:
        (void)pop(f);
        break;
    case P_SWAP:
        a = pop(f);
        b = pop(f);
        push(f, a);
        push(f, b);
        break;
    case P_OVER:
        a = f->dstack[f->dsp - 2];
        push(f, a);
        break;
    case P_ROT:
        a = pop(f);
        b = pop(f);
        {
            int c = pop(f);
            push(f, b);
            push(f, a);
            push(f, c);
        }
        break;
    case P_ADD:
        a = pop(f);
        b = pop(f);
        push(f, b + a);
        break;
    case P_SUB:
        a = pop(f);
        b = pop(f);
        push(f, b - a);
        break;
    case P_MUL:
        a = pop(f);
        b = pop(f);
        push(f, b * a);
        break;
    case P_DIV:
        a = pop(f);
        b = pop(f);
        push(f, b / a);
        break;
    case P_MOD:
        a = pop(f);
        b = pop(f);
        push(f, b % a);
        break;
    case P_EQ:
        a = pop(f);
        b = pop(f);
        if (a == b) {
            push(f, 1);
        } else {
            push(f, 0);
        }
        break;
    case P_LT:
        a = pop(f);
        b = pop(f);
        if (b < a) {
            push(f, 1);
        } else {
            push(f, 0);
        }
        break;
    case P_GT:
        a = pop(f);
        b = pop(f);
        if (b > a) {
            push(f, 1);
        } else {
            push(f, 0);
        }
        break;
    case P_ZEQ:
        a = pop(f);
        if (a == 0) {
            push(f, 1);
        } else {
            push(f, 0);
        }
        break;
    case P_FETCH:
        a = pop(f);
        push(f, f->mem[a]);
        break;
    case P_STORE:
        a = pop(f);
        b = pop(f);
        f->mem[a] = b;
        break;
    case P_DOT:
        a = pop(f);
        out_number(f, a);
        break;
    case P_EMIT:
        a = pop(f);
        out_char(f, a);
        break;
    case P_CR:
        out_char(f, '\n');
        break;
    case P_TOR:
        a = pop(f);
        rpush(f, a);
        break;
    case P_FROMR:
        a = rpop(f);
        push(f, a);
        break;
    case P_RFETCH:
        push(f, f->rstack[f->rsp - 1]);
        break;
    case P_COLON: {
        const char *name = next_token(f);
        int cfa2 = new_code(f, name, CF_COLON);
        int w;

        f->code[cfa2].body = f->mem[VAR_HERE];
        f->code[cfa2].thread = f->thread_count;
        f->thread_count = f->thread_count + 1;
        w = new_word(f, name, F_HIDDEN, cfa2);
        f->state = 1;
        fprintf(stderr, "  new word:");
        print_word(f, w);
        print_state(f);
        break;
    }
    case P_SEMI: {
        int w = f->latest;
        int cfa2 = f->words[w].cfa;
        int here;

        append(f, f->exit_cfa);
        here = f->mem[VAR_HERE];
        f->code[cfa2].len = here - f->code[cfa2].body;
        f->words[w].flags = f->words[w].flags & ~F_HIDDEN;
        f->state = 0;
        print_thread(f, cfa2);
        print_dictionary(f);
        break;
    }
    case P_IMMEDIATE:
        f->words[f->latest].flags = f->words[f->latest].flags ^ F_IMMEDIATE;
        break;
    case P_LIT:
        a = f->mem[f->ip];
        f->ip = f->ip + 1;
        push(f, a);
        break;
    case P_BRANCH:
        a = f->mem[f->ip];
        f->branch = 1;
        f->branch_target = f->ip + a;
        f->ip = f->ip + a;
        break;
    case P_ZBRANCH:
        a = pop(f);
        if (a == 0) {
            b = f->mem[f->ip];
            f->branch = 1;
            f->branch_target = f->ip + b;
            f->ip = f->ip + b;
        } else {
            f->branch = 0;
            f->branch_target = f->ip + 1;
            f->ip = f->ip + 1;
        }
        break;
    case P_EXIT:
        f->ip = rpop(f);
        break;
    case P_BACKSLASH: {
        const char *token = next_token(f);
        while (strcmp(token, "\n") != 0) {
            token = next_token(f);
        }
        break;
    }
    case P_LPAREN: {
        const char *token = next_token(f);
        while (strcmp(token, ")") != 0) {
            token = next_token(f);
        }
        break;
    }
    case P_TICK:
        a = f->mem[f->ip];
        f->ip = f->ip + 1;
        push(f, a);
        break;
    case P_COMMA:
        a = pop(f);
        append(f, a);
        break;
    case P_CREATE: {
        const char *name = next_token(f);
        int cfa2 = new_code(f, name, CF_CREATE);

        f->code[cfa2].body = f->mem[VAR_HERE];
        new_word(f, name, 0, cfa2);
        break;
    }
    case P_DOES: {
        int cfa2 = new_code(f, "DOES>", CF_DOES_DEF);

        f->code[cfa2].target = f->mem[VAR_HERE] + 1;
        append(f, cfa2);
        break;
    }
    case P_POSTPONE: {
        const char *token = next_token(f);
        int w = find_word(f, token);

        if ((f->words[w].flags & F_IMMEDIATE) != 0) {
            append(f, f->words[w].cfa);
        } else {
            append(f, f->lit_cfa);
            append(f, f->words[w].cfa);
            append(f, f->comma_cfa);
        }
        break;
    }
    case P_RECURSE:
        append(f, f->words[f->latest].cfa);
        break;
    case P_HERE:
        push(f, VAR_HERE);
        break;
    }
}

/* Run one word to completion, for an immediate word executed during compilation. */
static void run_word(struct forth *f, int cfa)
{
    f->ip = -1;
    dispatch(f, cfa);
    while (f->ip >= 0) {
        int cell = f->mem[f->ip];
        f->ip = f->ip + 1;
        dispatch(f, cell);
    }
}

/* ------------------------------------------------------------------------------------------
 * stage_dictionary
 * ---------------------------------------------------------------------------------------- */

static void stage_dictionary(struct forth *f)
{
    fprintf(stderr, "== stage 1: dictionary ==\n");
    f->latest = -1;
    f->mem[VAR_HERE] = 1;

    add_prim(f, "DUP", 0, P_DUP);
    add_prim(f, "DROP", 0, P_DROP);
    add_prim(f, "SWAP", 0, P_SWAP);
    add_prim(f, "OVER", 0, P_OVER);
    add_prim(f, "ROT", 0, P_ROT);
    add_prim(f, "+", 0, P_ADD);
    add_prim(f, "-", 0, P_SUB);
    add_prim(f, "*", 0, P_MUL);
    add_prim(f, "/", 0, P_DIV);
    add_prim(f, "MOD", 0, P_MOD);
    add_prim(f, "=", 0, P_EQ);
    add_prim(f, "<", 0, P_LT);
    add_prim(f, ">", 0, P_GT);
    add_prim(f, "0=", 0, P_ZEQ);
    add_prim(f, "@", 0, P_FETCH);
    add_prim(f, "!", 0, P_STORE);
    add_prim(f, ".", 0, P_DOT);
    add_prim(f, "EMIT", 0, P_EMIT);
    add_prim(f, "CR", 0, P_CR);

    add_prim(f, ">R", 0, P_TOR);
    add_prim(f, "R>", 0, P_FROMR);
    add_prim(f, "R@", 0, P_RFETCH);

    add_prim(f, ":", 0, P_COLON);
    add_prim(f, ";", F_IMMEDIATE, P_SEMI);
    add_prim(f, "IMMEDIATE", F_IMMEDIATE, P_IMMEDIATE);
    f->lit_cfa = add_prim(f, "LIT", 0, P_LIT);
    add_prim(f, "BRANCH", 0, P_BRANCH);
    add_prim(f, "0BRANCH", 0, P_ZBRANCH);
    f->exit_cfa = add_prim(f, "EXIT", 0, P_EXIT);

    add_prim(f, "\\", F_IMMEDIATE, P_BACKSLASH);
    add_prim(f, "(", F_IMMEDIATE, P_LPAREN);

    add_prim(f, "'", 0, P_TICK);
    f->comma_cfa = add_prim(f, ",", 0, P_COMMA);
    add_prim(f, "CREATE", 0, P_CREATE);
    add_prim(f, "DOES>", F_IMMEDIATE, P_DOES);
    add_prim(f, "POSTPONE", F_IMMEDIATE, P_POSTPONE);
    add_prim(f, "RECURSE", F_IMMEDIATE, P_RECURSE);
    add_prim(f, "HERE", 0, P_HERE);

    print_dictionary(f);
}

/* ------------------------------------------------------------------------------------------
 * stage_compile
 * ---------------------------------------------------------------------------------------- */

/* The control structures are ordinary colon definitions, as in jonesforth.f. */
static const char *const prelude[] = {
    ":", "IF", "IMMEDIATE", "'", "0BRANCH", ",", "HERE", "@", "0", ",", ";",
    ":", "THEN", "IMMEDIATE", "DUP", "HERE", "@", "SWAP", "-", "SWAP", "!", ";",
    ":", "ELSE", "IMMEDIATE", "'", "BRANCH", ",", "HERE", "@", "0", ",", "SWAP", "DUP",
    "HERE", "@", "SWAP", "-", "SWAP", "!", ";",
    ":", "BEGIN", "IMMEDIATE", "HERE", "@", ";",
    ":", "UNTIL", "IMMEDIATE", "'", "0BRANCH", ",", "HERE", "@", "-", ",", ";",
    NULL
};

/*
 * INTERPRET: read a token, find it, and either run it or compile it. An immediate word is
 * always run; in compile state every other word and number is appended to the current
 * thread, and in interpret state it runs at once. This is jonesforth's toploop, minus WORD.
 */
static void interpret(struct forth *f)
{
    while (f->token_pos < f->token_count) {
        const char *token = next_token(f);
        int w = find_word(f, token);

        if (w >= 0) {
            if ((f->words[w].flags & F_IMMEDIATE) != 0 || f->state == 0) {
                run_word(f, f->words[w].cfa);
            } else {
                append(f, f->words[w].cfa);
            }
        } else {
            int value = (int)strtol(token, NULL, 10);
            if (f->state != 0) {
                append(f, f->lit_cfa);
                append(f, value);
            } else {
                push(f, value);
            }
        }
    }
}

static int token_length(const char *const *list)
{
    int count = 0;

    while (list[count] != NULL) {
        count = count + 1;
    }
    return count;
}

static void stage_compile(struct forth *f, const struct example *example)
{
    const char *load[MAX_TOKENS];
    int load_count = 0;
    int index;

    fprintf(stderr, "== stage 2: compile ==\n");

    for (index = 0; prelude[index] != NULL; index = index + 1) {
        load[load_count] = prelude[index];
        load_count = load_count + 1;
    }
    for (index = 0; example->load[index] != NULL; index = index + 1) {
        load[load_count] = example->load[index];
        load_count = load_count + 1;
    }

    f->tokens = load;
    f->token_count = load_count;
    f->token_pos = 0;
    interpret(f);
    print_state(f);

    /* The top level is compiled into one thread instead of being run token by token. */
    f->state = 1;
    f->main_start = f->mem[VAR_HERE];
    f->tokens = example->body;
    f->token_count = token_length(example->body);
    f->token_pos = 0;
    interpret(f);
    append(f, f->exit_cfa);
    f->main_len = f->mem[VAR_HERE] - f->main_start;
    f->state = 0;

    fprintf(stderr, "  top-level thread:\n");
    print_cells(f, f->main_start, f->main_start + f->main_len, "main");
    print_dictionary(f);
}

/* ------------------------------------------------------------------------------------------
 * stage_execute
 * ---------------------------------------------------------------------------------------- */

static void stage_execute(struct forth *f)
{
    fprintf(stderr, "== stage 3: execute ==\n");
    f->dsp = 0;
    f->rsp = 0;
    rpush(f, -1);
    f->ip = f->main_start;
    f->trace = 1;
    f->steps = 0;

    while (f->ip >= 0) {
        int at = f->ip;
        int cell = f->mem[at];
        int depth = f->dsp;
        int rdepth = f->rsp;
        int traced = f->steps < TRACE_MAX;

        f->ip = at + 1;

        if (traced) {
            fprintf(stderr, "  %3d  cell %4d  %-10s d=%d r=%d\n", f->steps + 1, at, f->code[cell].name, depth, rdepth);
        } else if (f->steps == TRACE_MAX) {
            fprintf(stderr, "  trace stops after %d steps\n", TRACE_MAX);
        }

        f->steps = f->steps + 1;
        dispatch(f, cell);

        if (traced && f->branch >= 0) {
            if (f->branch == 1) {
                fprintf(stderr, "        branch taken -> cell %d\n", f->branch_target);
            } else {
                fprintf(stderr, "        branch not taken\n");
            }
        }
    }
    fprintf(stderr, "  executed %d words\n", f->steps);
}

/* ------------------------------------------------------------------------------------------
 * stage_run
 * ---------------------------------------------------------------------------------------- */

static void stage_run(struct forth *f)
{
    (void)fwrite(f->out, 1, (size_t)f->out_len, stdout);
}

/* ------------------------------------------------------------------------------------------
 * Examples: the load tokens of a program, then its top-level tokens
 * ---------------------------------------------------------------------------------------- */

static const char *const hello_load[] = {
    "(", "hello", "world", ")", "\\", "rest", "of", "the", "line", "\n",
    NULL
};

static const char *const hello_body[] = {
    "72", "EMIT", "101", "EMIT", "108", "EMIT", "108", "EMIT", "111", "EMIT",
    "44", "EMIT", "32", "EMIT", "119", "EMIT", "111", "EMIT", "114", "EMIT",
    "108", "EMIT", "100", "EMIT", "33", "EMIT", "CR",
    NULL
};

static const char *const arithmetic_load[] = {
    ":", "GRIND",
    "9", "4", "/", "DROP",
    "9", "4", "MOD", "DROP",
    "3", "3", "=", "DROP",
    "3", "4", "=", "DROP",
    "3", "4", "<", "DROP",
    "4", "3", ">", "DROP",
    "3", "4", ">", "DROP",
    "1", "2", "3", "ROT", "DROP", "DROP", "DROP",
    "7", ">R", "R@", "R>", "DROP",
    ";",
    "GRIND",
    NULL
};

static const char *const arithmetic_body[] = {
    "2", "3", "+", "4", "*", "6", "-", ".", "CR",
    NULL
};

static const char *const branch_load[] = {
    NULL
};

static const char *const branch_body[] = {
    "3", "5", "<", "IF", "5", ".", "ELSE", "3", ".", "THEN", "CR",
    NULL
};

static const char *const call_load[] = {
    ":", "FACT",
    "DUP", "2", "<", "IF", "DROP", "1",
    "ELSE", "DUP", "1", "-", "RECURSE", "*", "THEN",
    ";",
    NULL
};

static const char *const call_body[] = {
    "5", "FACT", ".", "CR",
    NULL
};

static const char *const loop_load[] = {
    NULL
};

static const char *const loop_body[] = {
    "0", "10", "BEGIN", "SWAP", "OVER", "+", "SWAP", "1", "-", "DUP", "0=", "UNTIL",
    "DROP", ".", "CR",
    NULL
};

/*
 * Deep recursion: SUM keeps the number it has to add back on the return stack and calls
 * itself on its own thread, so a run of 120 costs one return cell per >R and one per
 * colon-word call, and one data cell per frame waiting for its result.
 */
static const char *const deep_load[] = {
    ":", "SUM",
    "DUP", "0=", "IF", "DROP", "0",
    "ELSE", "DUP", ">R", "1", "-", "RECURSE", "R>", "+",
    "THEN",
    ";",
    NULL
};

static const char *const deep_body[] = {
    "120", "SUM", ".", "CR",
    NULL
};

static const char *const immediate_load[] = {
    ":", "UNLESS", "POSTPONE", "0=", "POSTPONE", "IF", ";", "IMMEDIATE",
    ":", "SHOW", "0", "UNLESS", "0", ".", "CR", "THEN", "42", ".", "CR", ";",
    NULL
};

static const char *const immediate_body[] = {
    "SHOW",
    NULL
};

static const char *const does_load[] = {
    ":", "CONST", "CREATE", ",", "DOES>", "@", ";",
    ":", "VAR", "CREATE", "0", ",", "DOES>", ";",
    "10", "CONST", "TEN",
    "20", "CONST", "TWENTY",
    "VAR", "X", "7", "X", "!",
    "CREATE", "Y", "0", ",", "7", "Y", "!",
    NULL
};

static const char *const does_body[] = {
    "TEN", ".", "CR", "TWENTY", ".", "CR", "X", "@", ".", "CR",
    "Y", "@", ".", "CR",
    NULL
};

static const struct example examples[] = {
    {"hello", hello_load, hello_body},
    {"arithmetic", arithmetic_load, arithmetic_body},
    {"branch", branch_load, branch_body},
    {"call", call_load, call_body},
    {"loop", loop_load, loop_body},
    {"deep", deep_load, deep_body},
    {"immediate", immediate_load, immediate_body},
    {"does", does_load, does_body}
};

static const struct example *select_example(const char *name)
{
    int count = (int)(sizeof examples / sizeof examples[0]);
    int index;

    for (index = 0; index < count; index = index + 1) {
        if (strcmp(examples[index].name, name) == 0) {
            return &examples[index];
        }
    }
    return NULL;
}

int main(int argc, char **argv)
{
    static struct forth vm;
    const struct example *example;

    if (argc < 2) {
        return 2;
    }
    example = select_example(argv[1]);
    if (example == NULL) {
        return 2;
    }
    /* argv[2], the code.bin path, is accepted and ignored: threaded code is not machine code. */
    stage_dictionary(&vm);
    stage_compile(&vm, example);
    stage_execute(&vm);
    stage_run(&vm);
    return 0;
}
