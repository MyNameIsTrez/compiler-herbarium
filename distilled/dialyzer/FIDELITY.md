# Fidelity: dialyzer

Real design being mimicked: Dialyzer, the success-typing analysis of Erlang/OTP. The part shown is the inference of a function's success typing from the call graph: the SCC ordering, the constraint generation for a clause, the fixpoint over a recursive SCC, and the check of a call site against the callee's inferred domain.

Reference material used:

- Source: the `erlang/otp` tree at `85cc870c5852e9d0ca2da1e951fe04c49873aa1d`. Files read: `lib/dialyzer/src/dialyzer_succ_typings.erl` in full (`analyze_callgraph`, `find_succ_types_for_scc`, `reached_fixpoint_strict` and its `?TYPE_LIMIT` of 4, the outer refine loop over modules in `get_refined_success_typings` and `refine_one_module`), `lib/dialyzer/src/dialyzer_callgraph.erl` (`finalize`, `module_postorder_from_funs`), `lib/dialyzer/src/dialyzer_typesig.erl` (`analyze_scc`, `traverse` for `apply`, `case`, `let` and `fun`, `handle_call`, `handle_clauses`, `solve`, `solve_scc`, `v2_solve_self_recursive`, `solve_one_c` with `t_inf` and `sub`/`eq`, `enter_type`, `state__add_prop_constrs`), and the call-site comparison of `lib/dialyzer/src/dialyzer_dataflow.erl` (`handle_apply_or_call` and its `NewArgsSig = t_inf_lists(SigArgs, ArgTypes)`). `lib/dialyzer/src/dialyzer_typegraph.erl` was skimmed: it tracks the type definitions that contracts and callbacks depend on, not the module call graph, and this entry needs none of it.
- Not read: the core of the type lattice in `erl_types.erl` (beyond the names of the constructors used here), the PLT build and lookup in `dialyzer_plt.erl`, the warning phrasing in `dialyzer_analysis_callgraph.erl`, and every other pass of the full Dialyzer pipeline. No paper or documentation was read.
- The real tool was not built or run. The comparison below is against the source as read, not against output.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_core` | The Core Erlang forms Dialyzer is given | `dialyzer_typesig.erl` (the shapes matched by `traverse`) | Functions with clauses, variable patterns, atoms, integers, `nil`, `cons`, `case`, `let` and calls | The parser and the real Core Erlang syntax. The functions are built by hand. No modules, imports, funs, binaries, tuples, maps or records |
| `stage_callgraph` | `analyze_callgraph` and `finalize` | `dialyzer_succ_typings.erl` (`analyze_callgraph`), `dialyzer_callgraph.erl` (`finalize`) | The call graph of the module, closed transitively, and the SCCs emitted callees first so that a function is typed only after everything it calls | The module dependency graph is a single node here, so the module-level postorder (`module_postorder_from_funs`) and the dataflow refine pass over modules (`refine_one_module`) are gone. The SCCs come from a transitive closure rather than from a graph algorithm, since a module has at most 16 functions |
| `stage_constraints` | `traverse` and `state__add_prop_constrs` | `dialyzer_typesig.erl` (`traverse`, `handle_call`, `handle_clauses`, `enter_type`, `state__add_prop_constrs`) | The walk over a clause that binds the parameters, follows calls, and records what the body demands of each parameter: integer operands from arithmetic and comparison, the argument type met with the callee's domain at a call, and the narrowing a `case` performs on the scrutinized parameter | No constraint solver and no constraint store. The real pass builds `t_constr` tuples and discharges them with `sub`/`eq` over an infinite lattice; here a constraint is applied on the spot and printed. At most two arguments per function (Dialyzer's `enter_type` keeps a type per argument position), and no type-size limit, since the lattice is already finite |
| `stage_solve` | `find_succ_types_for_scc`, `solve_scc` and `v2_solve_self_recursive` | `dialyzer_succ_typings.erl` (`find_succ_types_for_scc`, `reached_fixpoint_strict`), `dialyzer_typesig.erl` (`solve`, `solve_scc`, `v2_solve_self_recursive`, `solve_one_c`) | A non-recursive function is typed in one round; a recursive SCC is solved by rounds where each parameter domain and the range is the union over the clauses, and a round that changes nothing ends the SCC | `?TYPE_LIMIT` widening is gone: the type lattice is finite and tiny (four constructors), so the rounds terminate without it. Dialyzer solves all clauses of a function together per round; here one more clause is added per round, which shows the widening one step at a time. No `t_inf`/`sub` normalisation, no range refinement, no path-based refinement between call sites |
| `stage_warn` | `handle_apply_or_call` | `dialyzer_dataflow.erl` (`handle_apply_or_call`) | For each call argument, the meet of the argument's type with the callee's inferred domain, and a warning when the meet is `none()` | The real pass builds the refined success typing of the call and reports it through the analysis framework. There is no dataflow over the program, so the argument types come from the clause-level walk; there are no opaque or union limits, no callbacks, no `-Wno_*` options, and no per-line warning records (warnings here are just lines in the stage dump) |
| `stage_run` | Nothing in Dialyzer | Not in the real source | The interpreter is this entry's own: it runs the Core-like term so stdout is the output of the example's Lua twin, which the repo requires of every entry | All of it. Dialyzer is an analysis and produces no program |

## Deliberate deviations

- The type lattice is four constructors and nothing else: `nil()`, `cons()`, `integer()`, `atom()`, plus `none()` and `any()`. Erlang's lattice has thousands of elements. This keeps the solver honest (a real least fixpoint over a real lattice, with union and intersection) while staying small enough to print every round.
- One clause is added to the SCC's answer per round instead of all clauses being solved at once, and a `case` walks one more of its clauses per round for the same reason. This is the only way to show a widening in the dump at this size: `count/1`'s parameter grows `none()`, `nil()`, `nil()|cons()`. It is a deviation from `solve_scc`, which solves each clause per round against the previous round's answer. Every SCC also spends one confirming round after its type stops changing, so a non-recursive function reports its fixpoint in round 2.
- The condensation writes an SCC's rank to its representative function only, so the other members of a multi-function SCC keep rank 0; every SCC in the examples holds a single function, but a mutual-recursion SCC that also calls another SCC would be split, with its non-representative functions solved in the callee's SCC.
- A `case` on a parameter narrows the parameter's domain to the union of its clause patterns, and no further: the `nil` clause's scrutinee is narrowed to `nil()` inside the body but does not narrow the parameter. Real Dialyzer refines per path.
- The builtin `print/1` is treated as an external function with domain `any()` and range `atom()`, and has no definition. An atom is printed bare (with its name) rather than inside quotes, so `"Hello, world!"` prints as Lua does.
- The example terms are built by hand, not parsed.
- The interpreter is an addition, not part of the analysed design.
- Every stage writes to stderr and only the interpreter writes to stdout, so the dumps can be redirected without mixing them into the program's output.
- Sibling calls in one argument list are avoided everywhere (`DUMP` is one call per output fragment, and side-effecting calls are never two siblings in an initializer list or an operand list), because gcc and clang may evaluate those in different orders. With that rule the gcc and clang builds produce byte-identical `dumps/`, which `scripts/check-entry.sh` checks for both compilers.

## Comparison with Dialyzer

- The order is the same: call graph, SCCs callees first, per-SCC fixpoint, then a separate walk that intersects call arguments with the inferred domains.
- The shape of the answer is the same: `fun(Domain...) -> Range`, where the domain is what the clauses and the body jointly demand and the range is the union over the clauses. `widen` ends at `len/1 :: fun(nil()|cons()) -> integer()`, which is the Dialyzer success typing for `length/1` restricted to this lattice.
- The warning is the same predicate: an empty `t_inf_lists` for a call. `disjoint` reports `f/1` with an `atom()` where its domain is `integer()`.
- It differs in everything that makes real Dialyzer slow and large: no widening limit, no constraint store, no dataflow refinement, no PLT, no opaque types, no types larger than four constructors, and no per-call-site refinement of the caller's parameter from a particular call.

## Comparison with julia

Both entries are abstract interpretation to a fixpoint over a type lattice, and both are analyses rather than compilers, so the comparison is close and worth stating.

- Julia's entry specialises a *method once per argument type tuple*, and its lattice is a set of concrete types with unions, constants and conditional refinements. This entry has no specialisation: a function has one success typing, and its lattice is four constructors.
- Julia's fixpoint is over the blocks of a CFG, with types associated with SSA values at program points. This entry's fixpoint is over the functions of an SCC, with types associated with whole parameters and the return value; there is no CFG and no per-point state.
- Julia invalidates and re-analyzes when a new method definition bumps the world age. This entry's module is closed and static.
- The constraint direction differs: Julia computes the type of each value bottom up through the CFG, while this entry collects requirements on parameters (what the body demands) and unions them until they stop changing, which is Dialyzer's "the domain is what the function can be given and still succeed".

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/dialyzer/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-29 | The agent that wrote the entry (self review, no independent reviewer) | The source files listed above, and the committed `dumps/` of the seven examples | The stages were compared with the read code of `dialyzer_succ_typings.erl` and `dialyzer_typesig.erl`, and the warning predicate with `handle_apply_or_call`. The real Dialyzer was not built or run, so no output was compared. The lattice details in `erl_types.erl` were not read, so the constructor names and their relation are taken from the call sites only. The parts listed as not read were not checked. An independent review is still open |
| 2026-11-29 | An independent review (subagent, different session from the author) | `dialyzer_succ_typings.erl`, `dialyzer_callgraph.erl`, `dialyzer_typesig.erl`, `dialyzer_dataflow.erl`, `dialyzer_typegraph.erl` and the other dialyzer sources at `85cc870c`, and the dumps of `branch`, `call`, `loop`, `widen` and `disjoint` | The stage mapping, the read and not-read lists and the deviations hold after four corrections: `finalize` lives in `dialyzer_callgraph.erl`, not in the file that calls it; `finalize` has no pessimistic/optimistic split, and the parts dropped with the module graph are `module_postorder_from_funs` and the `refine_one_module` dataflow pass; `dialyzer_typegraph.erl` tracks type-definition dependencies, not the call graph; and no optimistic-mode code path exists at this commit. Two deviations were added: each SCC spends one confirming round, and the condensation leaves the non-representative members of a multi-function SCC at rank 0, so a mutual-recursion SCC that also calls another SCC would be split; no example has a multi-function SCC, so the dumps do not show it. The dumps match the claims, and `check-entry.sh`, `check-fidelity.sh` and `check-sorted.sh` pass |
