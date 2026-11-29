# julia

A cut-down copy of Julia's type inference and its method cache: abstract interpretation of a CFG to a fixpoint over a type lattice, where a value can be an exact constant, a union of types, or a type test that narrows a variable on each branch. A method is inferred once per tuple of argument types and the result is cached, and a new method definition bumps the world age and invalidates the cache entries it captures.

## The idea

Julia has no static types. A generic function is a table of methods, each with a signature over a type lattice, and a call is dispatched at run time on the types of its arguments. The compiler still gives every call a return type, so the back end can drop the dynamic dispatch, and it does that by abstract interpretation.

- **The lattice.** A lattice element is one of Bottom (the empty type, the identity of the join), Int, Float, Bool or String (pairwise disjoint concrete types), a `Union` of several of them, `Const(v)` (a value known exactly), a `Conditional` (a Bool that also records what the tested variable is on each arm), or Any (the top). A set of concrete types is a bit mask, so the join is a bitwise or and the subtype test is a subset test.
- **The join is `tmerge`.** Two elements meet at the smallest element above both. Two Consts of the same type widen to their type; Consts of different types widen to a Union; a Union with a type is the union of their masks. This is what makes a variable that is 2 on one branch and 2.75 on the other come out as `Union{Int, Float}`.
- **A type test narrows.** `isint(x)` gives a `Conditional` whose true arm restricts `x` to Int and whose false arm removes Int from it. When the branch condition is such a value, the edge into each successor carries the narrowed state, so a call after the test sees one member of the union instead of the whole union. If the test is known to be false, the true arm is still inferred, with the variable at Bottom.
- **The state is iterated to a fixpoint.** Each basic block has an entry state for every SSA value. A round walks the reachable blocks in order, evaluates each instruction against its block's state, and joins the state at every edge into the entry state of the successor. A round that moves nothing ends inference. The dump prints every round, every `tmerge` and every returned value.
- **A method is inferred once per argument type tuple.** The cache key is the generic function and the widened argument types, so `bump(Int)` and `bump(Float)` are two instances, each with its own inferred return type. A recursive or repeated call of an instance already being inferred is a hit, even before it converges.
- **World age versioning.** A method table is ordered by world age, and a call is dispatched to the most specific method installed at the caller's world. Defining a more specific method bumps the world, and every cached instance of that generic function whose dispatch changes is invalidated: its `valid_to` becomes the previous world, and the next call at the new world re-dispatches and infers a new instance. Calls of other argument types keep their instances.

The dumps in `dumps/<example>/stages.txt` show the method table and the bodies, the lattice and the joins the program needs, the inference rounds, the instances and their invalidation, and the run with its cache hits and misses.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_ir` | Prints the generic functions and the SSA body of every method: constants, arithmetic, comparisons, `isint`, calls, phis, and the instruction that installs a later method, with the parameter types from each signature and the type each instruction is built with (a literal's `Const`, `Bool` for a test or comparison, `Bottom` for a phi, `Any` for arithmetic and calls), which inference then refines |
| `stage_lattice` | Prints the lattice from Bottom up, the joins of every pair of concrete types, the joins of a pair of Consts, the joins with Bottom, `widenconst` of a Const and of a Conditional, and the method table by world age |
| `stage_infer` | Infers `@main()` to a fixpoint: the entry state of every block on every round, each `tmerge`, each narrowing by a Conditional, each constant branch that prunes an arm, each call and its instance, and the converged return type |
| `stage_cache` | Prints one instance per inferred argument type tuple, its method, its return type and the worlds it is valid in, the invalidation each new method causes, and the hit and miss counts |
| `stage_run` | Interprets the specialized instances from the entry point, going through the same cache as inference, and prints the program's output plus the instance, round, hit and miss totals |

## The examples

The first five are the conventional ones. `hello` prints a string, and `arithmetic` folds `(2 + 3) * 4 - 6` to `14`. `branch` has one test that is `Const(false)` and one that is `Const(true)`, so each prunes a different arm. `call` has `fact` with a one-argument method and a two-argument method, and the recursive accumulator call specializes `fact(Int, Int)`. `loop` sums 10 down to 1 with two phis of type Int.

`union` is the lattice example. `value(i)` returns 2 on one arm and 2.75 on the other, mixing Int and Float arithmetic, so its inferred return type is `Union{Int, Float}`. A call to `bump` sits after an `isint` test: the true edge carries `%10` as Int and specializes `bump(Int)`, the false edge carries it as Float and specializes `bump(Float)`. The false test at the end of `main` also infers an arm whose tested value is Bottom. Bottom is a subtype of every signature, so both `bump` methods stay applicable, the scan takes the first, and that arm specializes `bump(Int)` once more.

`worldage` is the cache example. `area(x::Any)` is called at Int and at Float, then `area(x::Int)` is defined at world 2. The cached `area(Int)` instance is invalidated (`valid at world 1 to world 1`), the next Int call dispatches to the new method and computes 100, while the Float call keeps the old instance and still computes 10. The run prints `10`, `100`, `10`.

## What it leaves out

No parser, lowering or optimizer: each example is a method table and a few SSA bodies built by hand, next to the Lua program that produces the same output. The type system is four concrete types, a union of them, Const, Conditional and Any. There are no parametric types, type variables, field types, tuple types, `PartialStruct`, `LimitedAccuracy`, `MustAlias` or `InterConditional`, and no inference of globals or closures.

Dispatch is a linear scan for the most specific applicable method, not Julia's method table lookup with its sorted signatures, ambiguity detection or union splitting. The method cache is a linear array keyed by the generic function and the widened argument types, not a hash table of `MethodInstance`s, and invalidation is a rescan of that array when a method is defined. There is no compiler back end: `stage_run` interprets the instances, which is this entry's stand-in for running the specialized code.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to the real source, the files read and not read, the list of deliberate deviations, and the comparison with the real inference and cache.