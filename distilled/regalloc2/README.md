# regalloc2

A cut-down copy of regalloc2, the backtracking bundle allocator that Cranelift uses: live ranges merged into bundles, bundles allocated in priority order, and a bundle that does not fit is either evicted or split at the point where the register is taken.

## The idea

regalloc2 has no spilling pass. One loop decides everything, because every fact it needs is attached to a bundle.

- **Program points.** The program is a sequence of instructions, each with two points: before it, where its uses read, and after it, where its defs write. A live range is a half-open interval of points.
- **Ranges and bundles.** A range belongs to one virtual register and holds its uses. A bundle is a set of ranges that do not overlap, so one register can hold them all. Block parameters are definitions at the start of a block, and the argument on the branch is a use at the end of the predecessor.
- **Merging.** Two bundles merge when none of their ranges overlap and their requirements meet without a conflict. The reuse def of a two-address instruction merges with the input it reuses, which elides the copy, and a block parameter merges with its argument on the edge, which elides the move.
- **The requirement lattice.** Every use constrains its value: any location, any register, a stack slot, or a particular register. Requirements meet in a lattice whose bottom is a conflict, so one bundle can demand a particular register at one use and a stack slot at another. The conflict is resolved by splitting at the use that introduces it.
- **Priority and weight.** The priority is the number of instructions a bundle covers, and the queue takes the largest bundles first, while the allocation maps are still free. The weight is the sum of the use weights divided by the priority, so a bundle that has been split becomes more important piece by piece. A minimal bundle, one that covers a single instruction, gets an enormous weight, which is what guarantees the loop terminates.
- **Evict or split.** For each register in probe order the allocator collects the conflicting bundles, the heaviest of them and the first conflicting point. If the bundle is heavier than every conflict, it evicts them and retries. Otherwise it splits once, at the first conflict for the register that costs the least, and puts both halves back in the queue with that register as a hint. The half before the split is always solvable, so the loop makes progress even though a later eviction can undo it.
- **Second chance.** A bundle whose requirement allows the stack is not split and not evicted: it waits. After the queue empties, one pass tries each of those bundles in a register without evicting anything, and the ones that still fail take a spill slot.
- **Spill slots.** A spillset is the group of bundles that came from one original bundle. It needs one slot when any of its pieces lives on the stack.
- **Parallel moves.** A value whose ranges abut but whose location changed needs a move, and so does an edge argument that does not already arrive in its parameter's location. The moves at one point happen in parallel, so the resolver defers any move whose destination a pending move still reads. If every pending move is blocked, one destination is saved in the scratch register and its readers are pointed at the scratch instead, which breaks the cycle.
- **The checker.** After allocation the entry counts the invariants it can state, encodes the location of every operand into an instruction word, and runs the program on an interpreter. A wrong allocation shows up as a counted violation or a wrong result, not as a silent pass.

The machine has three allocatable registers, r0 to r2, and one scratch register, r3. A call clobbers r0 to r2, an argument and a result go in r0, and a multiply is two-address, so its result reuses the register of its first input.

The five conventional programs are the ones [`distilled/clang`](../clang/) uses. `swap` shows a cycle of two moves that is broken through the scratch register, and `pressure` shows the eviction, the split, the second chance and the spill slots. The dumps in `dumps/<example>/stages.txt` print every merge and each bundle's requirement, every probe and its conflicts, every split and eviction, the resolved moves in order, and the counters.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_liveranges` | Finds liveness by a fixpoint over the CFG, then builds the live ranges in program-point space |
| `stage_bundles` | Merges reuse defs and block parameters into bundles, meets requirements in the lattice, and computes priority and weight |
| `stage_allocate` | Runs the priority queue, allocating, evicting or splitting each bundle, then the second chance and the spill slots |
| `stage_moves` | Generates the moves between abutting ranges and on the edges, and resolves each parallel group |
| `stage_check` | Counts the allocation invariants, encodes the allocation and runs the program |

## What it leaves out

One register class, no floats, and no preferred or non-preferred register order. A register conflict with a fixed range is prevented only by the enormous weight of a minimal bundle, not by a separate rule, and a value that an instruction wants in two different fixed registers is not fixed up with copies. No split retry limit, no fallback that splits a bundle into minimal pieces, no spill bundle for the parts of a range that carry a value without using it, and no sharing of a spill slot between spillsets. The move resolver knows about groups and cycles but not about the order of the move categories.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to the real source, which files were read and which were not, and what was dropped.
