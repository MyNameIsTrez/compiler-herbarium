# Fidelity: winch

Real design being mimicked: Winch, the baseline JIT of Wasmtime, the tier that compiles a WebAssembly function in a single pass before Cranelift has its turn.

Reference material used:

- Source: [bytecodealliance/wasmtime](https://github.com/bytecodealliance/wasmtime) at `24d029ab2487bc2dc7eff27ed8a9d51a0385fb75`. Files read, under `winch/codegen/src/`: `stack.rs` (the `Val` kinds and the stack operations), `regalloc.rs` and `regset.rs` (the per-class free set and the spill callback), `masm.rs` (the `MacroAssembler` trait, `RegImm`, `OperandSize`, `IntCmpKind`), `visitor.rs` (the methods for constants, arithmetic, comparisons, `eqz`, locals, calls, branches, `return`, `drop` and `end`), `codegen/context.rs` (`pop_to_reg`, `binop`, `i32_binop`, `i64_binop`, `drop_last`, `push_abi_results`), `codegen/mod.rs` (`emit_set_local`, `end`), `codegen/call.rs` (`FnCall::emit`, `spill`, `assign`, `cleanup`), `codegen/control.rs` (the listings of the control-frame methods), and `isa/x64/regs.rs` (the allocatable and non-allocatable register sets).
- Not read: the x64 and AArch64 macro assemblers' method bodies, the instruction encoder, `frame.rs`, the ABI definitions beyond what a call's argument assignment shows, and the exception, GC, table and debug sections.
- Paper: "Whose baseline compiler is it anyway?" by the Winch authors, [arXiv 2305.13241](https://arxiv.org/pdf/2305.13241). Read: the abstract and the section on compilation by abstract interpretation, including its list of what the shadow stack makes possible (register allocation, constant folding, branch folding, strength reduction, instruction selection, avoiding redundant spills, peephole).
- Article: "Winch on AArch64" on the Bytecode Alliance blog, [bytecodealliance.org/articles/winch-aarch64-support](https://bytecodealliance.org/articles/winch-aarch64-support). Read for the shadow stack pointer, the spill slot layout, and the scratch registers.
- The real compiler was not built. The input functions are hand-written arrays of instructions, and the program is interpreted from the instruction list, so there is no machine code to compare with Winch's.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_wasm` | Validation by abstract interpretation | The Wasm engine's validator (not in `winch/codegen`), which hands Winch a function it may assume is well typed; the operator visitor in `winch/codegen/src/visitor.rs` | A typed abstract stack: every operator pops the types it needs and pushes what it produces, `if`/`block`/`loop` record the height they started at, and each branch checks the height it targets | The binary decoder, the full Wasm type system, error reporting, and multi-value block types. The failure side of the type check can never run on these examples |
| `stage_compile` | Compilation by abstract interpretation | `visitor.rs` (one method per operator), `codegen/context.rs` (`pop_to_reg`, `binop`, `i32_binop`, `spill`, `emit_set_local`), `stack.rs` (`Val` and `Stack`), `regalloc.rs` and `regset.rs` (the free sets and the spill callback), `codegen/call.rs` (`FnCall::emit`), `codegen/control.rs` (the frames and labels) | The shadow stack with constant, local, register and memory entries; a local kept latent until an operation needs it; a constant as an immediate for a binary operator; lowest-free register allocation in two classes; a full class spilling every register and latent local; spills before a local is overwritten; the value stack spilled before a call and arguments moved into the ABI registers; forward labels bound when the block ends and loop labels bound at the head; the macro assembler as the only target interface | No reachability tracking, no snapshots or checkpoints, no register hints, no reuse of ABI pinning, no stack argument or result area, and no machine stack accounting |
| `stage_emit` | The macro assembler | `masm.rs` and the target's `MacroAssembler` implementation | One small instruction list, appended during the pass and printed afterwards: moves, loads, stores, arithmetic, comparisons, jumps, labels, a call and a return | The encoder and the machine code. The list is machine independent, and each entry stands for one or more real instructions |
| `stage_run` | Nothing; Winch returns machine code | The CPU | A register file, a frame per activation, labels resolved to indices, and counters for the work the pass did | The machine code itself. This stage exists to run the list and to check the output, and is the entry's own addition |

## Deliberate deviations

- Constant folding of arithmetic is added. At this commit Winch's `i32_binop` and `i64_binop` only turn a constant on top of the stack into an immediate; two constants are materialized and operated on. The paper lists constant folding as something the abstract values enable, and this entry does it for integer and float binary operators and for the seed of a `while` condition.
- Constant branches are folded, and counted. Winch's `visit_br_if` always pops the condition to a register and emits a compare against zero. Here a condition that is still a constant at the branch emits a jump when the branch is taken and nothing when it is not. Dead arms are still compiled: without reachability tracking, a folded `if` or `br_if` removes only the jump.
- Spill slots are frame slots allocated in order and never reused. Winch pushes a spilled register on the machine stack and frees the space with `free_stack`, and its AArch64 port keeps an explicit shadow stack pointer so the SP stays aligned. Here the machine stack and the frame layout are the target's business, so a spill is a store to the next slot. A slot's address is a name, not an offset, and the interpreter's frame holds the slots.
- The operand stack is empty at every block boundary. Winch carries block results and snapshots the stack at a branch. The examples are written so that every value is stored in a local before a boundary is crossed, which removes the merge state entirely; a `br` therefore carries no values.
- No unreachable tracking, snapshots or checkpoints. Winch's `end` and `else` have paths for an unreachable end and for a stack that must be rebuilt from a checkpoint. Here every instruction is reachable by construction, so those paths do not exist.
- Calls use one reserved integer register for an argument and one for a result. Winch assigns each argument to its ABI operand, including stack arguments and a return pointer, and reloads the pinned VM context afterwards. The examples take at most one integer parameter and return at most one integer.
- The local set operation spills latent references first, as Winch's `emit_set_local` does with `contains_latent_local`. The spill is what makes `a, t = b + c, a` observe the old `a`, and it is the reason the `spill` dump shows a local spilled before the store.
- Only three integer and two float registers are allocatable, plus one reserved argument register and one scratch. Winch uses a whole register class and keeps an explicit scratch allocator. The small pool is what makes a spill happen in `spill` while keeping the dump short.
- The value types are i32, i64 and f32. i64 and f32 appear as constants, a drop, an equality and a less-than comparison; all arithmetic is integer or f32 as the examples need it. The pass never mixes a type with a register class it does not belong to.
- The instruction list is interpreted, there is no `code.bin`, and the optional second argument is ignored. Winch writes machine code and hands a pointer to the engine.

## Comparison with Winch

The real Winch was read at the commit above, not built. The comparison is therefore against its source and against the paper:

- The `fold` dump shows the same shape Winch's pass would produce for the parts that are shared: `i32.const` leaves a constant on the shadow stack and emits nothing, `local.get` leaves a local and emits nothing, and a binary operation with a constant on top emits the constant as an immediate. Where it differs is the folding: Winch would materialize `2 * 3 + 4 < 10` and emit a compare, while this entry folds it to `#0` and jumps straight to the `else` arm.
- The `spill` dump shows the shared spill policy: a full integer class spills every register on the shadow stack, and a latent local is stored as well, because the stack entry that names it would otherwise read the value written by the store that is about to happen. Winch's `spill_impl` pushes the register and pushes a local through a scratch register; the same two cases appear here as stores to slots.
- What is not shown: Winch's block results, snapshots and checkpoints, the return-area handling for stack results, the pinned VM context register, the exception and GC bookkeeping of a call, and the encoder that turns the macro assembler's methods into bytes. Each is listed above as dropped or simplified.

## Determinism of the dumps

The dumps contain no pointers, no timestamps and no values that depend on the compiler. `gcc` and `clang` produce byte-identical `stages.txt` files for every example, because no stage has two side-effecting calls in one expression, initializer or argument list; every call that prints is a separate statement.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/winch/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

The `fold` and `spill` programs are Lua versions of the hand-written instruction arrays, and the other five are the same programs as in `distilled/clang/examples/`.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-28 | The agent that wrote the entry (self review, no independent reviewer) | The source files listed above, the paper, the AArch64 article, and the output of `lua5.4` for every example | The shadow stack, the spill callback, the latent-local store and the call spill were compared with the read code of `stack.rs`, `regalloc.rs`, `codegen/context.rs` and `codegen/call.rs`. The constant and branch folding are the paper's list applied by hand, not a copy of Winch's code. The parts listed as not read were not checked, and the real Winch was not built. An independent review is still open |
