# go-prove

A cut-down copy of the `prove` pass of the Go compiler: facts walked down the dominator tree with a checkpoint and a restore, impossible edges removed, and the checks they guarded folded to constants.

## The idea

`prove` answers "what is true at this point?" for one SSA function, and the compiler uses the answer to fold branches, drop nil checks and shrink bounds checks. It could be a dataflow lattice solved to a fixpoint. The real pass is not one, and neither is this entry.

- **Facts flow down a tree, not through a graph.** A fact learned on an edge out of `b` is only used in the part of the dominator tree that hangs below `b`, because every path that reaches there goes through `b`. The walk is a depth-first traversal of that tree. Before descending into a child it checkpoints the fact set, and when it leaves the subtree it restores. Nothing is ever combined, because a merge block is never in the subtree of either incoming edge: a fact from one arm of a diamond must not leak into the block after the diamond.
- **No join, so no fixpoint.** A lattice solver would merge the two arms at the diamond and iterate until nothing changes. Here the two arms are visited one after the other, each under its own checkpoint, and the second arm starts from the facts that were true above the diamond. The undo stack makes the restore exact: every limit and relation records its previous value before it is overwritten. A loop back edge does not need a fixpoint either, since its facts belong to the body's subtree and are undone when the walk leaves it.
- **Two interval domains.** A value has a signed range and an unsigned range over the same 64 bits. A bounds check is an unsigned comparison (`uint(i) < uint(len)`), so the negative arm of `IsInBounds` can be expressed in the unsigned domain as `i >= len` but not in the signed one, where it would be the disjunction `i < 0 || i >= len`. In `unsigned` the index is a count minus one, whose signed range straddles zero, so the first check's negative arm can only be written in the unsigned domain; that bound is what the second check's positive arm then contradicts. The two domains are kept in step only when their bounds share a sign: an unsigned range that fits below `2^63` says something about the signed range, and a signed range that stays on one side of zero says something about the unsigned one.
- **Two order posets.** An interval cannot say that `i` is less than `n` without putting a number on both. Each domain therefore also keeps a relation between every pair of values, `<`, `==`, `>` or a set of them, closed by path consistency: from `a < b` and `b <= c` it derives `a < c`. A branch condition contributes its relation and the closure does the rest. When the relation between a pair becomes empty, the edge cannot be taken. In `bounds` the `Len` in the exit block is latched equal to the `Len` taken before the loop, because both read the same slice value: the signed poset carries the equality, and a limit learned about one then applies to the other.
- **An impossible edge is removed.** When the facts on an edge contradict themselves, the edge is marked dead and the `BlockIf` becomes a plain block, as `removeBranch` does. A dead target is then dropped along with everything only it could reach. The check that guarded the edge is folded to a constant, which is this entry's own addition: real Go instead drops the control, leaving the dead check for a later pass to delete. The target's predecessor list is never rebuilt, so a dump can still name an edge or a block that was already removed in a block's `(from ...)` head.
- **The answer is checked by running the program.** The SSA is interpreted once before the walk and once after the trimming, on one fixed input. The stage prints both outputs and whether they agree, which is how a fact that was learned on a path that does not actually reach the block would show up.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_ssa` | The hardcoded SSA of each function: blocks, values, block parameters, `BlockIf` controls |
| `stage_idom` | Immediate dominators by the Cooper-Harvey-Kennedy iteration, the dominator tree, and the branch direction of every tree edge |
| `stage_walk` | The depth-first walk with checkpoint and restore, flowing every value and showing the facts at each block |
| `stage_trim` | Every outgoing edge re-tested, the impossible ones removed, the checks folded, the dead blocks dropped |
| `stage_run` | The program interpreted on a fixed input before and after the walk, with the two outputs compared |

## The other analyses here

Three other analyses here answer a similar question about a program, and each solves it differently, which is the point of the comparison.

- `sbcl` joins two paths by intersecting their constraint sets, then iterates the blocks in Tarjan SCC order to a fixpoint. A fact there is a predicate that holds on every path into a block, so two paths really do have to be met. `go-prove` never intersects two paths: the dominator tree already says which paths reach a block, and a fact from a sibling arm is simply not there when the walk arrives.
- `go` is the other Go pass here, escape analysis. It solves a graph of locations whose edges are weighted by dereferences, from every root, and the answer is a property of a variable that holds for the whole function. Escape analysis has to look at the whole graph because an allocation can escape through a chain of assignments; `prove` only needs the facts that dominate the point it is rewriting.
- `rustc` solves regions as a graph, condenses it into SCCs, and walks the order once; the loans then go through a forward may-analysis. The single pass works there because the SCC order is a topological one over regions. The single walk here works for a different reason: the dominator tree is a tree, so each node has exactly one path of facts above it.

## Examples

Five are the conventional set: `hello` folds a nil check, `arithmetic` keeps an unbounded parameter in play, `branch` removes the arm a comparison disproves, `call` walks two functions, and `loop` walks a loop body once. Three are written for this entry:

- `bounds` is a bounds-checked sum over a slice. The check before the load proves the second check on the same pair redundant, and the length check on the slice proves the `len(s) < 0` panic arm unreachable.
- `divloop` divides inside a loop whose index is known non-negative, so `Div` is rewritten to `DivU`, and the walk learns a tighter maximum for the index on the way round.
- `unsigned` checks one index twice against the same length. The first check's negative arm raises the index's unsigned minimum, and the second check's positive arm would need an unsigned maximum below it. The signed range alone would have allowed the second arm.

The SSA after every stage is in `dumps/<example>/stages.txt`, and the program's output is `examples/<example>/expected.txt`.

## What it leaves out

No parser: every function is built by hand in its final SSA shape. The op set is small, with no pointers beyond one string and one slice, no interfaces, no floats and no memory aliasing. The relation posets are dense matrices closed by path consistency, not the real `ssa.Poset`, and bit sizes are always 64. None of `addValueFact`'s derived facts are kept, and the induction-variable restrictions are gone. The pass walks the tree twice, once to show the facts and once to trim, and the folding of a proved check and the dropping of its block happen here rather than as a later `deadcode` cleanup. There is no inlining and no bounds-check elimination. The interpreter is this entry's own, not part of `prove`.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to the real source, the files that were read, and what was dropped.