# terra

A cut-down Terra front end: a quote captures a term and the level-0 environment around it, an escape runs level-0 code and splices its value in, every binder is renamed to a fresh symbol, and only then is the specialized term typechecked, lowered and run.

## The idea

Terra is Lua with a second language inside it. Level 0 is Lua, which writes programs; level 1 is Terra, the programs it writes. A quote is the boundary: it builds a level-1 term now, while the level-0 code is still running, and `<escape>` reaches back into the level-0 environment to get a value.

- **A quote is a term, not text.** `stage_quote` prints the level-0 generator that will produce the escapes, the generator's environment (which stands in for the locals a quote captures; Terra records only the ones that actually appear), and the untyped term with a hole (`<escape n>`) at every splice point. Nothing is evaluated yet: the quote is data.
- **An escape is level-0 code inside the term.** `stage_specialize` runs the generator once per specialization. Its `emit` statements record a value and an environment snapshot, which is the entry's version of Terra installing an `emit` function into the local environment while an escape is checked. The recorded values are then spliced into a copy of the quote: an integer becomes a `luaobject`, an identifier becomes a name.
- **Renaming gives hygiene.** The specialized copy renames each function, parameter and binding to `$name#id`, where the id comes from one global counter, and resolves each reference in lexical scope. A level-1 binder named `i` and a level-0 variable named `i` cannot capture each other.
- **Typecheck runs once per specialization.** The untyped `{x = ..., y = ...}` constructor and its selects become a `pair` and field selects, and a spliced level-0 integer becomes `cast int` around a constant. (Terra instead splices an escaped number as a typed `constant` and reports an error for a `luaobject` that reaches a Terra expression.) The cache is keyed by the integer escape values, so a specialization that repeats an earlier key reuses its typed body instead of checking it again.
- **Lowering prunes, then flattens.** Functions reachable from `main` become a flat instruction list; a specialization no call reaches is dropped. That is the entry's version of Terra following the globals a function uses and compiling only what is ready.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_quote` | Prints the level-0 generator, the captured naming environment, and the untyped quoted term with escape holes |
| `stage_specialize` | Runs the generator for each specialization, prints each escape value with its environment, splices values into a copy of the quote, and renames every binder and reference to a fresh symbol |
| `stage_typecheck` | Resolves calls, converts untyped constructors, selects and spliced values, and reuses a cached typed body when the integer escape values repeat |
| `stage_lower` | Keeps the functions reachable from `main` and lowers each to a flat instruction list |
| `stage_run` | Interprets the instruction lists and prints the program's output, then reports the stage counters |

The entry generates no machine code and ignores the `code.bin` argument.

## The examples

The five conventional programs (`hello`, `arithmetic`, `branch`, `call`, `loop`) are the ones every entry shares, copied from [`distilled/clang`](../clang/). Two more are here for this design:

- `blocksize` specializes one quoted blocked loop nest at two block sizes. The level-0 generator recurses over the four loop levels and emits a different escape list for the block loops and the element loops, so the same quote becomes a nest with bounds 0, 8 and 4 and then one with bounds 0, 8 and 2. Both specialize to the same 2016.
- `twice` quotes a function that squares a constant, and specializes it at K=1 and K=2. A third specialization repeats K=1 under a different name: it has the same integer escape key, so typecheck reuses the first typed body, and lowering then drops it because `main` never calls that name.

## What it leaves out

No tokenizer or parser: each term is built by hand. The level-0 language is integer-only, with one `while` loop, `if`, calls and `emit`, and no return values; it is not a Lua VM, has no tables and no C API. Identifier escapes are integer indices into a per-example name table rather than Lua strings and `T.Symbol` objects. Typechecking covers `int`, `bool`, `pair`, `string` and `void`, with no floats, structs, arrays, pointers, methods, macros or multifunctions. There is no LLVM and no JIT: the flat instruction list and its interpreter stand in for the back end.

See [FIDELITY.md](FIDELITY.md) for the mapping to the Terra sources at the pinned commit, which files were read and which were not, the deliberate deviations, and the comparison with the real quote and specialization path.