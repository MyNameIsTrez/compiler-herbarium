# maglev

A cut-down version of Maglev, V8's mid-tier optimizing JIT: one forward walk over bytecode builds an SSA graph whose loop phis already exist when the body is lowered, values the type feedback called Smis become int32 nodes behind a check with a deopt frame, and a single forward walk gives them four registers.

## The idea

Maglev sits between Sparkplug, which compiles bytecode almost verbatim, and Turbofan, which spends much longer on a better graph. Its bet is that a fast pass which trusts the feedback is worth more than a slow pass which does not. This entry keeps the three parts that bet rests on.

- **A prepass, then one forward walk.** The bytecode is read once to find branch targets, basic blocks and loop headers. For each loop it also records which registers the body assigns. The graph builder then walks blocks in order. At a loop header it creates a phi for every assigned register before it lowers a single body instruction, with the incoming value from the block that falls into the loop. The back edge fills the other input when the body jumps back, so no second pass over the body is needed to discover that a phi was required.
- **Phi types settle afterwards.** A type is a small bitmask: Smi, double, string, nil, bool, function, or a union of them. A loop phi starts as the value on the forward edge, and the back edge can widen it. The entry iterates the node types to a fixed point and prints how many passes it took. Unlike Maglev, this pass runs after the graph exists rather than updating types as nodes are built.
- **Feedback becomes a check.** A binary operation with Smi feedback becomes a direct int32 node. Before it, a check tests the two inputs; a string concat with string feedback becomes a string node behind the same kind of check. The check owns a deopt frame: the node for every interpreter register at that bytecode offset, and the offset itself. If the check fails at run time, execution resumes in a bytecode interpreter from exactly that frame, which is why `feedback` prints `5.0` for a sum the graph had typed as int32, and why `liveguard` leaves a loop partway through and finishes it in the interpreter with a sixteen-register frame.
- **A direct call with a check.** A call whose target the feedback knows is lowered to that function, after a check that the callee register holds a function.
- **One forward allocation walk.** Four registers and a free list. A definition takes a register, a last use gives it back, and a definition with no free register spills the value that was defined longest ago to a stack slot. A spilled value is reloaded when it is used again. The pass prints every allocation, free, spill and reload, so the pressure of `liveguard` and `philoop` is visible line by line.

The graph is then run by an interpreter. Every node execution is counted, and a failed check prints the deopt and falls back to the bytecode interpreter for the rest of that activation.

The example programs, the intermediate forms and the run-time counters are in [`examples/`](examples/) and `dumps/<example>/stages.txt`.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_bytecode` | Prints the bytecode, registers, type feedback and constants, plus the prepass: blocks, branch targets, loop headers and the registers each loop assigns |
| `stage_ssa` | One forward abstract interpretation: phis at loop headers before the body, phis at other merges, checks with deopt frames, and the type fixpoint |
| `stage_regalloc` | The forward allocation walk with its free list, spills and reloads |
| `stage_run` | Interprets the graph, deopts a failed check into the bytecode interpreter, and prints the counters |

## What it leaves out

No parser: the examples are bytecode built by hand. No inlining, no truncation, no phi untagging, no dead-node marking, no node processing, no code generation, and no machine code, so no `code.bin`. Registers are one class of four, the allocator has no hints and no gap moves, and a spill goes to a fresh slot instead of reusing one. The type lattice is a bitmask with a union and no intersection or constant type. Only the opcodes the examples use exist, and only one level of loops.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the pinned Maglev commit, the files that were read and the ones that were not, the mapping from each stage to the real pipeline, the deliberate deviations, and the review.
