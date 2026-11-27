# Fidelity: egglog

Real design being mimicked: egglog, the engine that unifies Datalog and equality saturation, with functions that carry merge expressions, rules that rewrite by unioning e-classes, a `run-schedule` and cost-based extraction.

Reference material used:

- Source: [egraphs-good/egglog](https://github.com/egraphs-good/egglog) at `6c3a0c910247f616e6d17b2c3923a757948a7841` (a scratch clone of the default branch). Files read: `src/lib.rs` (`run_schedule`, `run_rules`, `step_rules` and the step that applies rule actions), `src/scheduler.rs` (`step_rules_with_scheduler`, the query-then-apply split, and the scheduler trait around it), `src/extract.rs` (`extract_best`, `extract_best_with_cost_model` and `extraction_head_cost`), `src/ast/desugar.rs` (the desugaring of datatypes, `rewrite`, `birewrite` and rules), `src/ast/parse.rs` (the parsing of `run-schedule` and `saturate`), `egglog-bridge/src/lib.rs` (`run_rules`, `run_rules_inner` and `rebuild`), and `tests/calc.egg` as a small program in the surface language.
- Paper: [Better Together: Unifying Datalog and Equality Saturation](https://arxiv.org/abs/2304.04332), PLDI 2023, arXiv version 4. Sections 1 to 3 were read in full, and sections 4.2, 4.3 and 5.1 were skimmed.
- Not read: `src/command_macro.rs` (the Rust macro layer), the primitive implementations under `src/sort/`, `src/termdag.rs`, the `src/proofs/` modules, the `core-relations` engine internals, and the `www/` and `wasm-example/` front ends. No source of the Python bindings was read.
- Not built or run: the workspace is large and was not compiled on this machine, so there is no output diff and no `reference/` directory. The comparison below is a reading of the source and the paper.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_program` | The parsed and desugared program: commands become rules, schedules and actions | `src/ast/parse.rs`, `src/ast/desugar.rs`, and the command loop in `src/lib.rs` | The printed shape of the program: a datatype with one constructor per table, a function with a `:merge` expression, a cost per constructor, rules whose body is a list of `(= var term)` facts and whose action is a `union` or a `set` on the function, a `run-schedule` with `run` or `saturate`, the expression to extract, and the input lines this entry adds for `stage_run` | The whole front end: the parser, the macro layer, name resolution and type checking, generic datatypes, all sorts except `i64` and `String`, `let`, `delete`, `subsume` and `panic`, rulesets, and every command except the ones printed. The program is built in C instead of being parsed |
| `stage_compile` | Preparing the rules for one run of a schedule, and compiling each rule body to a query plan in the backend | `src/lib.rs` (`run_schedule` and `run_rules`), `egglog-bridge/src/lib.rs` (`run_rules` and `run_rules_inner`), `src/scheduler.rs` (`step_rules_with_scheduler`) | Flattening a body into atoms over the constructor tables and the value table, an output variable per atom, a join order chosen greedily by the number of unbound e-class arguments, a `probe` or `scan` label per atom, a delta variant per body atom, and the initial e-graph built by evaluating the extract expression | Indexes, the real query planner and its cost model, query compilation to core-relations, rule modes, the scheduler's match filtering and choice of how many matches to apply, type info, and the two-phase query-then-apply split. The initial database comes only from the extract term, not from actions in the program |
| `stage_saturate` | `run_schedule` with `Run` and `Saturate`, `run_rules`, `step_rules`, and the backend's `rebuild` | `src/lib.rs` (`run_schedule`, `run_rules`, `step_rules`), `egglog-bridge/src/lib.rs` (`run_rules_inner` and `rebuild`), with the semi-naive rules of the paper | Rounds, one delta atom per run of a rule, `set` on the function, `union` with union-find, joining the values of two classes that become one, congruence rebuild by re-keying rows and merging the rows that become equal, and stopping at a fixpoint or after one `run` | Timestamped relations as the backend stores them, `subsume`, ruleset management, `seq` and `repeat`, the scheduler layer and match filtering, proofs and explanations, containers, primitives, parallel rebuild, and the caches the real engine keeps. Rows are plain arrays, matches are capped, and there is no index |
| `stage_extract` | `EGraph::extract_best` and the cost search of `Extractor` | `src/extract.rs` (`extract_best`, `extract_best_with_cost_model`, `extraction_head_cost`, and the Bellman-Ford cost search those call) | A cost per constructor, a memoized cheapest cost per e-class, the constructor and row that won, and a refusal to choose a child that would recurse into the class being extracted | The Bellman-Ford relaxation over the hypergraph and its topological ranks, the term DAG and its sharing, cost expressions and alternative cost models, `extract_variants`, extraction of containers, functions and primitives, and extraction driven by the output sort. Costs are integers and each class keeps one term |
| `stage_run` | No stage in egglog: the caller receives the extracted term | Not in the real source | Nothing of egglog. The term is evaluated over the example's input table and printed, so the result can be compared with the Lua program | All of it. The real tool stops at a term in a term DAG and leaves running it to the caller, which this entry does not have. It evaluates `Num`, `Var`, `Add`, `Sub` and `Mul` itself, and prints a `Str` root instead of evaluating it |

## Deliberate deviations

- The program is built by hand by one builder per example, not parsed. The builders write what a front end would leave: a term of `Num`, `Str`, `Var`, `Add`, `Sub` and `Mul` nodes, a set of rules, a schedule and the cost model. The datatype is fixed and the only sorts are `i64` and `String`.
- There are no user datatypes or generics, no containers, and no primitives in rule heads beyond `+`, `-` and `*`. A rule has one action. The entry knows only the `run` and `saturate` schedule combinators, not `seq` or `repeat`.
- Rules run one after another inside a round and their actions are visible to the rules that follow them. The real backend runs the round's queries first and applies the chosen matches afterwards. The effects are monotone, so saturation reaches the same fixpoint, but this entry folds one round earlier and `(run)` does more work than a single real `run` would. The `arithmetic` dump shows the effect: `fold-add` reads the values that `num-val` set in the same round.
- Semi-naive iteration uses a round stamp on every row and a value timestamp, and runs a rule once with each body atom as the delta atom. The real engine keeps separate timestamped relations and its scheduler decides which matches to apply. Here the unrestricted atoms also see rows added earlier in the same round, and the actions are idempotent, so duplicates appear as extra lines in the dump but add no facts.
- The join planner is greedy: it takes the atom with the fewest unbound e-class arguments. `probe` is printed only for a value lookup whose class is already bound, while `scan` is every iteration over a constructor table, even when all its arguments are bound. The real backend has indexed lookups for any table and a cost-based planner.
- The analysis `val` is a partial function. A class may have no value, a `set` writes one, and a union fills the survivor's missing value from the absorbed class. The printed merge is `min`, but the examples never let two different constants meet, so the merge never has to choose.
- Extraction is a recursive depth-first search with a stack: it skips a choice whose child is on the stack, and treats a class with no acyclic representative as infinitely expensive. The real extractor runs a Bellman-Ford relaxation over a hypergraph and gives each improving update a topological rank, then accepts a parent edge only when the parent's rank is above every child's, which also refuses cycles when a term and its subterm have equal cost. Both avoid cycles, by different means. This entry also has no term DAG, no variants and no cost expressions.
- `stage_run` is this entry's own stand-in for a caller that runs the extracted term. It has no counterpart in egglog, and a `Str` root is printed rather than evaluated.
- The `(input ...)` lines that `stage_program` prints are this entry's notation for the values that `stage_run` substitutes for `Var` nodes. egglog has no such command; a caller of the real library would supply those values.
- The `Expr` datatype has no control flow and no function application, so the conventional `branch`, `loop` and `call` examples are encoded as the arithmetic term that each Lua program computes: the taken arm's value for `branch`, a chain of additions for `loop` and a chain of multiplications for `call`. The entry is about rewriting that term, not about lowering the Lua control flow.
- The two extra examples are this entry's, not the repo's conventional five. `assoc` makes the e-graph rotate a tree and merge a class into itself, so the cycle refusal in extraction is visible. `fold` makes the analysis feed a rewrite, lets the zero rule drop an added zero, and lets the cost model choose between the folded term and the distributed one. The five conventional examples are copied from `distilled/clang/examples/` unchanged.

## Comparison with the real tool

None run. The egglog workspace is a large Rust build and was not compiled here, so there is no output to diff.

- Command: none run.

The design was compared by reading `src/lib.rs`, `src/extract.rs`, `src/ast/desugar.rs` and `egglog-bridge/src/lib.rs`. The parts that match are the shape of a rule (`(= var (Ctor args ...))` facts plus a union or set action), the union-find with a congruence rebuild after each round, the merge of function values when classes become equal, the semi-naive round structure, and the cost search over e-classes. The differences are the ones listed above, in particular the immediate application of actions within a round, the absence of indexes and the scheduler, and extraction that uses plain integer costs.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/egglog/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-28 | The agent that wrote the entry (self review, no independent reviewer) | The source files listed above, the paper sections 1 to 3, and the committed dumps of all seven examples | The five stages, the rule syntax, the merge, the semi-naive rounds, the rebuild and the cost search were checked against the read source. The immediate application of actions within a round was noted as a deviation and not traced through the real scheduler. The parts listed as not read were not checked. An independent review is still open |

## Determinism

The dumps are generated by the program itself and are committed, so they must be byte-identical under gcc and clang. Every side-effecting call is on its own statement: two calls never share an argument list, a declaration, an initializer list or a pair of sibling operands, so no dump line depends on the evaluation order of function arguments. `scripts/check-entry.sh` is run with both compilers, and the two runs produce the same `dumps/*/stages.txt`.
