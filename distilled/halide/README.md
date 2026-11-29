# halide

A cut-down Halide: a pipeline of Funcs written as pure functions, a schedule that is separate from the algorithm, the region each stage must compute inferred backwards from the requested output, and one loop nest per stage built from its schedule.

## The idea

A Halide program is two things that are written separately. The algorithm is a graph of Funcs, each a pure function from integer coordinates to a value, defined only in terms of other Funcs and an input image. The schedule says how that graph is run: which dimensions to split and by what factor, in what order to walk them, and which loops to fuse. The two together decide how large every intermediate buffer is.

- **A schedule is not code.** `mid` and `out` below are the same Funcs whatever the schedule says. A schedule changes the loop nest and the size of the buffer that a stage is realized into, and that is the whole of it. The entry prints both a scheduled and a default nest over the same output, and they agree pixel for pixel.
- **Nobody writes a stage's bounds.** A stage has to compute exactly the points its consumers read, shifted by the constant offsets of each call, and a split rounds that region up to a whole number of tiles. Bounds inference walks backwards from the requested output region through those two steps. It is why a 3x3 stencil on an 8x8 output needs a 10x10 input, and why a 6x6 output under a split-by-4 schedule realizes its producer as 12x8 instead of 8x6.
- **The nest follows the schedule.** Each dim becomes one loop. A split gives an outer loop over tiles and an inner loop of the split factor; a fused pair becomes one loop over the product, with the two split indices recovered by division and modulo. A materialized Func also has an allocation, whose extent is the region bounds inference computed for it.
- **The algorithm and the schedule meet only in the nest.** Execution interprets the nest stage by stage, in realize order, storing each Func in its buffer. No machine code is generated, so the optional `code.bin` path is accepted and ignored.

The examples are hardcoded as builder calls, in the form a front end would hand to Halide. The five conventional programs are stages here too: a `hello` stage that is only an extern print, a scalar Func for `arithmetic`, a `select` for `branch`, a two-stage chain for `call`, and a checksummed row for `loop`. `blur` and `schedule` are the two that show what this entry is about.

| Example | What it exercises |
|---------|-------------------|
| `hello` | An extern stage that only prints, so it has no nest and no allocation |
| `arithmetic` | Constants, three arithmetic nodes and a call, all over a 1x1 output |
| `branch` | A comparison feeding a branchless `select` |
| `call` | A stage read four times, realized into a buffer between two loop nests |
| `loop` | A row of ten pixels, reduced to a checksum |
| `blur` | A 3x3 box filter on an 8x8 output: the input region grows by one pixel on every side, which the bounds stage shows |
| `schedule` | `mid` and `out` split by 4 and reordered to `yo, xo, xi, yi`, with `mid`'s two inner loops fused: the dump shows the scheduled nest beside the default one, and `mid` realized as 12x8 against 8x6 |

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_pipeline` | Builds the Funcs and their schedules, prints each body and its schedule, and prints the requested output region |
| `stage_bounds` | Walks backwards from the output, shifts each consumer's computed region by every call offset, unions the results into a box, and rounds each producer up to its split factor |
| `stage_loopnest` | Turns each schedule into a loop nest, prints the allocation of every materialized Func, and for a scheduled example prints the all-default nest beside it |
| `stage_run` | Interprets the nests in realize order, fills the buffers, and prints the requested output region, a checksum, a single value or a text line |

## What it leaves out

No lexer, parser or front end: the examples are builder calls. No DAG: the pipeline is a chain, so realization order is the definition order, input first, and there are no fused groups and no inlined Funcs. Every Func is root, so every one is materialized; there is no `compute_at`, `store_at` or sliding window. The split tail strategy is round-up only, and the examples split by 4 but round a 6-pixel output to 8 and a 10-pixel producer to 12. Bounds are one box per stage, which needs rectangular accesses, so no `BoundaryConditions`, no `RDom` and no tuples. There is no vectorization, unrolling, storage folding, simplifier, autoscheduler, GPU backend or machine code.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to the real Halide passes, the pinned commit, which files were read and which were not, and what was dropped.