# salsa

A cut-down Salsa, the incremental query framework built on the incremental recompilation techniques developed for rustc: a compiler is a graph of memoized queries, and an edit re-runs only what depends on it. The graph is not written down anywhere; each query body records the queries it read while it ran.

## The idea

- **A compiler asks queries.** Instead of passes that walk the whole program, everything is a query: `parse(module)`, `type_of(item)`, `region_of(place)`. A query is a memoized function keyed by its arguments, so `sum(10)` and `sum(9)` are two entries in the same table, and a recursive query is a chain of keys that ends at a base case.
- **The body records its own dependencies.** While a body runs, every query it demands is added to its dependency list in read order. Nothing declares the edges in advance, so a body that takes the false arm of an `if` never depends on what the true arm would have read. `branch` shows the difference: the body mentions `a`, `b` and `less()`, but the executed `result()` is recorded as reading only `less()` and `b`. A dependency read twice, such as `y` in `square() = y * y`, appears once, because the edges are a set in first-read order.
- **One revision, one stamp per input field.** The database has a revision counter. Setting an input bumps it and stamps that field with the new revision. A setter always records a write, even when the new value equals the old one. The five conventional examples rely on that: their edit writes the same value, so the output stays conventional while the revision still moves, and the queries that read the field are forced to re-run.
- **Verification is cheaper than execution.** Every memo remembers the revision it was last verified in. On demand, if that is not the current revision, the memo asks each recorded dependency `maybe_changed_after(verified_at)` in read order and stops at the first one that changed. If none did, the memo is marked verified and its body does not run (green). In `edit`, `square()` is verified from its input `y` while `double()` and `total()` run again (red).
- **A re-run body can still be green.** When a body is forced, its new value is compared with the old one. If they are equal the memo is backdated to its old changed-at revision, so the queries above it see no change and are not re-run. `arithmetic` and `branch` show this: the edited input forces one query to re-run, the value comes out the same, and the query above is verified so its body never runs.
- **A verified memo answers from one comparison.** `maybe_changed_after` on a memo that was already verified in this revision compares its changed-at revision and walks no further. `chain` reaches `step1()` from `side()` after the chain above already verified it, and the dump shows that check going straight to `changed` with no dependencies of its own.
- **The walk goes in read order and stops early.** The order matters because a changed dependency can mean the body would have taken another path and read different queries afterwards, so the deps recorded after it are no longer meaningful. `chain` records the rewrite of the whole chain, `edit` skips the untouched branch, and `loop` and `call` walk down the recursive keys and verify every one of them without running a body.

The entry is checked against the seven programs in [`examples/`](examples/). The database, the memo table, every read edge, the verification walk and the recompute trace are in `dumps/<example>/stages.txt`.

The first five examples are the conventional ones. Their query graphs compute what the Lua programs compute: `hello` concatenates three inputs, `arithmetic` is `(two + three) * four - six`, `branch` takes one arm of an `if` after a comparison query, `loop` is the recursive sum to the limit, and `call` is the recursive factorial. The last two are this entry's own. `edit` changes `x` and shows one query re-run, one sibling verified and reused, and the downstream query re-run from the new value. `chain` edits the input at the bottom of a five-query chain, so the verification walks the whole chain and every query on it re-runs; `side()` reads both `leaf` and `step1()`, so its `leaf` check is unchanged while its `step1()` check answers from one comparison, because the chain above already verified `step1()`. Read the other way round, an edit to `leaf` would have woken only `side()`.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_queries` | Prints the input queries with their values and stamps, the derived queries with their bodies, the dependencies each body would read, and the world revision |
| `stage_compute` | Demands the output, evaluates each query on first use, captures the dependencies it actually read in read order, memoizes the value and prints the memo table and every read edge |
| `stage_edit` | Sets one input, bumps the revision, stamps that field as changed and lists the memos that are now stale |
| `stage_recompute` | Demands the output again: verifies dependencies in order with a `maybe_changed_after` check, reuses memos whose dependencies are all unchanged, re-runs the bodies that are forced, backdates equal values, and prints each query as verified or recomputed |
| `stage_run` | Prints the output and the counters: queries computed, verified and recomputed, and dependency edges checked |

## What it leaves out

No procedural macros, no Rust and no source language: each example is a query graph built in C, with bodies as expression trees, next to the Lua program that prints the same result. There are no cycles or fixpoint iteration, so every query family here lowers its key and the graph is a DAG. There is no durability, so every input is checked field by field. Tracked structs, interning, accumulators, untracked reads, specified memos, LRU eviction and persistence are absent, and so are parallel snapshots and cancellation. The database holds one revision and one thread.

The dependency set keeps the first-read order and drops later reads of the same query instance, as salsa's edge set does. Value equality is structural, so backdating compares the value itself instead of a hash.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to the real source, the list of what was dropped, and the comparison with salsa and rustc.