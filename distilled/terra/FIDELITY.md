# Fidelity: terra

Real design being mimicked: Terra's multistage compilation, where a quote captures a level-1 term together with the level-0 (Lua) environment around it, escapes run level-0 code during specialization, and only the specialized term is typechecked and lowered.

Reference material used:

- Source: `https://github.com/terralang/terra` at commit `bb02b253176792976932f4eed1ed8e16db98906a`, a scratch checkout with the files under `src/`. Files read: `src/terralib.lua`, `src/lparser.cpp`, `src/tcompiler.cpp`, `src/tcompilerstate.h`, `src/tkind.h` and `src/tobj.h`.
- Not read: the LLVM code-generation path beyond the function-emission entry in `tcompiler.cpp`, the JIT and object-file write (`src/tjit*`, `src/tcwriter*`), the parser's expression and statement grammar apart from the quote and escape productions, and the C API in `src/tc*.cpp`. The real implementation was not built or run, so the comparison below rests on the read source only.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_quote` | A quote, and the environment it captures | `src/lparser.cpp` (`doquote`, `blockescape`, `print_captured_locals`), `src/terralib.lua` (`terra.newenvironment`, `terra.newquote`, `terra.definequote`) | A level-1 term built while level 0 runs, a recorded naming environment, and escape holes that are not evaluated yet. The dump prints the generator, the captured names, and the untyped term | The parser. Terms are built by hand, and a "quote" is one of the example builders rather than a parsed `` ` `` or `quote` block. No `terra._trees` table, no function environments and no upvalue closure: the captured names are a plain list |
| `stage_specialize` | Specializing a quote: run the escapes, splice, then rename | `src/terralib.lua` (`preprocessquote`-style environment handling in `checkluaexpression`, `terra.newsymbol`, the `escapedident` cleanup in `asterraexpression`); `src/lparser.cpp` (`print_captured_locals`) | The level-0 generator runs once per specialization, `emit` records a value and an environment snapshot, each recorded value is spliced into a fresh copy of the term, and every binder and reference gets a fresh `$name#id` | The real environment is a metatable chain over the Lua globals with an installed `emit` function. Here it is a flat slot array and an `emit` statement in a tiny integer language. Identifier escapes are integer indices into a per-example name table, not Lua strings wrapped in `T.Symbol` |
| `stage_typecheck` | Typechecking the specialized term | `src/terralib.lua` (`typecheck`, `checkexp`, `checkluaexpression`, the `luaobject` removal, `constructoru` and `selectu` cleanup) | Calls resolve to a declaration and get the callee's return type, an untyped `{x, y}` becomes a `pair`, an untyped select becomes an `int` field select, and a spliced `luaobject` becomes an `int` cast. The check runs once per specialization and a repeated escape key reuses the earlier result | Full Terra types (structs, arrays, pointers, functions as values, tuples), overload resolution and multifunctions, macros, `__get`/`__set` metamethods, and the whole of `terra.types`. Only `int`, `bool`, `pair`, `string` and `void` exist |
| `stage_lower` | Following the functions a program uses, then lowering them | `src/tcompiler.cpp` (`readytocompile` in `terralib.lua` decides order; `TerraFunctionState`, `emitBody`, the lowlink/SCC loop in `tcompiler.cpp`) | Functions reachable from `main` are lowered, each to a flat instruction list with labels resolved to instruction indices, and unreachable specializations are dropped | LLVM IR, the strongly connected component traversal for optimization, and the `LLVMModule` and function-state bookkeeping. The instruction list is this entry's own IR, interpreted instead of compiled |
| `stage_run` | Running compiled Terra code | Not read beyond the emission path. This stage is the entry's own stand-in | The flat instruction lists run, prints go to stdout, and the stage counters are reported | Machine code, the JIT, calls into real C, and the LLVM execution engine. The interpreter has no registers in memory, no calling convention and no stack frames |

## Deliberate deviations

