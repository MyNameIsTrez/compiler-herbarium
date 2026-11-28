# Fidelity: luau

Real design being mimicked: the native code generator of Luau, a typed Lua dialect: bytecode that carries a type-info table, the register-tag analysis, the translation to an IR over VM stack slots with `CHECK_TAG` guards and fallback blocks, and the constant propagation and dead-store passes that run before lowering.

Reference material used:

- Source: [luau-lang/luau](https://github.com/luau-lang/luau) (MIT) at `12a6ba75883272c79b66b59815efef4c574196f6`, a sparse clone of `CodeGen`, `Compiler/src`, `Analysis`, `Common/include`, `Ast/include`, `VM/include` and `tests`. Files read, in part: `CodeGen/src/BytecodeAnalysis.cpp` (`analyzeBytecodeTypes`, `getRegTag`, `prepareRegTypeInfoLookups`, `refineRegType`, `getBytecodeConstantTag`), `CodeGen/src/IrBuilder.cpp` (`buildFunctionIr`), `CodeGen/src/IrTranslation.cpp` (the fallback helpers, `checkArithOperandTag`, the `LOAD_TAG`/`CHECK_TAG`/`STORE_TAG` emission, the numeric binary translation), `CodeGen/src/OptimizeConstProp.cpp` (`constPropInBlockChains`, `createLinearBlocks`), `CodeGen/src/OptimizeDeadStore.cpp` (`markDeadStoresInBlockChains`), `CodeGen/src/CodeGenLower.h` (`lowerFunction` and the pass order), `Common/include/Luau/Bytecode.h` (the `LuauBytecodeType` values and `LBC_TYPE_OPTIONAL_BIT`) and `tests/BytecodeCallInliner.test.cpp` (the shape of a bytecode listing).
- Not read: the parser and bytecode compiler (`Compiler/`, `Ast/`), the type checker and its solver (`Analysis/`, in particular `ConstraintSolver.cpp`), the VM, the x64 and A64 lowering and the register allocators (`CodeGen/src/CodeGenX64.cpp`, `CodeGen/src/CodeGenA64.cpp`, `CodeGen/src/RegAlloc*`), the inliner and the other optimization passes, `IrAnalysis.cpp` beyond the pipeline calls, and `IrData.h` beyond its first lines. No paper was read.
- The real tool was run, but it was not built from the pinned commit: the installed `luau` CLI was used. All seven examples print exactly their `expected.txt` under it. It has no flag for printing bytecode, so no live bytecode dump was compared; the bytecode listing shape comes from the test file above and from `Bytecode.h`.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_bytecode` | The bytecode and its type-info table | Emitted by the bytecode compiler (`Compiler/src`, not read); the table is described in `Bytecode.h` | A register bytecode with a tag per register and a declared-type range per register, printed next to each instruction | The bytecode is not Luau's encoding. It is a hand-written small set: constant, local, add, sub, mul, compare, jump, jump-if-false, call and return. Only string constants exist, no upvalues or tables |
| `stage_analysis` | `analyzeBytecodeTypes` and `getRegTag` | `CodeGen/src/BytecodeAnalysis.cpp` | Each register gets a tag per block. The declared type wins over the computed one (the comment on `getRegTag`). A numeric binary operation produces a number only when both operand tags are number, otherwise any. The guards the block needs are printed | Real Luau resets its knowledge at every block start and does not propagate between blocks (`analyzeBytecodeTypes`, with a TODO about doing so later). This entry joins the outgoing states at a merge and iterates the blocks to a fixpoint, so the loop head sees the tags from its back edge. Constants are tracked in the state and printed, but they only describe the tag; the tag is what decides a guard. No userdata, vector, integer, table, thread or buffer tags, and the optional bit is only masked off |
| `stage_ir` | `buildFunctionIr` and the per-opcode translation | `CodeGen/src/IrBuilder.cpp`, `CodeGen/src/IrTranslation.cpp` | An IR over VM stack slots. A register's tag and value are loaded and stored separately (`LOAD_TAG`, `LOAD_VAL`, `STORE_TAG`, `STORE_VAL`), an operand that is not known to be a number gets a `LOAD_TAG` and a `CHECK_TAG`, and the check names a fallback block at that bytecode pc, as `checkArithOperandTag` does | The IR has no phi nodes, no `SUBSTITUTE`, no inlining and no call specialization. Only the value, tag and control-flow instructions that the examples need. The fallback block is a marker: a failed guard drops the whole frame to the bytecode interpreter instead of resuming at a lowered fallback |
| `stage_optimize` | `constPropInBlockChains`, `createLinearBlocks` and `markDeadStoresInBlockChains` | `CodeGen/src/OptimizeConstProp.cpp`, `CodeGen/src/OptimizeDeadStore.cpp`, the order in `CodeGen/src/CodeGenLower.h` | Constant propagation over block chains: a load of a known constant becomes the constant, arithmetic on two constants is folded, a compare of two constants becomes a `CONST_INT`, and a `CHECK_TAG` on a known constant is removed. Then dead store marking, where a store overwritten before a read is removed | No `SUBSTITUTE` instruction and no linear block creation. The dead-store pass restarts its pending stores at every block, where the real pass follows an unconditional jump into the next block when that block has a single user. Removing a store that a later guard would have to preserve across a fallback is also not modeled. Only the rules the examples exercise are present |
| `stage_run` | The VM exit path and the bytecode interpreter | Not read (`VM/`) | The optimized IR is interpreted. A failed `CHECK_TAG` counts a guard failure and runs the rest of that frame in a bytecode interpreter from the failing pc, including the calls it makes | The IR interpreter and the bytecode interpreter are this entry's own C code. There is no x64 or A64 lowering, no register allocation and no machine code, so `code.bin` is ignored. The counters of guards, fallbacks and instructions are this entry's addition |

## Deliberate deviations

- The analysis joins at control-flow merges and runs to a fixpoint, where the real `analyzeBytecodeTypes` restarts every block from the argument types. This is what gives the `tags` example a loop whose registers have stable tags, and it is the one structural change from the real analysis.
- The state also carries constants, which the real analysis does not. They are printed to show what the tag means at that point; the guard decision uses only the tag.
- Arithmetic is number-only and the result tag is `LBC_TYPE_NUMBER` or `LBC_TYPE_ANY`. There is no integer tag, no metatable or userdata path, and no optional-argument bit beyond masking it off.
- Calls are not inlined or specialized. A call result is `any`, every call instruction carries a tag check in the analysis dump, and the IR leaves the call as a call.
- The IR interpreter and the bytecode interpreter are the entry's own. The bytecode interpreter is a plain C `switch`, not Luau's VM, and it stops the program on an opcode it was not written for.
- The dead-store pass removes the store but leaves the definition chain, so `dumps/deadstore/stages.txt` still shows the constant that fed the removed store. It also restarts at every block, where the real walk continues across an unconditional jump into a single-user block.
- The examples' bytecode and type-info tables are written by hand in `main.c`. The `tags` example cannot use Luau's annotation syntax in `program.lua`, because Lua 5.4 cannot parse it, so the annotations live only in the entry's tables and in comments in the Lua file.
- No `code.bin` is produced. This entry is a compiler front end that ends in an interpreter, and the Kind column of the README says Compiler because the real design is the native code generator.

## Comparison with the real tool

The installed `luau` CLI has no bytecode dump flag, so this comparison is against the source and the test listings, not a live dump.

- The `tests/BytecodeCallInliner.test.cpp` listing uses `LOADK R3 K0 [42]`, `ADD R2 R0 R1`, `JUMPIF R3 L0`, `JUMP L1`, `CALL R1 2 1` and `RETURN R2 1`, with the constants shown after the register operands. The `stage_bytecode` dump follows that shape, with a comment giving the tag that the analysis attaches to the result.
- `Bytecode.h` gives the tag values used here: `LBC_TYPE_NIL` 0, `LBC_TYPE_BOOLEAN` 1, `LBC_TYPE_NUMBER` 2, `LBC_TYPE_STRING` 3, `LBC_TYPE_TABLE` 4, `LBC_TYPE_FUNCTION` 5 and `LBC_TYPE_ANY` 15, with the optional bit at `1 << 7`. The entry keeps the numeric values and the optional-bit masking.
- `getRegTag` prefers an annotation and falls back to the tracked tag. The `tags` dump shows the same choice: the declared `number` parameter is used until a call passes a string and the guard fails.
- `checkArithOperandTag` emits a `LOAD_TAG` and, when the operand is not already known, a `CHECK_TAG` to a fallback block or a VM exit. The `stage_ir` dump has the same two instructions and the same "redundant, the tag is known" case.
- `markDeadStoresInBlockChains` skips fallback and dead blocks and walks chains; the `deadstore` dump removes the first `STORE_VAL R0` for `x = 2` and keeps the rest of the block.
- Every example prints exactly its `expected.txt` under Lua 5.4, and the entry's own run prints the same bytes.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/luau/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-28 | The agent that wrote the entry (self review, no independent reviewer) | The source files listed above | The bytecode, analysis state, IR and optimization dumps were checked against the read code by hand, and the run was compared with Lua 5.4 on every example. The parts listed as not read were not checked. An independent review is still open |