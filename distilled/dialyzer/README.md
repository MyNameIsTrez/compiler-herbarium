# dialyzer

A cut-down Dialyzer: it builds the call graph of a small Core Erlang style module, splits it into strongly connected components, infers a success typing for every function as the least fixpoint of the constraints its call sites and clauses place on it, and warns about a call whose argument type is disjoint from the callee's inferred domain.

## The idea

Dialyzer does not type-check against annotations. It infers what a function does with the arguments it is actually given, and the interesting part is how that inference is organised:

- **The unit of inference is the function's domain, not a program point.** A function gets a type `fun(Domain...) -> Range` where the domain is what its clauses and its call sites jointly demand. `f(X) -> X + 1` demands an integer of `X` because `+` does, so `f/1 :: fun(integer()) -> integer()`.
- **Constraints come from two directions.** A clause pattern says what shape the argument has (`nil`, `cons`, an atom). The body says what it is used for: an operand of `+` or `<` must be an integer, and an argument passed to another function is met with that function's domain.
- **The call graph is solved bottom up, one SCC at a time.** A function that is not recursive can be typed once; a recursive SCC is solved by repeated rounds until a round changes nothing. The domain of a function only grows, because each clause contributes a union into it.
- **Warnings are intersections at call sites.** For every call, the argument's type is met with the callee's inferred domain. An empty meet (`none()`) means the call can never succeed, which is dialyzer's classic "the success typing of the call is none()".

The types here are deliberately tiny: a type is a set of four constructors, `nil()`, `cons()`, `integer()` and `atom()`. Empty is `none()`, the full set is `any()`, so union is a bitwise or and intersection a bitwise and. That is enough to show a list length function widening from `nil()` to `nil()|cons()`, and enough to catch `f('ok')` where `f` wants an integer.

## Examples

| Example | What it exercises |
|---------|-------------------|
| `hello` | One call to the builtin `print/1`, whose domain is `any()` |
| `arithmetic` | Integer literals and `+`, `-`, `*`; every operand must be an integer |
| `branch` | A `case` on a comparison, with two atom clauses |
| `call` | Recursive factorial: a self-recursive SCC solved by rounds |
| `loop` | A two-parameter tail loop; both parameter domains are inferred |
| `widen` | `len/1` delegates to a recursive worker; the worker's parameter grows `nil()`, then `nil()|cons()`, then stops |
| `disjoint` | `f/1` is called with an atom, so the call can never succeed. A second, live call to a list-only `sum/1` is also warned about, and both the call and the `case` around it fall through at run time |

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_core` | Prints the hardcoded Core-like functions: patterns, bodies, `case`, `let`, calls and literals |
| `stage_callgraph` | Adds an edge for every call to a function of the module, closes the graph transitively and ranks the SCCs so that callees come before callers |
| `stage_constraints` | Walks every clause and prints the constraints the body places on its parameters: integer operands, call arguments met with the callee domain, and the narrowing of a `case` on a parameter |
| `stage_solve` | Solves each SCC by rounds, one clause further per round, printing the old type next to every change until the fixpoint, then the final success typings |
| `stage_warn` | Re-walks the bodies under the final table, collects the type of every call argument, and warns when it is disjoint from the callee's domain |
| `stage_run` | Interprets the Core-like term so stdout is the output of the example's Lua twin |

## What it leaves out

No lexer or parser: the examples are built as calls to the term constructors. Patterns are only variables, atoms, `nil` and `cons(var, var)`, and types are only the four constructors above, so there are no tuples, maps, records, binaries, funs, integer ranges or atom unions. There is one module, no PLT, no behaviours, no opaque types, no success typing of higher-order values, and no per-program-point dataflow refinement: a call site is checked against the clause-level environment. The solver does not use Dialyzer's `?TYPE_LIMIT` widening operator; the lattice is small enough that the rounds always terminate.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to the real passes, which files were read and which were not, and what was dropped.
