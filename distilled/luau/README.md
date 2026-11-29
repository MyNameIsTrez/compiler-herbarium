# luau

A cut-down version of Luau's native-code front end: bytecode that carries source type annotations, a register-tag analysis over basic blocks, and a translation to an IR over VM stack slots whose tag checks fall back to the bytecode interpreter. Two IR passes then propagate constants over block chains and remove dead stores.

## The idea

Luau is a Lua dialect with an optional type checker. The checker is a separate analysis that the VM ignores, but the compiler writes what it learned about each register into the bytecode as a *type-info table*. The native code generator uses that table, plus its own local dataflow, to specialize the code it builds.

- **Annotations are a hint, not the truth.** `getRegTag` prefers the declared type over the type computed so far, and an operation first checks the operand it wants with a `CHECK_TAG`. A call site that passes a string where the source said `number` fails the guard, and the frame continues in the bytecode interpreter.
- **Type tracking is local.** `analyzeBytecodeTypes` resets its knowledge at every bytecode block start from the argument types, then walks the block refining a tag per register. This entry adds a join at control-flow merges and iterates to a fixpoint, so a loop changes the tags at its own head.
- **The IR is over stack slots.** Each bytecode instruction becomes loads and stores of a slot's tag and value (`LOAD_TAG`, `LOAD_VAL`, `STORE_TAG`, `STORE_VAL` in this entry; real Luau uses `LOAD_TVALUE`/`STORE_TVALUE` and typed value commands), with arithmetic on the values. An operand whose tag is not statically `number` gets a `LOAD_TAG` and a `CHECK_TAG` that names a fallback block.
- **A failed guard leaves the frame.** The fallback block resumes the bytecode interpreter at the bytecode pc that failed, so the rest of that frame runs on the un-specialized tier, including any calls it makes.
- **Block chains are the unit of optimization.** Constant propagation and dead-store marking each walk a linear run of blocks and stop at a merge. A register that holds a known constant can have its load folded, its arithmetic evaluated and its tag check removed.

The entry is checked against the seven programs in [`examples/`](examples/). `tags` and `deadstore` are written for this entry; the other five are shared with the other bytecode entries. The bytecode, the analysis state, the IR before and after each pass, and the run with its guard and fallback counters are in `dumps/<example>/stages.txt`. There is no `code.bin`: the entry stops at an IR interpreter, where real Luau lowers the IR to x64 or A64.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_bytecode` | The hand-written guest bytecode and the type-info table, printed with the tag each instruction gives a register |
| `stage_analysis` | Forward tag dataflow over the basic blocks, with a join at merges, and the checks a block needs |
| `stage_ir` | The IR over VM stack slots, with `CHECK_TAG` guards and a fallback block for each |
| `stage_optimize` | Constant propagation and `CHECK_TAG` removal over block chains, then dead store marking and removal |
| `stage_run` | Interpret the optimized IR, deopting a frame to the bytecode interpreter when a guard fails |

## What it leaves out

No parser, no type checker and no type solver: each example's bytecode and its type-info table are written by hand in `main.c`. The bytecode is a small Luau-shaped register set (constants, locals, arithmetic, compare, jump, call and return), not the real instruction encoding. There are no tables, metatables, strings as values beyond printing, or closures, and no integer or vector types. The IR has no phi nodes, no inlining and no register allocation, and the entry emits no machine code. The real compiler's remaining passes, the x64 and A64 lowering, and the VM itself are not here.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to Luau's source, which files were read and which were not, and what the entry deliberately does differently.