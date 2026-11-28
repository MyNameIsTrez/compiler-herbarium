# Fidelity: rustc

Real design being mimicked: the non-lexical-lifetime (NLL) borrow checker in rustc, the part that solves regions as a graph and then checks loans by dataflow. Polonius is the alternative design, and the readme says how the two compare.

Reference material used:

- Source: [rust-lang/rust](https://github.com/rust-lang/rust) at `b6c79e88af6825838aed7c6a159e7e0b00259443` (downloaded file by file with no clone). Files read: `compiler/rustc_borrowck/src/region_infer/region_context.rs` (`solve`, `propagate_constraints`, `check_type_tests`, `eval_verify_bound`, `eval_outlives`, `contains_points`), `compiler/rustc_borrowck/src/constraints/mod.rs`, `compiler/rustc_borrowck/src/constraints/graph.rs`, `compiler/rustc_borrowck/src/borrow_set.rs`, `compiler/rustc_borrowck/src/dataflow.rs` (`Borrows`, `OutOfScopePrecomputer`), and `compiler/rustc_borrowck/src/lib.rs` (`Reservation`, `Activation`, `check_access_for_conflict`).
- Not read: MIR building and the type checker, which run before the borrow checker; `region_infer/values.rs`, `region_infer/mod.rs`, `nll.rs`, and `type_check/liveness` beyond knowing where it is used; `places_conflict.rs`, so the place-conflict and access-depth rules here are this entry's reading of `check_access_for_conflict` only; the graph and bitset libraries (`rustc_data_structures`); the diagnostics; the Polonius mode of the borrow checker.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_mir` | MIR building, which finishes before the borrow checker starts | Not in `rustc_borrowck`: the borrow checker is handed a `Body` | A control-flow graph of blocks and statements over locals that are integers or references to a region variable, with one point per statement and one per terminator | Rust, the parser, the type checker, drop elaboration, closures and all of MIR construction. The bodies are built by hand in the entry |
| `stage_constraints` | Region inference input: the outlives constraints from type checking, the region seeds from liveness, and the borrow set | `constraints::OutlivesConstraintSet` and `constraints/mod.rs`; liveness from `type_check/liveness`; loans from `borrow_set.rs` (`BorrowSet::build`) | Universal region `'static`, one region variable per reference local, borrow and temporary, liveness of reference locals, loans with region, place and kind, and outlives constraints tagged `assign`, `reborrow` or `call` | The constraint categories of rustc (`TypeOutlives`, `CallArgument`, derived and domain constraints) and their propagation; bounds and placeholders; the `MaybeLiveLocals` dataflow (a backward may-analysis over points is used instead); move paths and the `BorrowKind` variants beyond shared and mutable. See below |
| `stage_regions` | `RegionInferenceContext::solve` and `propagate_constraints`, with the SCC order from `constraints/graph.rs` | `region_infer/region_context.rs` | The constraint graph, its strongly connected components, the order with successors first, one union pass over the components, and `contains_points`-style membership for the type tests | rustc's `RegionElement` and interval representation (a bitset over points is used), the `rustc_data_structures` SCC implementation (replaced by a mutual-reachability condensation), `liveness_constraints` as a separate constraint kind, remembered `RegionValues` for diagnostics, and the error paths. The pass does no iteration because the condensation already orders the components |
| `stage_loans` | The `Borrows` dataflow pass, `OutOfScopePrecomputer`, `BorrowSet` activation, and `check_access_for_conflict` | `dataflow.rs`, `borrow_set.rs`, `lib.rs` | Loans in scope carried forward over the CFG, a kill point for each loan, a second set for two-phase activations, and the conflict rules for writes, reads and activations | The two-phase flow at the terminator and the `Kill`/`Gen` use-def detail; the `MaybeInitializedPlaces` and `EverInitializedPlaces` analyses; `places_conflict` and `AccessDepth`; raw-pointer wildcard loans; the `BorrowIndex` equality sets; the borrow-live-on-entry dataflow; and error reporting beyond one line per conflict |
| `stage_check` | `check_type_tests` and the final borrow errors | `region_infer/region_context.rs`, `lib.rs` | One type test per checked type (`int: 'static` and `&'r int: 'r`), evaluated by set inclusion over the solved region points, and a verdict for the function | `eval_verify_bound` and its `VerifyBound` variants, variance, the full type system, and the per-region error report |
| `stage_run` | Not part of rustc | None | A small interpreter for an accepted program | Everything. It exists so that stdout can be compared with `expected.txt` |

## Deliberate deviations

- No Rust and no front end. The examples are hand-built MIR bodies over integer locals and references, one reference per borrow, read or temporary. Reading a local takes a reference and a deref, so the examples contain loans; this is not the MIR rustc would build for the corresponding Lua program.
- One CFG point per statement and one per terminator. rustc has a `Start` and a `Mid` point for each MIR statement and treats a terminator as `Terminator` plus a return point. The graph is smaller here, and no example needs the distinction between the two points of one statement.
- Region values are 64-bit sets of points. rustc stores `RegionElement`s and compresses them into intervals, and has `RegionElement::Placeholder` and `FreeRegion` elements that this entry does not need.
- The condensation is a transitive closure followed by a scan for mutually reachable regions, not Tarjan's algorithm. The order is the topological order of the SCC graph with successors first, computed by repeatedly picking an SCC whose successors are all placed.
- Regions are universal `'static` plus one variable per reference local, borrow or temporary, and one auto region `'pN` for a callee parameter, seeded at the call point. There are no named lifetime parameters, no bounds between them, no variance and no placeholders.
- Outlives constraints come from only three places: assigning one reference to another (`'a: 'b`), a reborrow (`&*r`), and a call (the argument's region outlives the callee parameter's auto region). rustc also derives constraints from types (`TypeOutlives`), from bounds, and from the liveness of the locals.
- Liveness of the reference locals is a backward may-analysis over the points with a use set and a def set. rustc runs `MaybeLiveLocals` in `type_check/liveness`, which also handles `StorageLive` and `StorageDead` and drops; this entry treats `StorageLive` and `StorageDead` as ordinary definitions and has no drops.
- Loans are on whole locals. There are no move paths or projections, so a place is a local or, behind a reference, the local it points at. Field sensitivity, moves and initialization are left out.
- A loan's scope is exactly its region's point set. rustc solves the regions and then derives a scope with `OutOfScopePrecomputer`, which finds a single dominating point; with a bitset the set is available directly, and the dump prints the set.
- Only shared and mutable loans exist. There are no `Shallow`/`Deep` accesses, no `places_conflict` prefix rules and no wildcard loans for raw pointers.
- A write conflicts with any live loan of the same place, a read only with a live active mutable loan, and an activation with any other live loan of the place. rustc's `check_access_for_conflict` also consults `MaybeInitializedPlaces` and the two-phase use-def graph.
- A two-phase reservation is activated at the first later point that uses the reference local, found by a reachability closure followed by a scan for the smallest such point. rustc records the activation during `BorrowSet::build` by walking the uses of the two-phase temporary; the result is the same for these small bodies. A reservation that is never used again is never activated, and `two-phase` contains one such function to show that case.
- The type tests are fixed to the integer and the reference cases. `eval_verify_bound` with its `Outlives`, `NonLocal` and `Match` bounds is not reproduced, and no test involves a generic type or a projection.
- No diagnostics. A rejected program gets one line per conflict and one line per failed type test, and the dump continues with the next function. The examples' rejected variants are extra functions that are checked but never run, so stdout still matches `expected.txt`.
- The interpreter is not part of the borrow checker. It keeps one cell per local and one pointer per reference local, and the accepted `main` is the only function it runs.
- The entry was checked against the source by reading, not by building or running rustc. See below.
- The dump must be byte-identical between gcc and clang. To keep it so, no expression in this entry makes two side-effecting calls in one argument list, initializer list, declaration or pair of sibling operands, because the two compilers may evaluate those in either order. The only such calls left are to `fprintf`, which is always the sole side-effecting call in its statement.

## Comparison with rustc and polonius

rustc was not built. The five entry stages were compared by reading the files listed above at the pinned commit, and the dumps were read against those functions. No command was run against rustc.

Polonius is the other borrow checker in this repository, and the two solve the same problem differently.

- Polonius writes facts and derives loans with rules until a fixpoint. rustc builds one graph of outlives constraints, condenses it, and computes every region's points in one pass in the condensation's order. That is the point of the entry: the graph turns a fixpoint into a single ordered sweep.
- Polonius treats the loan analysis as more rules; rustc runs a conventional forward may-analysis over the CFG, with a set of loans in scope at each point and a conflict check at each access. The `stage_loans` dump shows that set at every point.
- Polonius models errors as a derived relation. rustc reports conflicts while checking accesses, so `stage_check` counts them and the earlier stage prints where they happened.
- Both derive non-lexical scopes from liveness. Polonius propagates liveness along `cfg_edge` in rules; rustc seeds each region with the points where its reference is live and then lets the outlives edges carry the seed.
- Two-phase borrows are the part Polonius models only in its newer variants and rustc handles in the dataflow as a reservation that is activated later. The `two-phase` example makes the difference visible: the rejected function keeps a shared loan alive until the reservation is activated, so the activation conflicts with it.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/rustc/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-29 | The agent that wrote the entry (self review, no independent reviewer) | The source files listed above, and the committed dumps of all seven examples | The stage order, the condensation and single propagation pass, the type tests, the loan scope and the activation rule were checked against the read text. The differences listed above are deliberate. rustc was not built or run, and the files listed as not read were not checked. An independent review is still open |