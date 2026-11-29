# rembulan

A cut-down copy of Rembulan's middle end for Lua 5.3: a type lattice run together with branch inlining to a fixed point, and the transform that gives every function two entries, `invoke` for a fresh call and `resume` for a call that was paused, with each frame saving a snapshot of its registers.

## The idea

Rembulan compiles Lua straight to JVM classes. The JVM has no coroutines and no way to capture a Java stack, so a Lua yield cannot unwind by leaving frames where they are. Rembulan instead makes **every function that might pause ready to be re-entered**, and that shapes both the analysis and the code.

- **A yield is a return.** When a call or an operation may pause, the function catches the control throwable, saves its registers into a snapshot, and rethrows. Each frame above catches and saves too, so the Java stack unwinds completely and the coroutine's saved call stack is a chain of snapshots. A resume walks that chain the other way, calling each frame's `resume` entry, which restores the snapshot and branches to the block after the suspend point. This entry models the same thing without Java: `stage_run` keeps frames on an explicit stack, `save_frames` copies the live slots of every frame on a yield, and `restore_frames` puts them back.
- **A saved frame is small.** The number of values a frame has to keep is the same liveness question as register allocation. Rembulan answers it with slot sharing: `SlotAllocator` lets values whose live ranges do not overlap share one register, and a snapshot copies the whole, already small, register array. This entry does not share slots, and instead narrows the snapshot to the live-out set at each suspend point, computed by a plain backward liveness pass over its unshared slots; that set is the frame layout it prints. In `call`, `fact` keeps `v0` across its recursive call because the multiply still needs `n`; in `types`, `pick` keeps the phi `p0` because the call to `inc` sits between the phi store and the phi load; `coroutine` is the small case: `gen` saves `v0` (the limit) and `%4`, the counter it yields and still has to add one to, two slots.
- **Types decide which branches disappear.** The lattice has Bottom, the concrete kinds nil, bool, int, str and function, and Dynamic on top. A literal carries its value, so a constant is also its own type. Arithmetic and comparisons over literals fold as part of typing, exactly as Rembulan treats constant folding as a special case of type inference: `2 <= 3` types as `bool(true)`. When a branch condition types as a truth known value (a nil, a bool literal, or any concrete type other than bool), the branch is inlined: the untaken arm becomes unreachable and the taken one becomes the only successor.
- **The two feed each other.** Inlining drops blocks, which refines the joins at the surviving merges, which can make a later condition known, which inlines more. So typing and inlining run as one loop until a round inlines nothing, and every round is dumped. In `branch`, round 1 folds the condition and inlines it, and round 2 shows the merge refined to `int(5)`, the value that actually flows.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_ir` | Each function as a CFG: constants, arithmetic, var loads and stores, phi loads and stores, calls, branches, returns, and a yield as a body instruction |
| `stage_types` | The lattice to a fixpoint: per-round block entry types with each value's type, the join that changes a merge or a phi, and every branch inlined with the arm it drops |
| `stage_resume` | Split each block after every call and yield into head and continuation, compute liveness, and show the invoke entry, the resume switch, each state's saved frame and the frame size |
| `stage_run` | Invoke `main` with a scheduler, save every suspended frame on a yield, print the yielded value, resume, and count blocks, inlined branches, suspend points, resumes and saved slots |

## The examples

The first five are the conventional ones from the other entries, so the outputs match. Two more exist because the entry needs them:

- `types` exercises the analysis and the inliner together. It has a branch that folds true and swallows a whole dynamic subtree, one that folds false and disappears, a branch on a dynamic parameter that stays, a join of `int` and `str` that goes to `any`, a phi stored before a call, and a branch on a value whose type came from a call's result.
- `coroutine` is the point of the resumable transform. A generator yields 1, 2 and 3 from a loop, the yield state saves two slots, and the run resumes three times, which is what makes it print `1 2 3` in that order. No machine code is emitted, so no `code.bin` is written.

## What it leaves out

No parser: every example is a hand-built IR next to a Lua program that prints the same output. No JVM and no ASM: the two entry points are interpreted by an explicit frame stack instead of emitted as Java methods. No floats, tables, metamethods, upvalues, varargs or garbage collector, so arithmetic is integer only and a call is always direct to a constant function value. Slots are not shared and there is no register allocator, and the type lattice has one dynamic top instead of Rembulan's gradual type.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for how the stages map to Rembulan's source at the pinned commit, which parts were read and which were not, and the deliberate deviations.
