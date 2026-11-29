# Fidelity: ravi

Real design being mimicked: Ravi, a Lua 5.3 fork that adds optional type annotations and a family of typed bytecode instructions while keeping Lua's bytecode and register machine.

Reference material used:

- Source: [dibyendumajumdar/ravi](https://github.com/dibyendumajumdar/ravi) (MIT) at `abe1eebf630971615afa087524c65f703fbcb13c` (downloaded file by file, no clone). Files read in part: `src/lobject.h` (the `ravi_type_map` bits and `RAVI_TM_*` macros), `src/lopcodes.h` (the `OP_RAVI_*` list and what each variant expects), `src/lcode.c` (`check_valid_store`, `luaK_storevar`, `codebinexpval` with the `RAVI_GEN_ARITH` and `RAVI_GEN_INT_OP` macros, `discharge2reg`), `src/lparser.c` (`raviY_typemap_string`, `parse_name`, `declare_localvar`, `parlist`, `fornum`, `forbody`, and where an `expdesc` gets its mask), `src/lvm.c` (the typed arithmetic handlers, including `OP_RAVI_DIVII`, and the generic arithmetic they mirror).
- Read only by search: `src/lopcodes.c` (the opcode names), `src/ravi_jitshared.c` (the names of the typed handlers that the LLVM JIT lowers; not the JIT itself).
- Not read: the lexer, the table, string and array parts of the type system, the parser for expressions other than the ones the examples use, the parts of `lvm.c` that implement tables, strings, metatables, calls, coroutines and errors, the garbage collector, the LLVM JIT backend, the C API and the build system.
- Ravi was not built or run. Everything below is from reading the Lua source.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_ast` | Lexer and parser, with the `expdesc` tree that Lua 5.3 builds | `lparser.c`, the descriptor in `lcode.h` | A typed program as a tree: annotated locals, `if`, `while`, numeric `for`, assignment, `return` and calls | The whole front end, since the trees are built by hand. Only the constructs the examples use, and one argument per call |
| `stage_typemap` | Type mask inference while the parser builds each `expdesc` | `lparser.c` (`parse_name`, `declare_localvar`, `parlist`, `fornum`, the mask writes in `codebinexpval`), `lobject.h` (`RAVI_TM_*`) | One bit per type; an annotated local gets its declared bit; an unannotated local stays `any`; a binary expression combines its operands' masks; a numeric `for` gives its variable the bounds' mask when they agree; division of two integers produces a number | Array, table, string-or-nil, function-or-nil and true/false-only masks, upvalues, multiple assignment and multiple returns, local inference from an initializer, and the mixed integer/number pairings (`FI` and `IF`). The entry only emits `II` and `FF` and sends a mixed pair to the generic opcode |
| `stage_check` | The store check of `check_valid_store`, called from `luaK_storevar` | `lcode.c` (`check_valid_store`, `luaK_storevar`) | An exact mask stores with a typed move; an `any` value gets `OP_RAVI_TOINT` or `OP_RAVI_TOFLT`; a disjoint mask is an error | The real compiler reports the error with `luaX_syntaxerror` and stops. This entry prints it and keeps a count, and demonstrates the rejection on a small program built inside the stage. Tables, arrays and the other annotated types. Calls, returns and indexed stores are not checked |
| `stage_bytecode` | Code generation (`luaK_codeABC`, `luaK_exp2RK`, `discharge2reg`) and the opcode set | `lcode.c` (`codebinexpval`, `discharge2reg`), `lopcodes.h` | One register file per function, a free-register pointer, one constant pool per function, the typed and generic opcode families in one instruction set, the typed move and conversion instructions, and the typed numeric `for` with step 1 | RK operands (a constant sits in the instruction's `k` field instead of sharing an operand field), constant folding, jump lists patched later, multiple results and a trailing call, upvalues, the real 32-bit instruction encoding, and every opcode the examples do not use. A call is static, by function index, with `print` as index 0 |
| `stage_run` | The `luaV_execute` dispatch loop and the `OP_RAVI_*` handlers | `lvm.c` | One loop over both families; fresh register windows for static calls; Lua's arithmetic in the generic handlers (integer plus integer stays an integer, `/` always produces a number); `OP_RAVI_DIVII` producing a number, as the real handler does; typed handlers that read operands without a tag check | Tags are still carried by every value, so a typed instruction could inspect one but does not. Tables, strings as operands, metatables, calls other than the static ones, closures, errors, coroutines, the garbage collector and the JIT |

## Deliberate deviations

- There is no parser. Each example is built by a C function, so the "typed source" of `typedloop` and `mixed` is the builder in `main.c`; their `program.lua` is the same program in plain Lua for the oracle. The five conventional examples are copied unchanged from `distilled/clang/examples/`.
- Only the integer-integer and number-number pairs of a binary operation get a typed opcode. The real `codebinexpval` also has `FI` and `IF` variants, and for a commutative operator puts the float operand first. `mixed` shows the simplification: `n + 1.0` with an `any` `n` is generic, and a number-number `+` is typed.
- The typed opcodes cover `+ - * / <`, a move, the two conversions and the integer `for`. Real Ravi has typed variants for more operators and for table and array moves.
- `stage_check` also rejects an arithmetic operation on a non-numeric mask. The real compiler's type errors arise in `codebinexpval`, not in `check_valid_store`; the entry puts the operand check in the check stage so that one stage holds every rejection.
- The rejected program at the end of `stage_check` is built for the demonstration. Real Ravi would stop at the first bad expression while parsing and would not reach code generation, so the entry prints the reasons and emits nothing.
- The real compiler has no tree to print: it compiles in one pass and `stage_ast` is only this entry's rendering of the hand-built tree. The `T`/`G` tags and the run-time counters are also this entry's, not Ravi's dumps.
- Constant folding is left out on purpose, per the repository rules. Real Ravi folds constant arithmetic, so on `arithmetic` it would not keep the typed adds that this entry's dump shows.
- Untyped locals stay `any`. That matches the real compiler, which does not infer a local's type from its initializer, but it means most locals in the conventional examples are generic.
- A float is printed as `%.14g`, with `.0` appended when the value is integral, to match Lua 5.4's `print` on the `expected.txt` oracle. Ravi's own `print` may format a number differently.
- Values are tagged at run time even in the typed path, and the fixed frame and register arrays (`MAX_FRAMES`, `MAX_REGS`) replace Lua's growable stack. The typed handlers are still written as the ones that trust the map.
- Strings are interned per function only, by comparing the constant text, so the string pool is not a global table as in Lua.

## Comparison with the real tool

None. Ravi needs Lua 5.3's source tree and, for the JIT, LLVM, and was not built or run. The shape of the opcode choice (an `II` or `FF` opcode when the masks are exactly those, the generic opcode otherwise), the store rules of `check_valid_store`, and the type a numeric `for` gives its variable were compared by reading `codebinexpval`, `check_valid_store` and `fornum`. Ravi can dump its bytecode, so its own listing would be the thing to compare with `stage_bytecode`.

- Command: none run.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/ravi/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-29 | The agent that wrote the entry (self review, no independent reviewer) | The source files listed above, and the entry's own dumps | Checked when the entry landed, before the independent review was added |