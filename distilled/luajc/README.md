# luajc

A cut-down version of LuaJ's `luajc`: register bytecode turned into one variable per definition, joins rebuilt as phis, and a stack code emitted from the variables, then run.

## The idea

`luajc` takes Lua bytecode and compiles it to JVM bytecode. Lua registers are not JVM locals, because one Lua register can hold different values on different paths and at different times, and it can be captured as an upvalue. So the compiler first recovers variables and phis, then lets the JVM class file carry the result.

- **A register is a slot, not a variable.** Each instruction that writes a register defines a new variable, and a read sees the last variable the block left there. `findVariables` walks the blocks in order, copies the register state along a single predecessor, and puts a `phi` at a block with several predecessors.
- **A phi is resolved from its edges.** `VarInfo.collectUniqueValues` walks a phi's predecessor blocks and collects the leaves, marking each block it enters, so a back edge that only reaches the phi again adds nothing. A phi that collects one value is replaced by it, which is what deletes the trivial phis at a loop head.
- **Upvalues are copies or shared cells.** A local captured by a closure is read-only when the closure never writes it: the closure takes a copy at creation. When a child writes the register, or the register holds more than one variable, it becomes a shared cell that the parent and every child see through.
- **The output is a stack code.** Every variable gets its own frame slot, so the phi values are explicit copies on the edge that delivers them, and a closure reads and writes its upvalue cells. The entry then runs that stack code on a small machine, which prints the program's output.

The entry is checked against the seven programs in [`examples/`](examples/). `hello`, `arithmetic`, `branch`, `call` and `loop` are shared with the other entries. `phis` writes a loop accumulator on entry and on the back edge, so the accumulator's phi keeps a copy from each edge while several trivial phis go. `upvals` has a closure that only reads a local and one that writes another, and the write is visible in the enclosing function after the call. The bytecode, the variables and phis, the stack code and the run are in `dumps/<example>/stages.txt`. There is no `code.bin`: the entry stops at running the stack code, where real `luajc` writes a JVM class.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_bytecode` | The register bytecode a front end writes, its constants, and its basic blocks with predecessors and successors |
| `stage_vars` | One variable per definition, a phi at each join, trivial phi removal, and the read-only or read-write classification of captured registers |
| `stage_stack` | A stack code where every variable has a frame slot, phi copies sit on the edges, and closures bind upvalue copies or cells |
| `stage_run` | Runs the stack code on a value stack with one frame per call, and `print` writes the program output |

## What it leaves out

No parser and no table type: each example's bytecode and constant table are written by hand in `main.c`. Constants, locals, arithmetic, comparisons, `JMP`, `TEST`, numeric `FORPREP`/`FORLOOP`, calls, returns and closures are there. Tables, metatables, varargs, generic `for`, string library calls and error handling are not, and `print` is a builtin value in the constant table rather than a `_ENV` lookup. The register set follows the Lua 5.4 instruction layout, since the real `ProtoInfo` was written for 5.2. Only positive numeric `for` steps are supported. The stack code is this entry's own target, not JVM bytecode: there is no class file writer, no verifier and no JVM.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to LuaJ's source, which files were read and which were not, and what the entry deliberately does differently.