- The term is built by hand, one builder per example, because the repo leaves the tokenizer and parser out. The quote is a builder function, not a parsed syntax form.
- The level-0 language is integer-only: `set`, `while`, `if`, `call` and `emit`, with no return values, tables, strings or C API. A generator's only side effect is `emit`, which is the part of Lua that matters for specialization. Generators sequence their effects with statements such as `s_call`, so a call cannot appear inside an argument list.
- Escapes are `N_ESCAPE`/`N_ESCIDENT` nodes in the term and `S_EMIT` statements in level 0. Terra's level-0 `emit` takes any value and the typechecker decides what it is. Here an emit is tagged int or ident when it is written, and only those two kinds splice.
- Identifier escapes carry an integer index into a per-example name table instead of a Lua string and a `T.Symbol`. Two specializations emit different indices for the same quoted hole, which is how `blocksize` and `twice` produce differently named functions from one quote.
- The environment snapshot records the generator's slots as name/value pairs, capped by `MAX_SLOTS`, so the dump can show what each escape saw. Terra's `print_captured_locals` captures only the locals that actually appear; this entry captures the whole slot array of the running generator.
- Hygiene is one global counter over functions, parameters, `var` bindings and `entry main`, matching `terra.newsymbol`'s single `identcount`. Scope lookup is lexical, and a reference that does not resolve is printed as free and resolved during typechecking against the declared functions.
- The typecheck cache is keyed by the quoted template id and the integer escape values, so two specializations with the same ints share a typed body. Terra memoizes a quote's specialization differently, in the Lua tables behind `asterraexpression`; this entry's key is a deliberate simplification.
- The list of reachable functions is computed from the lowered instruction lists, not from the `globalsused` list that `readytocompile` walks, and there is no cost or delay to compiling an unused specialization beyond typing it.
- The entry has no `code.bin` output. The optional path is accepted and ignored.
- The dumps are deterministic and byte-identical between gcc and clang. No unsigned arithmetic depends on evaluation order, and no two side-effecting calls share an argument list or an initializer list.

## Comparison with the real Terra

- **Quotes and escapes.** `lparser.cpp` writes a quote into a Lua closure that calls `terra.definequote` with the captured locals, and an escape is `embeddedcode` compiled into a function that runs with the environment's `__index` chain. This entry keeps the shape (a term plus captured names, an escape evaluated at specialization time) and replaces the Lua closure and metatables with a fixed slot array. The important property survives: the escape runs while the quote is being specialized, not when the term later runs.
- **Specialization.** In `terralib.lua` the escaped expression is evaluated through `evalluaexpression`, and `asterraexpression` then splices the returned value into the tree, removing `luaobject` nodes while typechecking. This entry's `stage_specialize` does the splice first and leaves the `luaobject` for `stage_typecheck` to cast, which is closer to the split between `newquote` and `typecheck` than to a single pass.
- **Hygiene.** `terra.newsymbol` allocates from one global `identcount`, and `T.Symbol.__tostring` prints `$name`. The `$name#id` form in this entry's dump is that display plus the numeric id, so two binders with the same source name are visibly distinct in the dump.
- **Typechecking.** `terra.typecheck` walks the specialized tree with an environment of local types and returns a typed tree; it rejects a `luaobject` that survives the walk. This entry mirrors the rejection by making every `luaobject` become a cast in `check_expr`, but checks only int/bool/pair/string/void and has no overloads.
- **Lowering.** `tcompiler.cpp` emits LLVM IR per function and uses Tarjan lowlink numbers to optimize each strongly connected component. This entry emits a flat instruction list and prunes with a reachability walk, which is a much smaller version of the same "compile only what the entry point needs" idea.
- **What the examples show.** `blocksize` is the quote-and-specialize case: one quoted four-level loop nest, two block sizes, the same result from different escape values. `twice` is the cache case: two integer keys, one repeated, so the third specialization reuses a typed body and is then dropped because no call reaches it.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/terra/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-29 | The agent that wrote the entry (self review, no independent reviewer) | The six source files listed above | The quote, escape, rename, typecheck and reachability behaviour was checked against `terralib.lua`, `lparser.cpp` and `tcompiler.cpp`, and the examples were run under gcc and clang. The real Terra implementation was not built or run, so this is a comparison against source only, not against observed compiler output. The files listed as not read were not checked, and the overload, macro and LLVM parts of Terra were not. An independent review is still open |
