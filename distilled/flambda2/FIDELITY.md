# Fidelity: flambda2

Real design being mimicked: Simplify, the optimiser of the Flambda2 middle end in OCaml, and the CPS term language that it rewrites.

Reference material used:

- Source: [ocaml-flambda/flambda-backend](https://github.com/ocaml-flambda/flambda-backend) at `f81c7cb7fa317607e3bdab02906b83a59e453ac0` (sparse clone of `middle_end/flambda2`, never built). Files read in full: `terms/flambda.mli` (the expression grammar), `simplify/simplify.ml` (the round driver), `simplify/simplify_expr.ml` (the downward half and `rebuild_expr`), `simplify/simplify_apply_cont_expr.ml`, `simplify/simplify_let_cont_expr.ml`, `simplify/simplify_switch_expr.ml`, `simplify/inlining/call_site_inlining_decision.ml`, `terms/inlining_arguments.ml`, `terms/inlining_state.ml`, `terms/switch_arm.mli`, `ui/flambda_features.ml`.
- Read in part: `simplify/simplify_let_expr.ml` (the declarations and the shape of `simplify_let0` and `simplify_let`, not the bodies), `simplify/continuation_in_env.ml` (the `Linearly_used_and_inlinable` case).
- Not read: `middle_end/flambda2/parser`, `middle_end/flambda2/types` (including `docs/types.md`), `middle_end/flambda2/from_lambda` (closure conversion), `middle_end/flambda2/to_cmm` and the Cmm back end, `simplify/flow` (`Flow.Analysis`), and the bodies of the other `simplify/*.ml` files.
- Blog: OCamlPro, [The Flambda2 snippets 1](https://ocamlpro.com/blog/2024_03_19_the_flambda2_snippets_1/) and [part 4](https://ocamlpro.com/blog/2025_02_19_the_flambda2_snippets_4/), both read in full.
- Built and run: nothing. No OCaml compiler with Flambda2 was installed, so there is no real dump to compare with.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_term` | the Flambda term | `terms/flambda.mli` | The CPS shape: `Let` with an alias, a constant or an arithmetic operation, `Let_cont` for a non-recursive and a recursive continuation, `Apply` to a known function or an external one with a continuation, `Apply_cont`, and `Switch` with one arm per value and a default. Every variable has a type (`int`, `bool`, `str`, `fun`, `cont`), and a function's return continuation is one of its parameters. The program is written with builders instead of being parsed | `Invalid`, `Allocated_const`, string constants beyond a literal, allocation modes, arity and tag metadata, `Debuginfo`, unboxed types, lifted constants and code, and the whole type lattice. There is one string type and one function type |
| `stage_simplify` | `Simplify.run` driving `Simplify_expr.simplify_toplevel` | `simplify/simplify.ml`, `simplify/simplify_expr.ml`, `simplify/simplify_let_cont_expr.ml`, `simplify/simplify_apply_cont_expr.ml`, `simplify/simplify_switch_expr.ml`, `simplify/inlining/call_site_inlining_decision.ml`, `terms/inlining_state.ml`, `terms/inlining_arguments.ml` | One traversal in two halves, run once per round and repeated to a fixpoint. Downwards: substitute a constant or alias, fold arithmetic on constants, choose one arm when the scrutinee is known, then remove a `let` with no use and a `let_cont` nobody jumps to (the real `Zero` free-occurrence case). Upwards: rebuild each body, inline a small known function, inline a continuation with one `apply_cont` use (`Linearly_used_and_inlinable`), keep a recursive call, keep a call to code outside the program, record constant arguments as a specialisation, apply the depth limit (`Inlining_state.is_depth_exceeded`, `depth >= max_inlining_depth`) and a size limit, and drop continuation parameters the handler never reads. A switch whose arms all disappear keeps its default, and a chosen arm is simplified as the `apply_cont` that replaces the switch | The type lattice and all type-based reasoning, `Flow.Analysis`, speculative inlining with `Cost_metrics.evaluate` and `Inlining_arguments.threshold`, `max_rec_depth`, `depth_scaling_factor`, unboxing, lifting, CSE, loopification, join-point inference, `Continuation_extra_params_and_args` and the apply_cont rewrite machinery, string switches, trap actions, `Invalid`, and the bodies of `Simplify_let_expr`. Inlining uses a fixed size (`INLINE_MAX`) and depth (`MAX_DEPTH`) instead of the cost model |
| `stage_run` | the Flambda2 back end (`to_cmm` and the native compiler) | `to_cmm` (not read) | Nothing of the real back end. The interpreter is this entry's own machine: a continuation value is a handler with its captured environment, `apply` makes a frame, `apply_cont` jumps, a switch picks an arm, and the two print builtins write to stdout | The Cmm back end and everything after it. The interpreter is there to show that the simplified term runs to the expected output |

## Deliberate deviations

- No parser and no type checker. The program is written with builders, and the types on variables are only printed, never compared or refined.
- Five of the six expression forms. `Invalid` is not represented, since a program with it has no useful output.
- A `Switch` always has a default arm, and `switch_arm.mli`'s optional default and exhaustiveness flag are not modelled. The `branch` and `continuation` examples both take the default at run time.
- Continuations are always variables. There are no continuation values passed as arguments, so the analysis only sees a continuation in the continuation position of an `apply` or `apply_cont`, and no trap actions exist.
- Inlining decisions use two fixed numbers, a body size of `INLINE_MAX` (6 terms) and a nesting depth of `MAX_DEPTH` (2), where the real compiler uses `Cost_metrics.evaluate`, `Inlining_arguments.threshold`, `max_inlining_depth`, `max_rec_depth` and the `depth_scaling_factor` of 10. There is no recursive-call unrolling and no benefit estimate.
- Specialisation here means only that the call had constant arguments, which is logged before the body is inlined. The real compiler re-simplifies the body with the more precise types those constants give it.
- Unused continuation parameters are dropped while pass 2 rebuilds a `let_cont`, from the list of parameters that the handler does not read. The real compiler does this through `Continuation_extra_params_and_args` and rewrites the corresponding `apply_cont`s, which this entry approximates.
- The real compiler drops a `let_cont` whose body is exactly `apply_cont cont ()` and keeps the handler. This entry only reaches a similar result when the continuation is linear and is inlined.
- The round loop stops after `MAX_ROUNDS` (12). Every example reaches its fixpoint in at most 5 rounds; the cap only stops a buggy run.
- The dump syntax (`fun f (x : int) {k : cont}:`, `let x : int = a + b`, `switch x {`, `apply @f (...) k`) is this entry's own notation. It follows the real printer in spirit, not in letter.

## Comparison with the real tool

No OCaml compiler was built or run, so no output of Flambda2 was compared. Each stage was compared with the read source: the downward and upward halves against `simplify_expr.ml` and the per-form files, the round driver against `Simplify.run ~round`, the continuation rules against `simplify_let_cont_expr.ml` and `continuation_in_env.ml`, and the inlining decision against `call_site_inlining_decision.ml` and `inlining_state.ml`. The behaviours visible in the dumps, such as `fact` staying at the recursive call while `k_base` and `k_rec` are inlined, and `k_join` keeping its two uses while losing an unread parameter, follow from that reading and not from a real dump. The parts listed as not read were not checked.

## Regenerating expected.txt

The oracle is real Lua 5.4: each `program.lua` is the same program as the hand-written Flambda term and prints the same result. It checks the printed output only; the stage dumps under `dumps/` are checked by `scripts/check-entry.sh`. Never edit an `expected.txt` by hand.

```
for d in distilled/flambda2/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-28 | The agent that wrote the entry (self review, no independent reviewer) | The source files listed above, the two Flambda2 blog posts, and the Lua output of the examples | The stages were compared with the read code of `simplify.ml`, `simplify_expr.ml`, `simplify_let_cont_expr.ml`, `simplify_switch_expr.ml`, `simplify_apply_cont_expr.ml` and the inlining decision files. The dumps were read against that code (the linear continuation is inlined at its one use and then dropped, the recursive call is kept, the depth and size limits stop a call, and an unread continuation parameter is dropped). The type lattice, the parser, `from_lambda`, `to_cmm`, `Flow.Analysis` and the rest of `simplify/*.ml` were not read and were not checked, and no real Flambda2 output was available. An independent review is still open |

## Determinism across compilers

The dumps must be byte-identical whether `main.c` is built with gcc or clang. The order in which C evaluates function arguments, declaration initializers and sibling operands is unspecified, and a dump depends on the order in which terms are built and variables are allocated. Every builder call and every state change is therefore its own statement: two of them never sit in one argument list, one declaration list, one initializer list, or as sibling operands of one operator. Reordering those statements changes the dumps, so keep the shape as it is.