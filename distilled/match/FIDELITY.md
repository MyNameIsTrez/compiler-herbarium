# Fidelity: match

Real design being mimicked: compiling pattern matching to a decision tree, as described by Luc Maranget in "Compiling pattern matching to good decision trees" (ML'08) and as implemented by the match compiler of OCaml, `lambda/matching.ml`.

Reference material used:

- Paper: Luc Maranget, "Compiling pattern matching to good decision trees", ACM SIGPLAN Workshop on ML, 2008. Read: sections 1 to 8, that is the source and target languages, the semantics of matching, matrix decomposition and specialization, the compilation scheme, the CC algorithm, necessity and the heuristics. Not read: section 9, the performance estimates.
- Source: [ocaml/ocaml](https://github.com/ocaml/ocaml) at commit `271e343e9771acbd188eb1f811bb5d3011e8c145`. Files read in part:
  - `lambda/matching.ml` (4491 lines): the comment at the top on the two-column split, `Context` (`select_columns`, `pop_column` and the column machinery), `Default_environment`, `Jumps` (`make_jump`, `make_exit`, `Lstaticraise`/`Lstaticcatch` numbering), `split_or` and the `Half_simple` clause type, `divide`, `divide_line`, `divide_constant`, `divide_constructor`, `divide_variant`, `divide_var`, `combine_constructor`, `compile_test`, the `Unused` exception and `compile_match`.
  - `lambda/matching.mli` (74 lines), `lambda/lambda.mli` (561 lines): the entry points, and the target constructors `Lswitch`, `Lstaticraise`, `Lstaticcatch`, `lambda_switch`.
  - `typing/parmatch.ml` (2398 lines): `satisfiable`, `exhaust`, the usefulness row type and `simplify_first_usefulness_col`, `every_satisfiables`, and `check_unused`.
  - `typing/parmatch.mli` and the heads of `typing/patterns.ml` and `typing/patterns.mli`.
- Not read: the bodies of `typing/patterns.ml`, `typing/parmatch.ml` outside the sections above, `lambda/simplif.ml`, `lambda/switch.ml`, `lambda/translcore.ml`, `lambda/translprim.ml`, `lambda/printlambda.ml`, and the GADT, lazy, array, record and string parts of `matching.ml` (`divide_lazy`, `divide_array`, `divide_record`, `combine_variant` with GADT equations, the string switch). Those are the parts this entry leaves out.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_patterns` | The pattern matrix before compilation, plus the unused-clause check | The top comment and `split_or` in `lambda/matching.ml`, `check_unused`, `every_satisfiables` and `satisfiable` in `typing/parmatch.ml` | A matrix of typed columns with occurrences, or-patterns expanded into one row per branch (the product over columns), and every expanded row tested for usefulness against the earlier unguarded rows; a redundant row is printed and dropped, and the clause keeps its original index | No parser, no type checker, no `Typedtree`. Or-patterns are fully expanded here, where `matching.ml` carries them as `Half_simple` clauses through `split_or` and expands them lazily. The usefulness check is Maranget's `U(P, q)` written for the leading column only, not `Parimatch`'s `every_satisfiables` over a `qs` structure with active and inactive parts, so a partially used or-pattern is either useful or dropped as a whole. No exhaustiveness warning machinery, no counter-examples |
| `stage_matrix` | `compile_match` and the `divide` family | `compile_match`, `compile_test`, `divide`, `divide_line`, `divide_constant`, `divide_constructor`, `divide_variant`, `divide_var`, `combine_constructor`, and `Context`/`Default_environment` in `lambda/matching.ml`; section 4 and 8 of the paper | Choosing a column by a heuristic, specializing every constructor or literal head of it (arguments replace the column in place, wildcard rows get fresh wildcards), the default matrix from the wildcard rows, a default branch whenever the signature is incomplete, integer columns treated as never complete, and a recursive build into switch, bind, guard, arm and failure nodes | No left-to-right precompilation of default environments: the column is chosen by the paper's heuristic (fewest heads, then fewest wildcards, then leftmost), which is not what `matching.ml` does today. No `divide_lazy`, `divide_array`, `divide_record`, no GADT equations, no string switches. The tree is a value of this entry's own `Tree` type rather than a `lambda` term |
| `stage_tree` | The decision tree as `lambda` | `Lswitch` and `lambda_switch` in `lambda/lambda.mli`, `printlambda.ml` (not read) | Printing each switch with its occurrence and its cases, with bindings and guards above the arms, and a second build with the leftmost column to show what the heuristic buys | `lambda` also has `Lstaticraise`/`Lstaticcatch` join points and `Lstringswitch`. This tree has no sharing (the paper's CC algorithm is not implemented) and no jump-table or range lowering, which is `lambda/switch.ml` (not read) |
| `stage_run` | The compiled code, run | Not in the real source, which stops at `lambda` | Walking the tree on the subject value: a switch picks the case whose key equals the value's constructor or literal, binds record the occurrence's value, a guard is evaluated on the bound integer, and the action of the reached arm is printed | None of OCaml's back end. The arm is a string, not a lambda. A failed guard continues with the next row of the same leaf matrix, where OCaml raises `Unused` and jumps to a `Lstaticcatch` join point |

## Deliberate deviations

- The column heuristic is the paper's `b` (smallest branching factor, counting the default child), then `d` (fewest wildcard patterns), then the leftmost column. `matching.ml` does not choose a column: it splits on the first column and precompiles the default environments, which the comment at the top of the file explains as a way to preserve the order of side effects in guards. This entry keeps the paper's tree shape instead, and the README and `stage_tree`'s second build make the difference visible.
- There are no `Lstaticraise` exit numbers. A guard's failure branch is the compilation of the remaining rows of the same leaf matrix, so `branch` and `loop` show the guarded clause's bindings and guard repeated under each switch of the enclosing match. OCaml threads one exit per leaf and jumps to it.
- An example has at most two scrutinees, so at most two columns of patterns; the fixed limits are `MAX_COLS`, `MAX_ROWS`, `MAX_CASES` and `MAX_BINDS`.
- Patterns are fully expanded before compilation, so an or-pattern inside a constructor becomes several rows. Guard failures after an expanded row therefore restart from the remaining rows rather than from the remaining branches of the or-pattern.
- Switches navigate occurrences directly (`v.0.1`) instead of swapping the chosen column into the first position. The paper says occurrences are informative only; this entry keeps the paths so that the dumps and the tree can name the value a switch tests.
- The types are five small algebraic types with no type parameters. `int` is a type with infinitely many literals and no constructors, so its signature is never complete and the default matrix is always compiled, which is where the paper's `Complete(P)` test for constructors differs from the test for integers.

## Comparison with the real compiler

No comparison was run against the real OCaml compiler. `ocamlopt -dlambda` would print the tree that `matching.ml` builds, but OCaml is not installed on the machine this entry was written on, and the tree would differ anyway because of the two deliberate deviations above: the column choice and the lack of static exits. What was compared instead is the algorithm itself, read at the pinned commit: the specialization of a column and its arguments, the default matrix and its condition, the `Unused` exception at a guarded leaf, and `check_unused` in `typing/parmatch.ml`, which drops the second clause of `orpat`.

The dumps of `hello`, `arithmetic`, `branch`, `call` and `loop` are the same matrix decomposition that `matching.ml` would produce for those clauses if it chose the same column. The dumps of `columns` and `orpat` are the two additions that the five shared examples do not exercise: a second column, which makes the heuristic pick a column that is not the first, and an or-pattern whose redundant clause the usefulness check drops.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, written as an ordinary if-chain that matches the same values and clauses. Two of them print nothing: `nomatch` has no `else`, so a value that reaches no clause produces no output. From the repository root:

```
for d in distilled/match/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-28 | The agent that wrote the entry (self review, no independent reviewer) | The paper, the source files listed above at the pinned commit, and the dumps in `dumps/` | The matrix decomposition, the default-matrix condition, the usefulness check and the guarded leaf were each read against the real code and re-derived on the dumps. The tree of every example was checked by hand against its clauses, and every `lua5.4 program.lua` was diffed against its `expected.txt`. No run of the real `ocamlopt -dlambda` was made, and the parts listed as not read were not checked. An independent review is still open |

## Determinism

The dumps are byte-identical between gcc and clang. Nothing in a dump depends on allocation order, pointer values or the order of evaluation: every array is filled in source order, and no two side-effecting calls ever share an argument list, a declaration list, an initializer list or the operands of one operator. All objects live in one static arena, which also keeps the sanitizers from reporting leaks.
