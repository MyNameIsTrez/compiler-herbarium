# Fidelity: go-prove

Real design being mimicked: the `prove` pass of the Go compiler, `cmd/compile/internal/ssacompile/prove.go`, with the `Limit` domain from `cmd/compile/internal/ssa/prove.go`.

Reference material used:

- Source: [golang/go](https://github.com/golang/go) at commit `3fabb12ed4319bf21867d5ad5ff0032b9f21c8b1`. Files read: `src/cmd/compile/internal/ssacompile/prove.go` (the whole file, in particular `prove`, `factsTable.checkpoint`, `restore`, `flowLimit`, `addValueFact`, `addLocalFactsPhi`, `addRestrictions`, `addBranchRestrictions`, `getBranch`, `simplifyBlock`, `simplifyValue`, `removeBranch`, `cleanup`, and the `domain`, `relation` and `branch` types), `src/cmd/compile/internal/ssa/prove.go` (`Limit`: `SafeAdd`, `SafeSub`, `SafeSubU`, `Intersect`, `signedMin` and friends, `PropagateUnsignedSignedRelationship`), `src/cmd/compile/internal/ssa/dom.go` (`DominatorsSimple`, `intersect`, the postorder walk, and the `SparseTree` used by `getBranch`), the `prove` and `nilcheckelim` entries in the pass list of `src/cmd/compile/internal/ssacompile/compile.go`, and `src/cmd/compile/internal/ssacompile/nilcheck.go` (the nil check that `prove` proves away).
- Not read: the SSA construction, the rewrite rules, `branchelim.go`, `deadcode.go`, the `Poset` implementation (`src/cmd/compile/internal/ssa/poset.go`), and the induction-variable finder (`findIndVar`), so this entry's poset and its loops are its own simplified designs.
- Not built or run: the real compiler was not compiled, so its output was not compared with this entry's. The claims about the real pass come from reading the source above.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_ssa` | The SSA form `prove` is handed | The output of `ssagen` and the passes before `prove` in `ssacompile/compile.go` | Values in blocks, block parameters (phis), `BlockIf` controls, a `Len` value, nil and bounds checks, calls | The front end and the passes before `prove`: every function is built by hand in its final SSA shape |
| `stage_idom` | `DominatorsSimple` and `getBranch` | `ssa/dom.go`, `ssacompile/prove.go` | The Cooper-Harvey-Kennedy relaxation over the postorder, the immediate dominator of every block, the dominator tree, and the branch direction of a tree edge from the number of predecessors of its target | The Lengauer-Tarjan path in `Dominators`, the sparse dominator tree (`SparseTree`), and the entry-block `nil` handling is represented by `BR_NONE` instead |
| `stage_walk` | `prove`'s DFS over the dominator tree | `ssacompile/prove.go` (`prove`, `checkpoint`, `restore`, `flowLimit`, `addValueFact`, `addLocalFactsPhi`, `simplifyValue`) | The depth-first walk with a checkpoint on entry and a restore on exit, the facts learned from the branch into a block, the limits flowed from each value's op, the signed and unsigned domains, the two order posets, `Len` equalities, the `unsat` marker, and the `Div` to `DivU` rewrite | See below |
| `stage_trim` | `simplifyBlock` and `removeBranch` | `ssacompile/prove.go` (`simplifyBlock`, `removeBranch`) | Outgoing edges to blocks that are not uniquely dominated re-tested under a checkpoint, the impossible edge removed and the `BlockIf` turned into a plain block, and the walk that found a contradiction on a tree edge removing that edge | Folding the removed edge's check to a constant, dropping the blocks that become unreachable, and keeping the branch's successor order instead of swapping the successors are this entry's additions, done by `nilcheckelim`, `deadcode` and `branchelim` in the real pipeline |
| `stage_run` | Nothing in `prove` | | An interpreter that runs the original SSA and the trimmed SSA on one fixed input and requires the same output | The real pass has no such check; the interpreter is this entry's own |

## Deliberate deviations

- The SSA is built by hand per example, and there are eight examples. Nothing parses source, and no pass before `prove` exists: the rewrite pipeline, CSE and the nilcheck elimination that would normally feed `prove` are missing.
- The op set is small: constants, `Param`, `Phi`, `Add`, `Sub`, `Mul`, `Div`, `DivU`, `Len`, `Load`, `Less`, `IsNonNil`, `IsInBounds`, `PrintInt`, `PrintStr`, `Call` and `Ret`. The real pass handles every integer op, slices and their caps, strings, `slicemask`, shifts, `And`, `Or`, `Ctz`, and float and pointer types.
- The pass does not look for induction variables, so `findIndVar`, `addIndVarRestrictions`, `addIndVarInitRestrictions` and `maybeRewriteLoopToDownwardCountingLoop` have no counterpart. `divloop` shows the loop case without them: the walk still visits the body under the facts of the header edge.
- `flowLimit` keeps the ranges of an `Add` and a `Sub` from their arguments, and only records the unsigned range of an `Add` when the largest sum does not wrap. Nothing from `addValueFact` is kept: the `v = w + delta` map of `compareConstDelta`, the cancellation facts, the `Div` round-up rules, the slice length relations, `detectMod`, the slice cap equalities of `addSlicesOfSameLen` and the chunked index bounds check are all left out.
- The poset is a dense relation matrix per domain, closed by path consistency when a relation is added and undone cell by cell when a fact is restored. The real code uses `ssa.Poset` with the same closure idea but a much larger API and a cache of inequality sets. `poset.go` was not read, so the agreement is at the level of the operation, not of the implementation.
- The intervals are always 64-bit. `SafeAdd`, `SafeSub` and `SafeSubU` clamp at `INT64_MIN`, `INT64_MAX` or zero instead of refusing the bound, and `PropagateUnsignedSignedRelationship` is folded into the same `limit_signs` step. The real `Limit` takes the type's size and returns "no bound" instead of clamping.
- `unsat` is restored immediately and never propagated, as in the real `prove` loop, but this entry also treats a block whose incoming tree edge is `unsat` as unreachable and removes the edge during the walk, which the real pass does with `removeBranch`.
- Branches are removed only from `BlockIf` blocks with two successors. A jump table, a `BlockFirst` block or a block with one successor is not modelled, which is why `getBranch` here only needs the branch direction and the number of predecessors.
- The real pass relies on later passes to fold the check and delete the dead block. This entry does both at `stage_trim` time so that the dump after the stage shows the final shape: the check becomes a `ConstBool`, and a block with no predecessors left is dropped along with the values only it used.
- Size limits are fixed (`MAXFUNCS`, `MAXBLOCKS`, `MAXVALUES`, `MAXARGS`, `MAXDEPTH`, `MAXUNDO`); the real pass uses slices and maps.
- The program is run twice at the end by an interpreter, once on a copy of the SSA taken before the walk. `prove` has no counterpart to this; it is the entry's way of showing that the facts and the rewrites agree with the real answer.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/go-prove/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Portability

The dumps must be byte-identical under gcc and clang. Every `fprintf` call therefore has at most one argument that can have a side effect, no function returns a value that is used twice in one expression, and no argument list mixes calls and uses of the values they produce. The only output on stdout is the program's own output, written once at the end of `main`; everything else goes to stderr.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-29 | The agent that wrote the entry (self review, no independent reviewer) | The source files listed above, read at the pinned commit | The dominator walk, the checkpoint and restore, the two domains, the two posets and the edge removal were compared with `prove`, `flowLimit`, `addValueFact`, `simplifyBlock`, `removeBranch`, `getBranch` and `DominatorsSimple`, and every example was traced through the dump. The simplified `Limit` arithmetic, the dense-matrix poset and the check folding are the entry's own, and the parts listed as not read were not checked. An independent review is still open |
