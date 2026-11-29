# winch

A cut-down copy of Winch, the baseline JIT of Wasmtime: one forward pass over a WebAssembly function that keeps a shadow stack of abstract values and emits code as it walks, with no IR and no separate register allocation pass.

## The idea

Winch exists to get Wasm running quickly. Cranelift produces good code but takes a while to set up, so the tier that runs first is a single pass in the style of a template JIT.

- **The shadow stack is the whole state.** Each entry says where a value is: a constant, a local that has not been loaded, an allocated register, or a stack slot. `local.get n` pushes "the local n" and emits nothing. When `i32.add` needs the operand in a register, the entry is materialized at that moment.
- **Nothing is planned ahead.** There is no move to SSA, no liveness, and no interference graph. The pass asks for a register where a value is needed and frees it when the last use goes by, because the Wasm stack discipline already says when that is.
- **A constant operand becomes an immediate.** `i32.add` with a constant on top emits `add dst, 42`; only the left operand goes through a register. This is Winch's `i32_binop`, and it is the main reason the code looks reasonable without an optimizer.
- **A full register class spills.** Registers are a per-class bitset of free ones. When the integer class has none left, the spill callback walks the shadow stack from the bottom, pushes every register there, and converts every local the stack still names to a memory value as well. The entries become memory values, and the next request for a register reloads what it needs. Separately, a `local.set` spills first when the stack still names the local it is about to overwrite, since a pending `local.get` would otherwise read the new value.
- **Control flow is compiled as it is read.** A `block` allocates the label of its exit, a `loop` binds the label of its head right there, and an `if` emits the jump to the `else` arm and records the exit. `br` and `br_if` are a computed depth into the control stack, so no scanning for the matching `end`.
- **The target is a macro assembler.** The only interface between the pass and the machine is `masm`, one method per operation. Nothing above that line knows a register encoding or an addressing mode.

The entry is checked against the seven programs in [`examples/`](examples/), written as Lua and translated by hand into a small Wasm-like instruction array. The typed stack after every instruction, the shadow stack before and after every instruction with the decision taken, and the instruction list the macro assembler received are in `dumps/<example>/stages.txt`. The program is then interpreted from that list, because this entry emits no machine code.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_wasm` | Prints each function and validates it with a stack of value types, showing the stack after every instruction |
| `stage_compile` | The single forward pass: shadow stack, constant folding, spill decisions, register choice, printing the state and the decision |
| `stage_emit` | Prints the instruction list the macro assembler was given during that pass |
| `stage_run` | Interprets the list and prints the output plus the counters |

## What it shares with tcc

The idea is TCC's, and [`distilled/tcc`](../tcc/) is the other entry built on it: a value stack whose entries are constants, locals, registers or memory, values materialized only when an operation needs them, and forward jumps patched when their target appears. Both skip the parser and start from hand-written tokens or instructions.

The difference is what the design is for. TCC is an ahead-of-time compiler that writes an object file, so it can afford to leave the frame size blank until the body is done and can thread jump chains through the bytes it has already written. Winch is a JIT: it is handed a function together with the engine's validator, which it runs one operator ahead of its own visit, and it must produce code for that function now. Its input has a stack discipline that the shadow stack can rely on. It is also one of several tiers, so it is allowed to be worse than Cranelift in exchange for being fast to run.

The shadow stack here is closer to TCC's value stack than to anything in the JS engines, which are the other JITs on the map.

## What it leaves out

No binary decoder and no parser: each example is a hand-written array of instructions. No memory, globals, tables, reference types, SIMD, exceptions, multi-value blocks, or tail calls. Block results are limited to nothing: the shadow stack must be empty at every block boundary, so a branch carries no values. There is no unreachable-code tracking, no per-frame stack state, and no way to ask for a named register. `print` and `print_str` are this entry's own operators, standing in for a host call that writes to stdout. The instruction list is interpreted rather than assembled, so this entry shows the pass and not the encoder.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to the real source, which files were read and which were not, and what was dropped.
