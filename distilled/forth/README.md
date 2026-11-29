# forth

A cut-down copy of jonesforth, Richard W.M. Jones's indirect-threaded Forth for Linux: one dictionary of words, and a compiler written in those same words.

## The idea

Forth has no compiler that is separate from the language. `:` does not enter a special compiling program; it switches the variable STATE, and the words that follow are appended to a thread by the ordinary word `,`. The output of that compilation is threaded code: a list of code-field addresses that the inner interpreter, NEXT, walks. This entry keeps that, and writes the tokens of each example by hand instead of reading source text.

- **Indirect threading.** A cell of a thread holds the address of a code field, not the address of the code itself. NEXT fetches the cell, jumps through the code field, and the code that it finds runs. A primitive's code field points at its C implementation. A colon word's code field runs DOCOL: it pushes the instruction pointer on the return stack and sets it to the start of the word's thread. EXIT pops the return stack back into the instruction pointer, so a call and a return are one push and one pop. The `deep` example sends SUM 120 levels down, so the same return stack holds 120 continuation addresses beside the 120 numbers that the word saves with `>R`, and a call or return that put its cell in the wrong place would be visible in the sum.
- **One dictionary for the compiler and the runtime.** `:`, `;`, `IMMEDIATE`, `CREATE`, `,`, `HERE`, `@` and `!` are words like DUP or `+`. `;` appends EXIT and switches STATE off; the entry also records the length of the new thread for its dump, which jonesforth does not store. The dictionary is a linked list through the previous word, and lookup skips hidden words, so a definition cannot see itself until `;` unhides it.
- **The control structures are Forth words.** IF, THEN, ELSE, BEGIN and UNTIL are ordinary colon definitions in the prelude. They are IMMEDIATE, so they run while another word is compiled. IF appends a 0BRANCH and a zero offset; THEN uses HERE, `@`, `!` and `-` to back-fill that offset. The branch offset is counted from the offset cell itself, so the same field can be patched by whichever word closes the structure.
- **An immediate word is a word that runs early.** jonesforth has no POSTPONE; the entry adds one, with two cases keyed on the immediate flag: a non-immediate word is compiled as LIT plus its code field plus `,`, so that it is compiled when the immediate word later runs, and an immediate word is compiled as its code field alone, so that it runs then. The `immediate` example uses POSTPONE to build UNLESS out of `0=` and IF, then uses UNLESS inside another definition.
- **A defining word makes other words.** CREATE makes a word whose code field pushes the data address that HERE had. DOES> patches the most recently created word so that its code field pushes that same data address and then runs the thread that follows the DOES> in the defining word. The `does` example builds CONST and VAR this way and instantiates both; a plain CREATE is instantiated too, so the dump shows a created word with no DOES> next to the patched ones.
- **Threaded code is the program, not an IR.** Nothing is lowered or generated after the thread is built: the cells that the compiler appends are exactly what the inner interpreter executes. There is no `code.bin`, because the threaded code is the output.

The top level is handled as jonesforth handles a file: the load tokens are interpreted, so a defining word runs and the words it makes are in the dictionary for the definitions that follow. The tokens of the top level itself are then compiled into one main thread, which is what `stage_execute` walks. jonesforth runs the top level token by token as it reads it; compiling it into a thread is a small deviation that gives the trace a top-level thread to follow, and it is listed in [FIDELITY.md](FIDELITY.md).

## Stages

- `stage_dictionary` builds the primitive dictionary and prints every word with its flags and code field.
- `stage_compile` interprets the load tokens, compiles the top-level thread, and prints each definition's thread decoded (code-field indices, with inline literals and branch offsets) and the dictionary after each definition.
- `stage_execute` runs the top-level thread in the inner interpreter and prints a bounded trace of the word, the depth of both stacks, and whether a branch was taken.
- `stage_run` writes the collected program output.

The entry is checked against the eight programs in [`examples/`](examples/): `hello`, `arithmetic`, `branch`, `call` and `loop`, whose Lua sources are shared with the other entries, plus `immediate`, `does` and `deep`. The stages and the trace are in `dumps/<example>/stages.txt`.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to the real source and the list of what was dropped. The short version: no tokenizer, no input buffer, no number base, no assembler, and the inner interpreter is C functions instead of machine code. jonesforth itself does not support DOES>; this entry adds a data-field pointer so that the defining-word example can show one. It also adds POSTPONE, which jonesforth does not have.