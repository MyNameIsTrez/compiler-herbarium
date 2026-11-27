# Fidelity: halide

Real design being mimicked: Halide, the image-processing language and compiler by Jonathan Ragan-Kelley, Andrew Adams, Sylvain Paris, Marc Levoy and Saman Amarasinghe, for the part of it that is not machine-specific: a pipeline of pure Funcs, a schedule that is separate from the algorithm, bounds inference from the requested output region, and the loop nest and allocation synthesized for each Func from its schedule.

Reference material used:

- Source: [halide/Halide](https://github.com/halide/Halide) at commit `f8d34e47ae71315c440ad73c7dc3fcbc0270cae1`. The clone is sparse and holds `src/`.
- Read in depth: `src/Lower.cpp` (the order of the lowering passes, including where `schedule_functions`, `bounds_inference` and `allocation_bounds_inference` sit), `src/BoundsInference.cpp` (how a required box is collected from every consumer and how a computed box is inferred), `src/Bounds.h` and `src/Bounds.cpp` (`Box`, `box_required`, `boxes_required`, `merge_boxes`, `box_union`, `boxes_intersect`, `box_intersect`), `src/ScheduleFunctions.cpp` (`build_loop_nest`, `build_provide_loop_nest`, `build_realize`), `src/Func.cpp` (`split`, `fuse`, `reorder`, and where a schedule is stored on a Function), `src/ApplySplit.cpp` (`SplitVar`, `FuseVars`, `compute_loop_bounds_after_split`, the tail strategies), and `src/AllocationBoundsInference.cpp`.
- Read in part: `src/RealizationOrder.cpp` (`find_fused_groups` and the DFS that orders a pipeline), enough to see that this entry's chain has a single order and no fused groups.
- Not read: the front end (`src/IR.cpp` builders and the C++ operator overloads), `src/Simplify.cpp`, `src/RemoveExternLoops.cpp`, `src/StorageFolding.cpp`, `src/SlidingWindow.cpp`, `src/UniquifyVariableNames.cpp`, `src/VectorizeLoops.cpp`, `src/UnrollLoops.cpp`, `src/SplitTuples.cpp`, the automatic scheduler, the GPU back ends, and the LLVM code generation in `src/CodeGen_LLVM.cpp` and its targets. The bounds handling of `BoundaryConditions`, `RDom`, tuples, estimates and specializations was not read.
- Paper: *Halide: A Language and Compiler for Optimizing Parallelism, Locality, and Recomputation in Image Processing Pipelines*, PLDI 2013, Sections 3 (the schedule and the separation from the algorithm) and 5 (lowering and bounds inference). The paper was read for the shape of the pipeline, not as a source of code.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_pipeline` | The defined pipeline and its schedule | The Func builder in the front end (not read), `split`, `reorder` and `fuse` in `src/Func.cpp`, and the schedule stored on a `Function` | A Func is a named pure expression over two integer coordinates, written only in terms of other Funcs and the input image. The schedule is separate from the body and says which dims are split, in what order they run, and which pair is fused | The parser and the C++ front end. Bodies are hardcoded builder calls. There are no update definitions, reductions, `RDom` loops, tuples, boundary conditions, `compute_at` or `store_at`, no vectorize, unroll or parallel, and no more than two dimensions. Every call is at a constant offset, and there is no arbitrary index expression |
| `stage_bounds` | `bounds_inference` | `src/BoundsInference.cpp`, `box_required` and `boxes_required` in `src/Bounds.cpp`, and the split rounding of `compute_loop_bounds_after_split` and `SplitVar` in `src/ApplySplit.cpp` | Walking backwards from the requested output region; for every consumer, shifting its computed region by the constant offsets of each call and unioning the results into one box; rounding a producer up to a whole number of tiles by its inner split factor, because a round-up split really evaluates the extra points | No `used` condition on a box, so a stage that is tested together with its value reads the full box even where the condition is false. No estimates, no `boxes_touched`, no boundary conditions, no tuples, no vectorized or unrolled accesses whose extent differs from the loop extent, and no specializations. The output region is a rectangle rather than the union of a set of rectangles |
| `stage_loopnest` | `schedule_functions`, and the allocation from `allocation_bounds_inference` | `build_loop_nest`, `build_provide_loop_nest` and `build_realize` in `src/ScheduleFunctions.cpp`, and `src/AllocationBoundsInference.cpp` | One loop nest per Func in realize order. A dim becomes a loop; a split gives an outer loop over tiles and an inner loop of the split factor; a fused pair is one loop over the factor product, with the two split indices recovered by division and modulo. Every materialized Func is printed as a `realize` with its computed box and an `allocate` of that extent | A loop is a printed `for lo..hi`, not a `For` node with min and extent expressions and a `let` chain that the simplifier would tidy. No vectorized, unrolled or parallel loop kinds, no predicates, no `ProducerConsumer` nesting for `compute_at`, no sliding window, no storage folding or flattening, and no host pointer |
| `stage_run` | The compiled pipeline and the runtime (outside the lowering passes) | `src/CodeGen_LLVM.cpp` and the runtime (not read) | Running the stages in realize order, reconstructing `x` and `y` from the loop indices, indexing each buffer at its computed low corner, and printing the requested output region | All of it. This entry interprets the nests over static arrays. There is no LLVM IR, no machine code, no vectorized execution, no parallel runtime, no error check that an input access lands inside the declared image, and no `code.bin` |

## Deliberate deviations

- The algorithm is a chain, not a DAG. Each Func reads only the one before it, and the input image is stage 0. Real Halide takes a DAG, orders it by realization order and can fuse groups. With a chain the order is the reverse of the definition order, and no group machinery is needed.
- Every Func is root, so every Func is materialized. There is no `compute_at`, `store_at` or inlining, which means bounds inference always has a buffer to size and the allocation is always visible.
- Every access is at a constant offset from the caller's coordinates. A stencil is the case this entry is about; an arbitrary index expression, a reduction, an update definition or a tuple would need the rest of Halide's bounds machinery.
- A stage's bounds are one box. Halide unions the regions of all calls and can carry a `used` condition, which keeps a stage small when its value is only needed under a predicate. This entry has no predicates, so a plain box is enough.
- The input image is stage 0 with no body, so the backward walk terminates at it uniformly. In real Halide an input is an `ImageParam` or a `Buffer`, not a Func.
- Only the split, reorder and fuse of one level are modelled. There is no split of a split, no rename, no `gpu_*` or `serial` wrapper, and the fuse always joins the two innermost split loops, in the order the schedule lists them. Halide's `fuse` requires the two dims to be adjacent, which the printed schedule shows.
- The split tail strategy is round-up only. Halide chooses between `RoundUp`, `GuardWithIf` and `ShiftInwards`, and a shift would not grow the producer's bounds. This entry always grows them, which is the case the `schedule` dump shows.
- The lowering order is not Halide's. The real `schedule_functions` builds the nests before `bounds_inference` fills in their loop bounds, and `allocation_bounds_inference` runs after both. This entry infers the bounds first, then prints the nests and the allocations that the bounds imply, because the nest is interpreted rather than rewritten. The stages are the same four ideas in an order a reader can follow.
- The `schedule` example runs the pipeline twice, once with the real schedule and once with the all-default schedule, and prints how many output pixels differ. Real Halide compiles one schedule; the second run is this entry's check that a schedule changes the nest and the allocation but not the result.
- The input image is an analytic pattern, `(a*x + b*y + c) mod m`, instead of a loaded file, so the dump is deterministic and needs no image format.
- No machine code is generated. `stage_run` interprets the nests, and the optional second argument is accepted and ignored.

## Comparison with the real lowering pipeline

`Lower.cpp` runs, in order: a deep copy of the pipeline, loop-level locking, realization order and fused groups, `schedule_functions`, parameter checks, value bounds, clamping of unsafe accesses, `bounds_inference`, split-factor and type checks, removal of extern loops, sliding window, uniquifying, simplification, `allocation_bounds_inference`, image checks, storage folding, storage flattening, another simplification, unrolling and vectorization. This entry keeps the parts that decide the shape of the program:

1. The schedule is written apart from the algorithm, as `Func::split`, `Func::reorder` and `Func::fuse` store it (`stage_pipeline`).
2. A producer's required region is the union over its consumers of the consumer's computed region shifted by each call's constant offset, and it is rounded up by the producer's split factor (`stage_bounds`, the shape of `bounds_inference` and `box_required`).
3. Each Func gets a loop nest from its schedule and a buffer of its computed extent (`stage_loopnest`, the shape of `build_loop_nest`, `build_provide_loop_nest`, `build_realize` and `allocation_bounds_inference`).
4. The stages run in realize order over the input (`stage_run`, standing in for code generation and the runtime).

It drops every pass that needs an expression IR this entry does not have: the simplifier, value bounds, clamping, extern-loop removal, sliding window, storage folding and flattening, unrolling and vectorization. It also drops the DAG ordering and fused groups, because the pipeline is a chain. The four kept stages are the same computation on a much smaller IR, not a different algorithm.

The bounds result was checked by hand against the two stencils. For `blur`, a 3x3 box on the 8x8 output `x 0..7, y 0..7` requires `x -1..8, y -1..8`, which is exactly the output grown by one on every side, and the 10x10 input is declared to match. For `schedule`, the 6x6 output `x 1..6, y 1..6` rounds to `x 1..8, y 1..8` under a split by 4, the 1x3 stencil then requires `x 0..9, y 1..8`, and a further round-up realizes `mid` as `x 0..11` (12 wide) and `y 1..8` (8 high). The default schedule leaves `mid` at `x 0..7, y 1..6`, so the dump shows 12x8 against 8x6 for the same algorithm and the same output.

The dumps are byte-identical between gcc and clang. Every call that can change the pipeline or a builder's state is on its own statement: no two such calls share an argument list, a declaration list, an initializer list or the operands of one expression. `scripts/check-entry.sh` runs each example with both compilers and compares the committed dumps against each.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/halide/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-28 | The agent that wrote the entry (self review, no independent reviewer) | The source files listed above, the paper, and the entry's own dumps for the two stencil examples | The stage shapes were compared with `bounds_inference`, `box_required`, `build_loop_nest` and `build_realize`, and the two bounds results in the comparison above were worked out by hand. The real compiler was not built, so the dumps were not compared with real Halide output. The parts listed as not read were not checked. An independent review is still open |