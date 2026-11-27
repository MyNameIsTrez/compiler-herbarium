# Fidelity: cir

Real design being mimicked: ClangIR (CIR), the structured dialect that clang lowers the AST to before LLVM IR, from `llvm-project` at commit `eb461b1bb3f5325f5f2054c4d9b94a5df03b704b` (the commit `distilled/clang` pins). The clone is shallow and sparse and holds `clang/lib/CIR`, `clang/include/clang/CIR`, `clang/test/CIR`, `clang/docs/CIR` and `llvm/lib/ABI`.

Reference material used:

- Source: [llvm/llvm-project](https://github.com/llvm/llvm-project) at that commit, plus the [CIR documentation](https://clang.llvm.org/docs/CIR/index.html).
- Read in depth: `clang/lib/CIR/Lowering/CIRPasses.cpp` (the order of the CIR-to-CIR passes and which ones are optional), `clang/lib/CIR/Dialect/Transforms/FlattenCFG.cpp` (`getOrCreateCleanupDestSlot`, the cleanup-scope pattern and its destination switch, the if, scope, loop and switch patterns), `clang/lib/CIR/Dialect/Transforms/CallConvLoweringPass.cpp` (classify every function and call before rewriting, and the indirect-slot test), `clang/lib/CIR/Dialect/Transforms/HoistAllocas.cpp`, `clang/lib/CIR/Dialect/Transforms/CIRABIClassifierX86_64.cpp`, `llvm/lib/ABI/Targets/X86.cpp` and the rest of `llvm/lib/ABI`, `clang/docs/CIR/index.md`, `ABILowering.md` and `CleanupAndEHDesign.md`, and the tests `clang/test/CIR/Transforms/abi-lowering/x86_64-struct-direct.cir` and `clang/test/CIR/Transforms/flatten-cleanup-scope-multi-exit.cir`.
- Not read: the CIRGen front end (`clang/lib/CIR/CodeGen`), `LowerToLLVM.cpp`, the bodies of `CXXABILowering.cpp`, `EHABILowering.cpp`, `GotoSolver.cpp`, `FoldEmptyBranches.cpp`, `TargetLowering.cpp`, `CIRCanonicalize.cpp` and `CIRSimplify.cpp`. Their stages are modeled on the pass names, the order in `CIRPasses.cpp` and the dumps in the tests.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_cir` | CIRGen (the dialect itself) | `clang/lib/CIR/CodeGen` (not read) and the dialect definition | A typed, structured IR. The ops carry types, records have named fields of 8 bytes, and control flow is nested regions: `cir.scope`, `cir.if`, `cir.loop` with cond/body/step, `cir.switch`, `cir.ternary` and `cir.cleanup.scope` with a normal cleanup region. Parameters are `%argN` and values are numbered. A cleanup scope's body can yield, return, break or continue | The lexer, parser, AST and semantic analysis: each example is hardcoded as the calls CIRGen would make. No source locations, no attributes (`align`, `noundef`), no lifetime markers, no `cir.do`/`cir.for`, no arrays, vectors, unions, complex numbers or bit-fields, no dynamic casts. Only integer, double, pointer, void and record types exist, and every record field is 8 bytes |
| `stage_simplify` | `cir-canonicalize` and `cir-simplify` | `CIRCanonicalize.cpp` and `CIRSimplify.cpp` (not read) | A binary operation on two integer constants becomes a constant, a ternary with a constant condition becomes a copy, and an `if` with a constant condition is replaced by the region it takes. A scope is left for the flattening pass, as the real CFG lowering also owns `cir.scope` | Everything else those passes do: canonicalization of pointer and arithmetic forms, the idiom recognizer, `libopt`, folding on floating-point constants, and simplification inside calls or records |
| `stage_abi` | `cir-call-conv-lowering` | `clang/lib/CIR/Dialect/Transforms/CallConvLoweringPass.cpp`, `CIRABIClassifierX86_64.cpp`, `llvm/lib/ABI/Targets/X86.cpp` | Every signature is classified first, into eightbytes of INTEGER and SSE with MEMORY for a record of more than two fields, and only then are parameters, returns and call sites rewritten while the regions are still nested. A two-field record is coerced to one scalar argument per field, a larger one becomes a `byval` pointer argument, and a record return becomes a hidden `sret` pointer in the first argument. The classification is printed for every function | The C++ ABI and the `cir-cxxabi-lowering` pass that must run before this one, unions, bit-fields, vectors, `long double`, `__int128`, variadic and unprototyped calls, indirect calls and the AVX ABI level. Real CIR returns a record of up to two eightbytes in registers; this entry gives every record return the hidden `sret` pointer. Only 8-byte fields are classified, so there are no mixed-class or padded eightbytes |
| `stage_hoist_allocas` | `cir-hoist-allocas` | `clang/lib/CIR/Dialect/Transforms/HoistAllocas.cpp` | Every `cir.alloca` inside a region is removed and moved to the front of the function's entry region, in pre-order | No loop or cleanup awareness beyond moving to the entry, no alignment handling beyond 8 bytes, and no handling of an alloca that is already in the entry region other than keeping it in place |
| `stage_flatten` | `cir-flatten-cfg` | `clang/lib/CIR/Dialect/Transforms/FlattenCFG.cpp` | Regions become blocks and a yield becomes a branch. An `if` gets then, else and join blocks, a loop gets condition, body, step and exit blocks, a switch gets a dispatch block and one block per case, and a ternary writes both arms into a temporary slot. One cleanup destination slot is created in the entry block; every exit stores a destination id (0 for a return, 1 for the continuation) and branches to the one cleanup block, and a switch after the cleanup dispatches on the slot, exactly the shape of the real cleanup pattern | The exception-handling region, the `eh` and `all` cleanup kinds, `cir-goto-solver` and `cir-fold-empty-branches`. A scope is inlined into the current block and its yield dropped. Cleanup scopes may be sequential but not nested, so one slot is enough; a nested scope would need a stack of destinations. An empty arm can stay an empty block and rely on layout to fall through, since the fold-empty-branches pass is absent |
| `stage_emit` | `LowerToLLVM` and the LLVM x86-64 back end | `clang/lib/CIR/Lowering/LowerToLLVM.cpp` (not read), `llvm/lib/Target/X86`, and the same cut-down back end as `distilled/clang` | The flat operations are selected directly into x86-64. Every value lives in a stack slot, `allocas` are frame addresses, the first six integer arguments go in `rdi` to `r9`, doubles go in `xmm0` to `xmm7`, a call result returns in `rax` or `xmm0`, and the bytes are encoded, written to `code.bin`, mapped executable and run | No LLVM IR, no legalization, no instruction selection DAG, no register allocation, no prologue/epilogue optimization, no stack realignment, no calls into libc. `print_int` and `print_str` are raw byte sequences, as in `distilled/clang`. Only the instructions the examples need are encoded: no short jumps, no addressing modes other than `[rbp+disp]`, no floating-point arithmetic, and no `%` other than a `movsd` load or store |

## Deliberate deviations

- The input is not parsed. Each example is a hardcoded sequence of builder calls, which stand in for CIRGen. This follows the repository rule that front ends are left out.
- The example programs are Lua files and `expected.txt` is generated by real Lua 5.4. The CIR builder reproduces the same output by hand, so the semantics that are checked are the program's, not a private bytecode's.
- Records have only 8-byte fields and at most three fields are used. A record of more than two fields is always MEMORY, even where the real classifier could still pass eightbytes in registers. Every record return uses `sret`, where real CIR returns a small record directly.
- The ABI classifier prints INTEGER, SSE and MEMORY but models no unions, bit-fields, arrays, vectors, `long double`, `__int128`, unprototyped functions or the AVX level.
- Cleanup scopes are normal-only. There is no unwinding, no landing pad, no `eh` or `all` cleanup, and no nesting; the one destination slot and the dispatch switch are enough for sequential scopes.
- `stage_flatten` inlines a scope rather than giving it a block, and it can leave an empty block that falls through, since empty-branch folding is not part of the entry.
- The back end deliberately repeats the stack-slot design of `distilled/clang` instead of building LLVM IR. The interesting stages are the structured IR, the late ABI and the cleanup flattening; the encoder only exists to run the result.
- The type and operation names are close to CIR's but not identical: this is a readable model, not a loader for `.cir` files.

## Comparison with the real tool

The pass order was checked against `runCIRToCIRPasses` and `populateCIRPreLoweringPasses`: canonicalize, simplify, target lowering, C++ ABI lowering, lowering prepare, call-conv lowering, then hoist-allocas, flatten-cfg, EH ABI lowering, goto solving and empty-branch folding. This entry keeps the two halves of that order that define the design (call-conv lowering while nested, then hoisting and flattening), and drops the passes whose inputs it does not model.

The cleanup dump was compared with `clang/test/CIR/Transforms/flatten-cleanup-scope-multi-exit.cir`: the same single `__cleanup_dest_slot` lives in the entry block, each exit stores a distinct destination, all exits share one cleanup block, and a switch after the cleanup selects the continuation or the return block. The ABI dump was compared with `clang/test/CIR/Transforms/abi-lowering/x86_64-struct-direct.cir`: a two-field record is classified per eightbyte and coerced to scalars, while a larger record is MEMORY. The exact printed text and the selected instructions differ, as they must without LLVM.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/cir/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| | | | |