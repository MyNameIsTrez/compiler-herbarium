# flambda2

A cut-down copy of Simplify, the optimiser at the centre of OCaml's Flambda2 middle end: a program in continuation-passing style whose expressions never nest, a traversal run to a fixpoint that propagates downwards and rebuilds upwards, and an interpreter for the result.

## The idea

Flambda2 compiles OCaml through the lambda calculus to a CPS term. A function does not return a value to its caller; it calls one of its parameters, a continuation, with the result. `let` binds a variable to one operation, `let_cont` names a continuation and its handler, and a term ends in `apply`, `apply_cont` or `switch`. Because every binding is flat, inlining is not a copy of a tree into a tree: a function body or a continuation handler is a block that is spliced into a hole.

- **One term language.** `stage_term` writes five forms by hand: `let` of a variable to an alias, a constant or an arithmetic operation, `let_cont` for a non-recursive or recursive continuation, `apply` to a known or an external function with a continuation, `apply_cont` to a variable continuation, and `switch` on a variable with one arm per value and a default. Every variable carries a type (`int`, `bool`, `str`, `fun`, `cont`), and the printer writes the program in a readable syntax.
- **Downwards, then upwards.** `stage_simplify` runs each round in two halves. The first half substitutes a constant or an alias, folds arithmetic on two constants, keeps only the chosen arm of a switch whose scrutinee is known, and, as it returns, removes a `let` nobody reads and a continuation nobody jumps to. The second half rebuilds a term upward from its simplified parts, inlines a small known function or a continuation with exactly one `apply_cont`, drops continuation parameters that the handler never reads, and leaves a recursive call or a call to external code alone.
- **Every decision is logged.** The upward half decides at each `apply`: no Flambda code for the callee, a recursive callee, a body larger than `INLINE_MAX`, an inlining depth already at `MAX_DEPTH`, constant arguments (recorded as a specialisation), or plain inline. After each half the whole program is printed, and the log line names the rule that fired. The two halves repeat until a round changes nothing.
- **Continuations are closures.** `stage_run` interprets the simplified program. A continuation value is its handler together with the environment of the `let_cont` it came from, an `apply` creates a frame for the callee's parameters and its return continuation, an `apply_cont` jumps to the captured handler, and a `switch` chooses an arm by value. The only external functions are `print_int` and `print_str`, which print and then jump to their continuation.

`inline` shows the whole inlining decision: the chain `c`, `b`, `a` is walked until the depth limit stops it, the constant arguments of `inc` and `pick` are recorded, and the program folds down to one print. `continuation` shows a continuation that keeps its three uses (`k_join`) losing the parameter its handler never reads, while `k_hit` and `k_miss` are inlined at their single use. Both programs were written with the builders in `main.c`, and each `program.lua` is the same program in Lua, used only to generate the expected output.

The entry is checked against the seven programs in [`examples/`](examples/). The program after each stage and each simplify round is in `dumps/<example>/stages.txt`.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to the real source and the list of what was dropped. The short version: no parser and no type lattice, five of the six real expression forms, switches with a default arm, no speculative inlining or cost model, and an interpreter in place of the Cmm back end.