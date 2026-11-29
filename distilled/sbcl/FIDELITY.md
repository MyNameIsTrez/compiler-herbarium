# Fidelity: sbcl

Real design being mimicked: SBCL's constraint propagation over IR1, the flow-sensitive type pass in `src/compiler/constraint.lisp`: a flow fact as a hash-consed set of constraints, joins by set intersection, a synthesized covering typep where the intersection lost everything, propagation in Tarjan SCC order, and the derived types used to rewrite refs and delete redundant checks.

Reference material used:

- Source: SBCL at commit `34bab7d6154f5bd313f8e2c1195c753b5dfe0c76`, read through `raw.githubusercontent.com`. Files read: `src/compiler/constraint.lisp` in full (`find-or-create-constraint`, `conset-add-constraint`, `conset-intersection`, `conset-union`, `conset-difference`, `type-from-constraints`, `type-after-comparison`, `constrain-integer-type`, `constrain-real`, `component-widening-thresholds`, `widen-numeric-bound`, `widen-numeric-type`, `constrain-ref-type`, `delete-redundant-set`, `constraint-propagate-from-args`, `constraint-propagate-in-block`, `constraint-propagate-if`, `find-block-type-constraints`, `use-result-constraints`, `block-out-for-successor`, `join-type-constraints`, `compute-block-in`, `update-block-in`, `constraint-predecessors`, `constraint-sccs`, `propagate-constraints-in-scc`, `find-and-propagate-constraints`, `constraint-propagate`).
- Consulted, not read in full: `src/compiler/ir1tran.lisp` for how refs, lvars, IF nodes and combinations are built, `src/compiler/ir1util.lisp` for `derive-node-type` and the IR1 node utilities, and `src/compiler/ir1final.lisp` for the finalize pass that consumes derived types.
- Not read: the compiler main loop, `ir1opt.lisp`, `seqtran.lisp`, the IR2 conversion and every back end, the type (`ctype`) implementation itself, the hash-consing tables, and the SBCL manual. No paper or article was read.
- The real SBCL was not built or run, so there is no comparison of output (see below).

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_ir1` | IR1 construction | `ir1tran.lisp`, `ir1util.lisp` (both consulted) | Blocks of nodes over lvars: constants, arithmetic, comparisons, typep tests, casts, calls, IF, JUMP and RETURN. One definition per lvar, a declared type on parameters and casts, and local functions with arguments | The translator, so there are no forms, no lexical environment, no lambda lists, no global functions, no multiple values, no cleanups and no exit points. Values and types are integers only |
| `stage_constraints` | `constraint-propagate-in-block`, `constraint-propagate-if`, `add-test-constraints`, `constraint-propagate-from-args`, `find-or-create-constraint`, `conset-add-constraint` | `constraint.lisp` | A hash-consed universe of `typep`, `<`, `>` and `eql`, one GEN per block from its casts, the consequent and alternative sets of an IF from its comparison or typep, and a call-site set with the callee's parameters cleared and each argument's declared type asserted | No `eq`, `neq`, var-to-var `eql`, complement constraints beyond one negation bit, no ref preprocessing, no MV-BIND, no back propagation from the callee to the caller beyond what the call site sends |
| `stage_propagate` | `constraint-propagate`, `find-and-propagate-constraints`, `constraint-sccs`, `propagate-constraints-in-scc`, `compute-block-in`, `update-block-in`, `block-out-for-successor`, `join-type-constraints` | `constraint.lisp` | The reversed block graph with call edges, Tarjan SCCs in topological order, IN as the intersection of predecessor sets (call-site sets for a local entry), the typep synthesized from the union of what the predecessors privately imply, and a per-SCC fixpoint with the changed-block count | No worklist or throttling beyond the fixpoint, no `maybe-terminate-block`, only one synthesized typep per variable, and no use of the "all previous outs computed" distinction that the real `join-type-constraints` takes as an argument |
| `stage_derive` | `constrain-ref-type`, `type-from-constraints`, `type-after-comparison`, `constrain-integer-type`, `component-widening-thresholds`, `widen-numeric-bound`, `widen-numeric-type`, `delete-redundant-set`, and `derive-node-type` in `ir1util.lisp` | `constraint.lisp`, `ir1util.lisp` | The derived type of every used lvar from the intersection of its declared type with its constraints, `eql` refs as constant leaves, widening after two bound constraints, deletion of casts whose asserted type already follows, resolution of IF tests the types decide, and a reachability pass that deletes dead blocks | The CTYPE algebra (see the deviations), no `constrain-real`, no floats, characters, arrays, functions or conses, no type derivation through combination functions or function results, no IR1 optimizer, and no second derivation after the deletions |
| `stage_run` | Nothing of SBCL's IR2 or back end | Not read | A small interpreter of the IR that runs the surviving blocks and the counters of the run | All of IR2, the code generators and the runtime. SBCL compiles this IR to machine code; this entry does not |

## Deliberate deviations

- **The type algebra is intervals.** A type is up to `MAXIV` (4) integer intervals plus `any` (the whole line) and the empty set. Ranges, member types (points) and negation by subtraction are expressible; arrays, functions, conses, characters, floats and every structured CTYPE are not, and a declared type outside the interval shape becomes `any`. This is sound for the tests the entry can build, but it is a much smaller lattice than SBCL's CTYPE, where a `typep` can name any type. The synthesized type at a join is the union of the predecessors' interval types, so it may be weaker than the union of their real types.
- **Constraints are a fixed universe.** `MAXCON` (192) constraints, hash-consed by a linear scan (`find-or-create-constraint` uses a hash table and a growable set). A set is a fixed 192-bit bitset (`MAXCON` rounded up), so the whole propagation is bit operations.
- **`eql` exists only against a constant.** The entry models `(eql x c)` and rewrites every ref to `x` into the constant leaf `c` in a block whose IN implies it. SBCL also records `eql` between two lvars, inherits constraints through it (`inherit-constraints`, `maybe-add-eql-var-lvar-constraint`) and handles the transitive consequences, which the entry leaves out.
- **Loops are recursive local functions.** The IR has one definition per lvar and no PHIs, so a loop is a local function that calls itself, and the cycles in the constraint graph are call cycles. SBCL's IR1 has mutable `lambda-var`s and back edges in the block graph; the SCC machinery is the same, but this entry never sees a CFG back edge.
- **Widening is a fixed table.** The entry counts the bound constraints on a variable in the block's IN and widens when there are at least two, moving the upper bound to the next value in a 64-entry threshold table. SBCL counts how many rounds a ref was narrowed and derives per-component thresholds from the constants in the component (`component-widening-thresholds`, `widen-numeric-bound`).
- **The deletions happen once, after the fixpoint.** SBCL deletes redundant sets and terminates blocks inside `constraint-propagate`, and the IR1 optimizer runs after it. Here `stage_derive` derives types, deletes the satisfied casts and decided tests, then marks the reachable blocks; nothing iterates afterwards.
- **Calls are local and narrow.** A function has at most `MAXARGS` (2) parameters, a call passes only declared (non-`any`) argument types as constraints, and the callee's entry set is the intersection over its call sites. SBCL's `constraint-propagate-from-args` considers more cases (including the callee's result constraints with `use-result-constraints`).
- **No SBCL run.** The real compiler was not built or run here, so no output is compared. The algorithm and the names above were checked against the source, not against a running SBCL.
- **Sizes are caps.** `MAXFUN` 8, `MAXBLK` 48, `MAXLV` 160, `MAXNODE` 320, `MAXNODES` 24, `MAXCON` 192, `MAXARGS` 2, `MAXIV` 4, `MAXTH` 64. Exceeding one of them stops the program instead of growing an array.
- **The IR is built by hand.** One builder per example writes what `ir1tran` would produce for a small Lisp subset. The examples' `program.lua` files are only the oracle for the output, which is why the entry has no parser.

## Comparison with the real tool

SBCL was not built or run at the pinned commit, so this entry has no side-by-side comparison like the QBE or clang entries. The propagation order, the intersection join, the synthesized typep, the eql rewrite, the widening and the check deletion were written from `constraint.lisp` and the IR1 utilities, and the stage names in the table above are the real function names. The parts listed as not read were not checked. An independent review against a running SBCL is still open.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/sbcl/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Note on statement order

The builders add one node per statement, and no two side-effecting calls share an argument list, an initializer or a comma expression. The order in which the IR is built, and therefore the committed dumps, cannot depend on the order in which the C compiler evaluates arguments, so gcc and clang produce the same bytes.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-29 | The agent that wrote the entry (self review, no independent reviewer) | `src/compiler/constraint.lisp` at the pinned commit, and the consulted parts of `ir1tran.lisp`, `ir1final.lisp` and `ir1util.lisp` | The stages, the intersection join, the synthesized typep, the eql rewrite, the widening thresholds and the deletions were checked against the read source; the type algebra was cut to intervals on purpose. The real SBCL was not built or run, so no output was compared, and the parts listed as not read were not checked. An independent review is still open |