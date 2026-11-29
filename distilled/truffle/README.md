# truffle

A cut-down Truffle: an interpreter whose AST nodes rewrite themselves as they see more value types, and a partial evaluator that inlines the tree into a graph with type guards, then discards that graph when a guard fails and runs the tree again.

## The idea

Truffle gets a JIT without writing one per language by making the interpreter itself the compiler input.

- **A node specializes itself.** Every arithmetic node starts uninitialized. The first value type it sees installs one cached case, a second type adds a second case, and a third type makes the node generic; the graph later guards each node that has cached cases with one check over that list. `stage_specialize` runs a warm-up, prints each rewrite, then prints the profile.
- **The tree is constant data.** Partially evaluating the AST is just running it, except that a variable reads a compile-time value instead of a slot. `stage_pe` walks the tree in call order and emits a graph op for each arithmetic evaluation, reusing the op that already holds a variable's or a literal's value.
- **Constants fold during the walk.** A node whose operands are both known produces a constant, so an `if` on a constant condition only ever parses the arm that runs. The other arm leaves no code behind.
- **A known type becomes a guard.** When a node has cached cases the graph gets a type check over that case list before the arithmetic op, even when both operands are constant. `stage_opt` proves the checks whose operands are constants and removes them, folds the arithmetic that has become constant, and drops ops that no live statement reaches.
- **A wrong type deoptimizes.** The graph interpreter tests each guard. On a mismatch the compiled graph is thrown away, the node learns the new type case, and the tree interpreter runs instead, which is the same escape hatch the real runtime uses: `transferToInterpreterAndInvalidate`.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_ast` | Dumps the hard-coded node tree with the specialization state of every arithmetic node |
| `stage_specialize` | Warms the tree up, rewrites each node from uninitialized to monomorphic, polymorphic or generic, and prints the profile |
| `stage_pe` | Partially evaluates the tree into graph ops with guards and frame states, inlining a call whose folded body leaves no statements |
| `stage_opt` | Folds guards and constants, reuses identical arithmetic, removes dead ops, and dumps the final graph |
| `stage_run` | Runs the graph, reports guard exits and calls left to the interpreter, and falls back to the tree on a failed guard |

## The examples

The five conventional programs (`hello`, `arithmetic`, `branch`, `call`, `loop`) are the ones that most entries share. Two more are here for this design:

- `rewrite` calls one `inc` function with an int, then a double, then a string held in a variable. The node widens to a polymorphic case during warm-up, and the string fails a guard at run time, so the graph is discarded and the rewrite to generic is visible.
- `pe` calls a function only with constants, twice with the same int and once with a double. Partial evaluation folds both arms of `classify` into constants, proves the comparisons `3 < 4` and `4 < 3` true and false, and leaves no guard in the final graph.

## What it leaves out

No parser: the node tree of each example is built by hand. No Truffle DSL (`@Specialization`), no real frame states or virtual frames for materializing interpreter state (only a compile-time slot environment that is printed and otherwise unused), no inlining heuristics, no branch profiling, no on-stack replacement, no machine code, no object model. Values are only int, double, bool and interned string, and a deoptimization restarts the program in the tree rather than resuming from the guard's frame state.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to the Truffle and Graal sources at the pinned commit, which files were read and which were not, the deliberate deviations, and the comparison with the real partial evaluator.