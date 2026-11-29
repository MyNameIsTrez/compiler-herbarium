# Fidelity: souffle

Real design being mimicked: Soufflé, the Datalog compiler that lowers a program to a Relational Algebra Machine (RAM), selects indexes, and evaluates the result semi-naively.

Reference material used:

- Source: [souffle-lang/souffle](https://github.com/souffle-lang/souffle) at `2adf8c07210fe54f235e6e2d343c49b9d131463d`. Files read: `src/ast2ram/seminaive/ClauseTranslator.cpp` (the lowering of a rule, `addConstantConstraints`, the delta variants), `src/ast2ram/seminaive/UnitTranslator.cpp` (the loop that drives a recursive SCC), `src/ast2ram/utility/Utils.cpp` (the delta and new relation names and the choice of which relation an atom reads in each delta version), `src/ram/analysis/Index.cpp` (`SearchSignature`, `precedes`, `getDelta`, the maximum matching and chain extraction, and the collection of searches from relations, existence checks and swaps), `src/ram/transform/MakeIndex.cpp` (`rewriteScan`, `getLowerUpperExpression` and the treatment of equality and inequality bounds), `src/ram/transform/HoistConditions.cpp`, `src/MainDriver.cpp` (the order of the RAM transforms) and `src/interpreter/Engine.cpp` (the scan and insert operations and the semi-naive loop).
- Paper: [Soufflé: On Synthesis of Program Analyzers](https://souffle-lang.github.io/pdf/cav16.pdf), CAV 2016. The introduction and the architecture sections were read, and the sections on indexes and data structures were skimmed.
- Not read: `src/parser/`, `src/ast/transform/` except the confirmation that `SemiNaive.cpp` does not exist at this commit, the type checker and type analysis, the level analysis in `src/ram/analysis/Level.cpp` (the entry's level is its own loop depth), the RAM transforms that this entry omits (`IfConversion`, `IfExistsConversion`, `CollapseFilters`, `TupleId`, `ExpandFilter`, `EliminateDuplicates`, `ReorderConditions` and the rest of `ramTransformerSequence`), the B-tree, trie and equivalence data structures, the synthesized C++ back end, the profile and provenance machinery, and the parallel driver.
- Not built or run: Soufflé is a large CMake and C++ build and was not compiled on this machine, so there is no output diff. The comparison below is a reading of the source and the paper.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_datalog` | The parsed and type-checked Datalog program (AST) | `src/parser/`, the AST transforms and the type analysis; the printed form corresponds to the AST that the translator reads | Relations with arity, facts, rules with positive and negated body atoms, constraints over `+`, `-`, `*`, and an output relation | The parser, name resolution, types and every AST transform. There are no aggregates, functors, records, ADTs, components, `input`/`output` directives or pragmas. The program is built by hand in C. See below |
| `stage_ram` | Lowering to RAM: `ast2ram::seminaive::ClauseTranslator` and `UnitTranslator`, with the relation-name utility that picks which relation an atom reads in a delta version | `src/ast2ram/seminaive/ClauseTranslator.cpp`, `src/ast2ram/seminaive/UnitTranslator.cpp`, `src/ast2ram/utility/Utils.cpp` | A body atom as a `FOR` loop, repeated and constant arguments as equality filters, the rule's constraints as filters, head arguments as tuple expressions, the projection folded into `INSERT`, one delta version per recursive body atom with the `NOT EXISTS` head and later-delta checks, and the prime, `LOOP`, `EXIT`, merge, `SWAP` and `CLEAR` shape of a recursive SCC | Provenance and subproof, aggregates, `CHOICE`, `BREAK`, `GUARD`, `PARALLEL`, profile and counters, the full condition normalisation of the lowering, and the AST-to-RAM context that resolves names and types. Conditions are placed under the deepest loop that reads them, which folds `HoistConditions` into the lowering. See below |
| `stage_index` | `ram::analysis::IndexAnalysis` and `ram::transform::MakeIndex` | `src/ram/analysis/Index.cpp` (`SearchSignature`, `precedes`, `MinIndexSelectionStrategy`, the search collection, the omission of empty searches and the swap index sharing), `src/ram/transform/MakeIndex.cpp`, `src/ram/transform/HoistConditions.cpp` | Equality-bound search signatures per scan, a full search per `NOT EXISTS`, the `precedes` partial order, a chain cover that becomes one index per chain with the columns in chain order, and the rewrite of a scan with a bound prefix to an index scan that removes the equalities providing the bounds | The maximum matching and the Hopcroft-Karp solve (this entry uses a greedy chain cover), range and inequality bounds from `getLowerUpperExpression`, the full search that the real analysis adds for every relation, the index sharing across `SWAP`, the `IndexOperation`, `ExistenceCheck` and `EstimateJoinSize` nodes, and the parallel index build. There is no B-tree, trie or equivalence relation behind an index |
| `stage_run` | `interpreter::Engine` and the semi-naive driver | `src/interpreter/Engine.cpp`, `src/interpreter/Engine.h`, with the loop statements of `UnitTranslator` | Scanning a relation, testing the equalities of an index scan while scanning, evaluating `IF`, inserting with duplicate elimination, the loop that stops when every new relation is empty, and the count of rows per round | The B-tree, trie and equivalence data structures, the parallel and profile engines, the symbol table with its two-level encoding, the dynamic and static schedules, and the RAM node visitors that the real engine uses. Relations are arrays of rows and an index is only a column list. See below |

## Deliberate deviations

- The examples are built by hand in C, not parsed, as the repository requires. `stage_datalog` prints the program from the same builders, so the printed Datalog text is a view of the structure and not a reparse of it.
- The expression language is `+`, `-` and `*` over variables and numeric or symbol constants. It is enough for the five conventional examples and for selecting columns and building values in the graph examples, but there are no functors, records, ADTs or aggregates.
- An SCC is a group of relations found by transitive closure over the dependency graph, with a negated body atom counted as an edge. A component that depends on itself through any edge is recursive and is evaluated semi-naively. The real compiler has a stratification check and a more involved SCC graph; this entry assumes every example is stratified and does not check it.
- The SCC ordering is a depth-first post-order of the component dependency graph, starting from the lowest-numbered component, so a component is listed after the components it depends on. The real order comes from `TopologicallySortedSCCGraphAnalysis`. For the examples the orders agree, but no general equivalence is claimed.
- Index selection keeps equality bounds only. An inequality can still be used as a range bound by the real `getLowerUpperExpression`, and the resulting index pattern can include a lower and an upper bound; this entry leaves such a condition as a filter. The dumps show the searches and index orders of each relation, not the comparator a range index would need.
- The chain cover is greedy: it starts a chain at the smallest unused search and extends it by the smallest unused search that adds columns. The real `MinIndexSelectionStrategy` solves a maximum matching over the same partial order and therefore keeps the number of indexes minimal. The greedy cover can use one more index, and the chosen orders can differ when several chains are possible. The index still contains every search of its chain as a prefix, so the rewrite is valid.
- The real analysis adds a full search for every RAM relation, so every relation has at least one index. This entry records only the searches that a scan or a `NOT EXISTS` actually uses, so a relation with no bound access has no index in the dump. That keeps the index choice visible instead of hiding it behind a full index that no scan uses.
- The real analysis shares index sets across a `SWAP`: it unions the searches of the two relations, so a delta relation and its new relation accept the same indexes, which the swap of the stored data needs. This entry records each relation's searches separately, and its only scan of a `@new_` relation is the merge, which has no bound access, so there is nothing to share. A `@delta_` relation keeps the searches of the scans that name it, and those scans still name it after the `SWAP`, so the indexes remain correct.
- The interpreter scans the whole relation and tests the bound equalities of an index scan. The real engine uses a B-tree with the index order as its key, or a trie or equivalence relation depending on the configuration, so a real index scan does not touch the rows outside the prefix. A `NOT EXISTS` check also scans its relation here, although `stage_index` records the full search that a real existence check would use. The dumps therefore show which index was chosen, not the data structure that makes it fast.
- The RAM program is interpreted only. Soufflé can also synthesize C++ and compile it; this entry has no back end, so the `code.bin` argument is ignored.
- The output relation is sorted by a plain comparison over the stored values, with symbols compared by their text. Soufflé orders a relation by the data structure and the chosen index, and its output order is an artifact of that structure. Sorting here makes the stdout independent of insertion order and of the compiler, which the reproducible output needs.
- The row and relation arrays are fixed size (`MAX_ROWS`, `MAX_REL`, `MAX_ATTR`). A program beyond them is out of scope rather than dynamically grown.
- There is no error handling for malformed programs, duplicate relation names, an unbound head variable or a body variable that no atom binds, because the examples are built by this entry and are known to be well formed.

The five conventional examples are copied from `distilled/clang/examples/` unchanged, including their `expected.txt`. `index`, `negation` and `chain` are this entry's own.

## Comparison with `distilled/polonius`

Both entries are rule engines, and the difference is exactly what Soufflé adds.

- `polonius` writes facts into relations and runs a generic join loop: a rule is matched against the tables, one disjunct per rule, and the engine repeats until nothing new appears. The rule is data. The entry has no loop nest, no index and no delta version of a rule.
- This entry compiles each rule into a loop nest and then runs the nests. The order of the loops is the order of the body atoms, the constraints become filters at the level that binds them, and a recursive rule becomes one version per recursive atom with an explicit delta relation. The rule is not interpreted as a rule at run time; `stage_ram` has already turned it into statements.
- `polonius` derives its relations from a Rust program analysis and filters with negated atoms inside its generic join, which it never compiles to an existence check or an index search. This entry lowers a negated body atom to `NOT EXISTS`, which is why the index analysis has to record those searches.
- The semi-naive loop is the same idea in both: a rule fires on at least one row that is new since the last round. Polonius restricts the matched atom to the previous round's rows; Soufflé, and this entry, keep one delta relation per recursive relation and run one version of the rule per delta position. The dump makes the two styles easy to compare.
- Neither entry scales. Polonius has no index, and this entry prints an index and then scans the relation anyway.

## Comparison with `distilled/egglog`

Both entries use semi-naive rounds and both compile a rule body to something before running it.

- `egglog` is about equality: a row may be merged into another through union-find, and a congruence rebuild re-keys rows after every round. This entry has no equality of rows, no union and no rebuild. Its relations only grow, and duplicate elimination is the only check against re-adding a row.
- `egglog` compiles a body to a join plan with a greedy order and `probe`/`scan` steps over tables, but it has no indexes. This entry keeps the source order of the atoms and spends its analysis on indexes, which is the part of the relational engine that `egglog` leaves to the backend.
- `egglog` runs one delta atom per rule per round and can see rows added earlier in the same round; the effects are monotone, so that is harmless. This entry uses separate `@delta`, `@new` and main relations and a merge at the end of each round, which is the shape Soufflé's `UnitTranslator` generates.
- `egglog` extracts a term and has no output relation. This entry has no extraction; it prints the output relation the Datalog program names.

## Comparison with the real tool

None run. Soufflé is a large CMake and C++ build and was not compiled here, so there is no output to diff.

- Command: none run.

The design was compared by reading the files listed above. The parts that match are the loop-nest lowering of a rule, the constant constraints, the one-version-per-delta-atom scheme, the `LOOP`/`EXIT`/merge/`SWAP`/`CLEAR` shape of a recursive SCC, the search signatures and `precedes` order, the chain cover as the source of the indexes, and the scan rewrite that moves bound equalities into the index pattern. The differences are the greedy cover, the equality-only bounds, the missing full search per relation, the missing B-tree and the interpreter that scans instead of using one. The parts listed as not read were not checked.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/souffle/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-28 | The agent that wrote the entry (self review, no independent reviewer) | The source files listed above, the paper sections 1 and 2, and the committed dumps of all seven examples | The loop nesting, the delta versions, the loop shape, the search collection, the chain cover and the scan rewrite were checked against the read source. The greedy cover, the equality-only bounds and the missing full search were noted as deviations and not traced through the real matching. The parts listed as not read were not checked. An independent review is still open |
| 2026-11-29 | An independent review (subagent, different session from the author) | `src/ast2ram/seminaive/ClauseTranslator.cpp`, `src/ast2ram/seminaive/UnitTranslator.cpp`, `src/ast2ram/utility/Utils.cpp`, `src/ast2ram/utility/SipsMetric.cpp`, `src/ram/analysis/Index.cpp`, `src/ram/analysis/Level.cpp`, `src/ram/transform/MakeIndex.cpp`, `src/ram/transform/HoistConditions.cpp`, `src/MainDriver.cpp` and `src/interpreter/Engine.cpp` at `2adf8c0`, plus this entry's `README.md`, `FIDELITY.md`, `main.c` and all seven dumps | The stage mapping, the files read, all deviations and every dump were checked against that source. The documentation was corrected: the level calculation no longer points at `Utils.cpp` and `Level.cpp` is listed as not read, the SCC order is described as a DFS post-order over the component graph, the search and index output is described as per relation, and three wrong statements were fixed (the output order is not Soufflé's disk order, the merge does scan a `@new_` relation, and `polonius` does use negation). The example descriptions were corrected for `branch` and for the entry's ordinal. The code and dumps matched the design, so no mismatch was left for the owner |

## Determinism

The dumps are generated by the program itself and are committed, so they must be byte-identical under gcc and clang. Every side-effecting call is on its own statement: two calls never share an argument list, a declaration, an initializer list or a pair of sibling operands, so no dump line depends on the evaluation order of function arguments. `scripts/check-entry.sh` is run with both compilers, and the two runs produce the same `dumps/*/stages.txt`.