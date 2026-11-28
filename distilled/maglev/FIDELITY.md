# Fidelity: maglev

Real design being mimicked: Maglev, the optimizing JIT that V8 runs between Sparkplug and Turbofan. Its pipeline was followed in V8 at commit `7ca635f02e1a7caf1c53c803d63610ee04c62d23` (the commit the V8 Maglev blog post at <https://v8.dev/blog/maglev> describes).

Reference material used:

- Source, read in the pinned clone: `src/maglev/maglev-compiler.cc` (the pipeline in `MaglevCompiler::Compile`: graph building, inlining, truncation, phi untagging, dead-code marking, node processing, register allocation, code assembly), `maglev-graph-builder.cc` (`CalculatePredecessorCounts`, `BuildLoopHeader`, the `JumpLoop` handling that marks a target as a loop header, `VisitBinaryOperation` with its `kSignedSmall` and `kString` feedback cases, `BuildInt32BinaryOperationNode`), `maglev-interpreter-frame-state.h` and `.cc` (`NewForLoop`, `InitializeLoop`, `Merge`, `MergeLoop`, `MergeValue`, `MergeLoopValue`, `NewLoopPhi`, the merge state and liveness), `maglev-node-type.h` (the `NodeType` bitmask and the Smi, HeapNumber, Null, Undefined, Boolean, Symbol and string leaves), `maglev-ir.h` (`Int32BinaryWithOverflowNode`, `Int32AddWithOverflow`, `CheckSmi`, `EagerDeoptInfo`, `LazyDeoptInfo`, `DeoptFrame`, `InterpretedDeoptFrame`), `maglev-deopt-frame-visitor.h`, `maglev-regalloc.h`, and `maglev-regalloc.cc` (`AllocateRegisters`, `InitializeRegisterValues`, `FreeRegistersUsedBy`, `AllocateNodeResult`, `AllocateRegister`, `FreeUnblockedRegister`, `PickRegisterToFree`, `Spill`, `AllocateSpillSlot`, `DropRegisterValueAtEnd`).
- Not read: `maglev-code-generator.cc` beyond its place in the pipeline, the assembler and macro-assembler layers, the inliner, the truncation and phi-untagging passes, `maglev-graph-verifier`, the snapshot and materialization code, the bytecode handlers, and the Turbofan and Sparkplug trees.
- Not read and not run: V8 was not built. Nothing here was checked against the output of a real Maglev compilation, only against the source and the blog post.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_bytecode` | `MaglevGraphBuilder` pre-analysis and the interpreter frame's loop setup | `CalculatePredecessorCounts`, `BuildLoopHeader` and the `JumpLoop` case in `maglev-graph-builder.cc`; `NewForLoop`, `InitializeLoop` in `maglev-interpreter-frame-state.cc` | A bytecode with registers, constants and a type-feedback slot per operation, read once for leaders, branch targets and loop headers, and the set of registers each loop body assigns, which is what decides the loop phis | No parser or bytecode generator: the examples are built by hand. One feedback kind per operation, no feedback vector, no source positions, no handlers, no context slots, no dictionary-mode objects, and only the handful of opcodes the examples use |
| `stage_ssa` | `MaglevGraphBuilder` and the merge state | `BuildLoopHeader`, `VisitBinaryOperation`, `BuildInt32BinaryOperationNode`, the `Merge` and `MergeLoop` family in `maglev-interpreter-frame-state.cc`, `NodeType` in `maglev-node-type.h` | One forward abstract interpretation of the frame, a phi at a loop header created before the body is lowered with the forward incoming value, the back edge filling the other input, phis at other merges when the incoming values differ, union of the incoming types iterated to a fixpoint, Smi feedback lowering to an int32 node behind a check, string feedback lowering to a string concat behind a check, and a check that carries an `InterpretedDeoptFrame` style register map and bytecode offset | No node tagging or representation tracking, no `CheckMaps`, no constant folding in the builder, no inlining, no truncation, no phi untagging, no dead-node marking, no node processing, no lazy deopt, no deopt-frame chaining, no code generation. The type fixpoint runs after the graph is built, not during the walk |
| `stage_regalloc` | `AllocateRegisters` | `maglev-regalloc.cc` (`InitializeRegisterValues`, `FreeRegistersUsedBy`, `AllocateNodeResult`, `AllocateRegister`, `FreeUnblockedRegister`, `PickRegisterToFree`, `Spill`, `AllocateSpillSlot`, `DropRegisterValueAtEnd`) | One forward walk over the nodes in block order, allocate on define, free on the last use, spill on define when no register is free, a spill slot per spilled value, and a printed line for each event | One register class of four registers instead of the general and double classes. The victim is the value defined longest ago, not the one whose next use is furthest away. No merge-time register merging, no loop-info hints, no gap moves, no deferred blocks, no stack-slot reuse, no snapshots, no rematerialization |
| `stage_run` | The generated code, and the interpreter it deopts into | Not a stage of `MaglevCompiler::Compile`; the shapes come from `EagerDeoptInfo` and `InterpretedDeoptFrame` in `maglev-ir.h`, `maglev-deopt-frame-visitor.h`, and the bytecode handlers | An interpreter over the SSA graph, a failed check building the frame from its recorded register map and resuming the bytecode interpreter at the recorded offset, and counters for nodes, phis, checks, deopts and spills | No machine code, no real deopt materialization or frame translation, no inline caches, no lazy deopt, no exception unwinding. Calls between functions go back through the SSA graph rather than through generated calls |

## Deliberate deviations

- There is no machine code. `code.bin` is never written, and `stage_run` interprets the graph instead of assembling it. The deopt story is therefore exact in the graph and the frame map, but it is executed by an interpreter rather than by a stub that rebuilds an interpreter frame.
- The check on a specialized int32 node tests that both inputs are Smis. Maglev emits `Int32AddWithOverflow` and checks the overflow flag on the result, relying on the inputs already being int32 because the feedback propagated through their own nodes. This entry's inputs can be interpreter registers with no node type, so it guards the inputs. It does not check overflow, and int32 arithmetic wraps.
- The call check tests that the callee register holds a function value. Only function constants exist in this subset, so a wrong-function call cannot be written, and the check does not compare the function identity.
- The type lattice is a bitmask with a union and no intersection. `unknown` is no information (zero), not a top type. A generic arithmetic node's result type is unknown rather than being propagated from its operands.
- Phi types are resolved by a fixpoint over the built graph. Maglev updates the merged type while it walks and re-visits where needed; the resulting type here is the same for these examples, but the mechanism is not.
- Loop phis are created for every register the loop body assigns, including ones that turn out to be dead. Maglev's loop info and liveness narrow that set.
- The allocator spills the value with the oldest definition. Maglev's `PickRegisterToFree` picks the value whose next use is furthest away, and also honors loop hints. The entry prints spills and reloads, but it never merges two registers at a merge point.
- All functions take zero, one or two arguments. There are no closures, tables, upvalues, varargs or multiple return values.
- The dumps are deterministic and free of pointers and addresses. Every side-effecting call is its own statement: no argument list, declaration list or initializer list holds two calls, and no two sibling operands of an expression are calls, so gcc and clang must evaluate them in the same order and produce byte-identical dumps. This was checked with both compilers.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/maglev/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-28 | The agent that wrote the entry (self review, no independent reviewer) | The pinned source files listed above and the Maglev blog post | The prepass, the loop phi creation, the merge rules, the feedback cases, the int32 node and its check, the deopt frame contents and the register allocation walk were compared with `maglev-graph-builder.cc`, `maglev-interpreter-frame-state.cc`, `maglev-ir.h`, `maglev-node-type.h` and `maglev-regalloc.cc`. The generated graphs, deopt frames and allocation traces were not compared with a real Maglev run, because V8 was not built. The inliner, truncation, phi untagging and code generator were not read, and the parts listed as not read were not checked. An independent review is still open |
