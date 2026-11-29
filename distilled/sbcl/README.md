# sbcl

A cut-down version of SBCL's constraint propagation over IR1: a flow fact is a set of constraints, two paths are joined by intersecting their sets, the blocks are iterated in Tarjan SCC order, and the derived types then decide tests, rewrite refs and delete dead code.

## The idea

SBCL gets flow-sensitive type information without solving a type lattice. It carries a set of constraints instead, and this entry is built around what that choice costs and buys.

- **A fact is a set of constraints.** `(typep x T)`, `(< x y)` and `(eql x c)` live in a hash-consed universe, and a block's IN and OUT are bitsets over it. A constraint made in two different blocks is one number, so comparing two facts is comparing two bitsets.
- **A join is an intersection.** A fact holds at a block only if it holds on every path into it, so the two paths are joined by intersecting their sets. Two different range tests on one variable therefore cancel each other at the merge, where a lattice of facts would have to pick a weaker one.
- **What the join drops is put back as a type.** When every predecessor had something private to say about a variable, `join-type-constraints` synthesizes one `(typep x ...)` from the union of the types those paths imply. In `join`, three casts of one parameter become `[0,3]|[7,12]` at the merge, so the information survives in that weaker form.
- **Calls pass facts across.** A local function's entry set is the intersection of the sets its call sites send, with the callee's parameter constraints cleared and each argument's declared type asserted. A callee sees what every caller established, and a call site that passes a constant is as good as a test inside the callee.
- **SCCs first, then a fixpoint.** The constraint graph is the block graph plus the call edges. Tarjan gives its SCCs in topological order, and a cyclic SCC is iterated until no block's IN changes. That is this entry's whole driver: no worklist and no priorities, where SBCL keeps a block worklist inside each SCC.
- **Types are derived once, then used.** After the fixpoint `type-from-constraints` intersects a variable's declared type with every constraint its set holds, an `eql` turns every ref into a constant leaf, and a numeric type narrowed twice is widened to the next threshold so a loop settles. The derived types then decide IF tests, delete casts whose asserted type already follows, and keep only the blocks that are still reachable.

The entry is checked against the fourteen programs in [`examples/`](examples/). Five of them (`hello`, `arithmetic`, `branch`, `call`, `loop`) are copied from [`distilled/clang`](../clang/), and nine are written for this entry. The constraint universe, every block's set, each SCC and its rounds, the derived types and every deletion are in `dumps/<example>/stages.txt`.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_ir1` | Shows the IR1-like input: blocks of lvars with calls, casts and type tests |
| `stage_constraints` | Hash-conses the constraint universe and fills in each block's GEN and its IF arm sets |
| `stage_propagate` | Builds the constraint graph, orders its SCCs with Tarjan and iterates each SCC to a fixpoint |
| `stage_derive` | Derives a type per lvar, rewrites eql refs, widens, deletes redundant checks and dead blocks |
| `stage_run` | Prints the counters and interprets the surviving blocks |

## What it leaves out

No parser: each example's IR is built by hand, and its Lua program is only the oracle for the output. The type algebra is integers only: a type is up to four intervals plus `any`, so ranges, member types and negation are there, but arrays, functions, floats, conses, characters and the rest of SBCL's CTYPE are not, and anything outside that shape becomes `any`. The constraint kinds are four (`typep`, `<`, `>` and `eql`), and `eql` only exists against a constant, not between two variables. There is no IR2 and no back end: the entry interprets its own IR instead of emitting machine code. A loop is written as a recursive local function, so its SCC comes from recursion rather than from a back edge, which leaves the IR without PHIs or mutable variables. Widening uses one global threshold table (the powers of two and the program's constants) rather than SBCL's per-component one. The five conventional examples are copied unchanged from `distilled/clang`.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to SBCL's source, which files were read and which were not, and what was dropped.