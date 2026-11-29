# Fidelity: forth

Real design being mimicked: jonesforth, Richard W.M. Jones's commented implementation of an indirect-threaded Forth for Linux/i386, made of an assembly kernel and a Forth prelude.

Reference material used:

- Source: `nornagon/jonesforth` at `d97a25bb0b06fb58da1975eac291f45618fd2ada`.
- Read in `jonesforth.S`: the dictionary layout and the flags `F_IMMED` (0x80), `F_HIDDEN` (0x20) and `F_LENMASK` (0x1f), the `NEXT` macro, `DOCOL` and `EXIT`, `LIT`, `BRANCH` and `0BRANCH`, `CREATE`, `,`, `:` and `;`, `IMMEDIATE`, `EXECUTE`, `INTERPRET`, and EMIT.
- Read in `jonesforth.f`: IF, THEN, ELSE, BEGIN, UNTIL, AGAIN, WHILE, REPEAT, UNLESS, LITERAL, [COMPILE], RECURSE, the `(` comment, CONSTANT, VARIABLE, ALLOT and CELLS, and the note that DOES> is not possible.
- Not read in depth: the i386 instruction sequences of the target code words (skimmed, not studied), the syscall wrappers, the string and number formatting words, the assembler and editor part of `jonesforth.f`, and the rest of that file.
- The real tool was not built or run. It is i386 assembly, and the entry was checked against the source only, so no output of the real tool was compared.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_dictionary` | The primitive dictionary and the header layout | `jonesforth.S`: the `defcode` and `defword` macros, the initial image, and `CREATE` | A word as a header with a name, a flags byte and a code field, linked to the previous word through LATEST. The immediate and hidden bits keep the real values. Lookup walks LATEST backwards and skips hidden words. A code field identifies either a primitive or a colon thread | The assembler macros and the loaded image. Names are C strings, not counted strings packed beside the code, so the length mask is unused. Code fields and thread cells are array indices, not addresses. Only the primitives the examples need are present; there is no WORD, KEY, TYPE, ABORT, string or assembler support |
| `stage_compile` | INTERPRET, the prelude, and the words that extend the compiler | `jonesforth.S`: `INTERPRET`, `:`, `;`, `IMMEDIATE`, and `COMMA`. `jonesforth.f`: IF, THEN, ELSE, BEGIN and UNTIL | STATE decides between executing a word and appending its code field. An immediate word runs in either state. A number is appended as LIT plus the value while compiling, and pushed while interpreting. `,` appends at HERE and advances it. The branch offsets are back-filled with `HERE`, `@`, `!` and `-`. `:` hides the new word; `;` appends EXIT and unhides it. POSTPONE is an addition (see the deviations): an immediate word is appended, a non-immediate one is wrapped in LIT and `,` | WORD and the input buffer: the tokens of each example are hardcoded arrays. The counted-string lookup and the number parser (here `strtol`, base 10 only). `[` and `]`. RECURSE is a primitive here instead of the Forth definition, and LITERAL and [COMPILE] are left out. AGAIN, WHILE, REPEAT, and the rest of the prelude. No compile-time errors or stack checks |
| `stage_execute` | NEXT and the inner interpreter | `jonesforth.S`: the `NEXT` macro, `DOCOL`, `EXIT`, `LIT`, `BRANCH` and `0BRANCH` | An instruction pointer that walks a thread, a return stack of continuation addresses, DOCOL pushing the pointer and moving it to the body, EXIT popping it, and inline literal and branch cells. The branch offset is added to the address of the offset cell, as in the real `add (%esi),%esi`. Dispatch goes through the code field of each cell | The machine registers and the assembly implementations; the ip, the stacks and memory are C arrays of integers. The addresses of the image are indices. jonesforth's top level is executed token by token while reading; here it is compiled into a thread first. The trace is this entry's own addition, capped at 48 executed cells so that the dump stays short and deterministic. No overflow or underflow checks |
| `stage_run` | The output words and the syscall layer | `jonesforth.S`: EMIT and the write syscall behind it. `jonesforth.f`: CR and `.` | Characters accumulate in program order, CR emits a newline, and `.` prints a non-negative integer in decimal | The syscalls and the terminal: output is a buffer written once at the end. No negative numbers, no number base, and no trailing space after `.` (jonesforth's `.` prints one). The examples use CR explicitly and their expected output comes from Lua |

## Deliberate deviations

- The top level is compiled into a thread instead of being executed token by token. Each example has load tokens, interpreted first so that defining words run and their words exist for later definitions, and body tokens, compiled with STATE on into one main thread. This is not how jonesforth reads a file, but it gives `stage_execute` a top-level thread to walk and leaves the behavior of the examples unchanged.
- DOES> needs a data-field pointer. `jonesforth.f` says outright that DOES> is not possible in jonesforth because there is no separate data pointer. This entry stores a data address in the code field of a created word, so CREATE, `,` and DOES> work as they do in standard Forth. The `does` example exists to show that addition, and its defining words (`CONST`, `VAR`) are written in Forth, not as primitives.
- A created word with no DOES> is a code field of its own (`CF_CREATE`), which pushes its data address. The `does` example instantiates one next to the patched ones.
- `:` and `;` are primitives with the effect of jonesforth's Forth definitions over CREATE, `,` and the hidden flag. The tokenizer that `:` needs in the real source (WORD) is the part the entry leaves out, so the two actions are folded into the primitives. The entry's `;` also records the length of the new thread, which jonesforth does not store, so that the dump can print the boundary.
- POSTPONE is not in jonesforth at all. The entry adds it as a primitive so that the `immediate` example can build an immediate word from existing ones, with the two cases keyed on the immediate flag: a non-immediate word is appended as LIT, its code field and `,`, and an immediate word is appended as its code field alone.
- The comments are simplified. `\` and `(` are primitives here that skip tokens; jonesforth handles `\` inside WORD, and its `(` is a Forth word that counts nested parentheses and reads characters with KEY, so the entry's `(` does not nest.
- The dictionary and the threads are arrays of indices, never pointers, so the dumps do not depend on the run or the compiler.
- The stacks and memory have fixed sizes, and the examples stay inside them: the return stack is 256 cells and `deep` uses 242 of them at its lowest call, so it is the one example that nearly reaches a limit, while the other examples stay near the bottom. There are no bounds checks, so a program that went past a limit would be wrong rather than rejected, and no error paths exist for a missing word or a bad number.
- The trace stops after 48 cells and says so. The `call`, `loop` and `deep` examples therefore show only the beginning of their recursion and loop, and the line after the trace gives the count of words that were actually executed.
- The `code.bin` argument is accepted and ignored: threaded code is the program, and no machine code is generated.
- Every side-effecting call (each `fprintf`, each write to a stack or memory cell) is split into its own statement, so gcc and clang produce byte-identical dumps.

## Comparison with jonesforth

The entry was checked against the source only. The real jonesforth was not assembled or run, so this is not a comparison of outputs.

- The header layout, the flag values, the hidden-until-semicolon rule, the thread cell as the address of a code field, DOCOL pushing the instruction pointer, EXIT popping it, and the inline cells of LIT, BRANCH and 0BRANCH all follow the source.
- The branch offset is relative to the offset cell itself, which matches `add (%esi),%esi` and the `HERE @ SWAP -` in THEN and ELSE.
- The prelude definitions are transcribed from `jonesforth.f` with the same words: IF compiles 0BRANCH and a dummy offset, THEN back-fills it, ELSE compiles BRANCH and patches the IF, BEGIN saves HERE, and UNTIL compiles 0BRANCH back to it.
- The `does` example cannot correspond to a runnable jonesforth program, because jonesforth says DOES> is impossible. It follows the standard Forth behavior that jonesforth describes but does not implement.
- The real `:` is a colon word over CREATE, LIT, `,`, HIDDEN and `]`; this entry's `:` is a primitive that performs the same steps, and its `;` likewise replaces the real definition over `,`, HIDDEN and `[`.
- `.` prints no trailing space here, while jonesforth's `.` does. The expected files come from Lua programs, which print a newline and no trailing space.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/forth/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-28 | The agent that wrote the entry (self review, no independent reviewer) | The jonesforth source files listed above, and the dumps of the seven examples | The dictionary, the compiler and the inner interpreter were checked by hand against the read parts of `jonesforth.S` and `jonesforth.f`, including the header layout, the flag values, the branch offsets and the prelude definitions. jonesforth was not built or run, so no real output was compared, and the system-call and formatting parts were not checked. The parts listed as not read were not checked. An independent review is still open |
| 2026-11-29 | An independent review (subagent, different session from the author) | `jonesforth.S` and `jonesforth.f` at `d97a25bb0b06fb58da1975eac291f45618fd2ada`, and the dumps of the seven examples | The stage mapping, the prelude definitions, the flag values, the branch offsets, the dictionary lookup and the deviations hold. Corrected: `.` and CR are in `jonesforth.f`, not `jonesforth.S`; POSTPONE does not exist in jonesforth, so it is an addition, not a primitive version of a Forth definition; `;` records a thread length that jonesforth does not store; the comment words `\` and `(` are simplified (no nesting); EMIT was added to the read list. Every example still passes |