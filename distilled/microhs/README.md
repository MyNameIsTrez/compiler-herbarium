# microhs

A cut-down copy of MicroHs, Lennart Augustsson's small Haskell compiler: lambda lifting and bracket abstraction erase every lambda into the combinators S, K, I, B and C, and the result runs as a graph of application nodes that is reduced in place.

## The idea

MicroHs does not build a closure or an environment for a lambda. Once the lambdas are gone, a function is a tree of combinators with nothing to capture, so the only heap the program needs is the graph of application nodes that the program itself is.

- **The term.** `stage_core` writes the program of each example as a term of variables, application, lambda, let, recursive let, integer and string literals, and primitives (`+`, `-`, `*`, `<`, `if`, `print_i`, `print_s`, `Y`). There is no parser; the term is built by hand in the shape a desugarer would leave behind.
- **Lambda lifting.** `stage_lift` gives every lambda chain a name and makes it closed by turning the local variables it captured into extra leading parameters, so a use of the lambda becomes a call that passes them. A recursive binding has no closed form, so it becomes the fixed point `Y (\f. ...)`, the same rewrite as `letRecE` in `MicroHs.Desugar`.
- **Bracket abstraction.** `stage_bracket` removes the lambdas one binder at a time. `abstract x x` is `I`, `abstract x (f a)` is `S` applied to the two abstractions, and a term in which `x` is not free becomes `K` of that term. The S/K patterns are then rewritten as `MicroHs.Abstract` rewrites them (`S (K e1) I` to `e1`, `S (K e1) e2` to `B e1 e2`, `S e1 (K e2)` to `C e1 e2`, and so on), and every rewrite is printed. A let whose right side does not mention the abstracted variable stays a let, so its value remains one shared node.
- **The graph.** `stage_graph` lays the resulting terms out as nodes. An application node holds two children, every combinator, primitive and literal is one leaf, and a binding is one node that every use shares, so a let is a thunk until its first use. The dump numbers the nodes, counts their parents, and shows the spine stack the reducer will walk.
- **Reduction.** `stage_run` walks that spine to the head, reduces the outermost saturated redex, and writes the result into the redex node itself, so every other reference to the node sees the value at once. `Y` overwrites its node with `x (Y x)`, an indirection is followed on entry, and a primitive forces the arguments it needs with a nested call. The trace prints the first 32 reductions, every `Y` unfold and every shared update, and then the counters.

`compose` is the bracket abstraction at its clearest: `\f. \g. \x. f (g x)` collapses to the single combinator `B`, `inc` becomes `C + 1`, and `const` produces a plain `K`. `fac` shows `Y` unfolding a local recursive helper, and every call to it overwrites the redex node with the result. `call` and `loop` are the same fixed point with and without an accumulator, and `branch` shows `if` forcing only the arm it chooses. `pipeline` is the deep case: fifteen stages inside one lambda make bracket abstraction rewrite a body fifteen layers deep, and every call walks that whole chain, so the graph and the reduction are stressed rather than a few nodes.

The entry is checked against the eight programs in [`examples/`](examples/). The program after each stage and a trace of the graph reduction are in `dumps/<example>/stages.txt`.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to the real source and the list of what was dropped. The short version: no parser, no type checker, no data types or case, only S, K, I, B and C rather than the wider combinator set, no garbage collector, and a hand-built interpreter in place of the serializer and the C runtime. MicroHs was not built or run, so the comparison is with its source only.
