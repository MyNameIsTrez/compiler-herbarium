# souffle

A cut-down Soufflé: a Datalog program lowered to a Relational Algebra Machine (RAM), with index selection, semi-naive evaluation and an interpreter. It is the second entry built around a fixpoint over relations. Where `polonius` runs a generic join loop, this one compiles every rule into a nested loop nest and gives each relation access an index.

## The idea

Soufflé takes a Datalog program and, instead of interpreting the rules directly, lowers each one to RAM: a program of `QUERY`, `LOOP`, `INSERT`, `FOR`, `IF`, `SWAP` and `CLEAR` statements over relations. The interesting parts are what the lowering does with recursion and with the loops themselves.

- **A rule becomes a loop nest.** The body atoms become `FOR` loops in source order. A repeated variable or a constant argument in a body atom becomes an equality filter, and the rule's own constraints become filters too. A head argument is an expression over the tuple elements the body bound, and the projection is folded into the `INSERT`, so nothing is copied through a temporary relation. Each condition sits under the deepest loop whose tuple it reads, which is what Soufflé's `HoistConditions` transform does.
- **Recursion gets delta versions.** The relations are grouped into strongly connected components by their dependencies, with negation counted as a dependency, and the components run in dependency order. A recursive component primes `@delta_r` with the rows that the non-recursive rules already derived, then loops. Every recursive rule is lowered once per recursive body atom: in version `v`, that one atom scans the delta relation and the others scan the full relation. The version also checks that the head tuple is not already present, and that no later delta atom would have generated the same tuple, so every combination of old and new rows is derived by exactly one version. The loop body is the union of the versions, an `EXIT` that fires when every `@new_r` is empty, a merge of `@new_r` into `r`, and a `SWAP` of delta and new followed by a `CLEAR`.
- **Index selection is a chain cover.** A scan contributes a search signature: the set of columns an equality binds before the scan runs. A `NOT EXISTS` contributes a full search over its relation. A signature `{a}` precedes `{a, b}`, so a set of searches becomes a set of chains, and each chain becomes one index whose columns are the columns it added in chain order. Every search in the chain is a prefix of that index, so one index serves all of them. Soufflé computes a maximum matching to keep the number of indexes minimal; this entry uses a greedy chain cover, which can use one more index, and the dump prints the chosen chains. `MakeIndex` then rewrites each scan that has a bound prefix to `FOR t IN r ON INDEX t.c = value`, moving the equalities that provided the bound out of the filter.
- **An interpreter runs the RAM.** `FOR` scans a relation, the index bounds are tested while scanning, `IF` evaluates the filter, `INSERT` appends a row and rejects a duplicate, and the loop repeats until `EXIT` sees every new relation empty. The dump counts the rows each round added, per SCC.
- **The output relation is sorted and printed.** One tuple per line, columns separated by a tab, symbols printed as their text and numbers in decimal, in the order Soufflé stores a relation on disk.

The entry is checked against the seven programs in [`examples/`](examples/). The Datalog program, its RAM lowering, the index choices with the rewritten program, and the evaluation to a fixpoint are in `dumps/<example>/stages.txt`.

The first five examples are the conventional ones. `hello` has one fact and no rule. `arithmetic` computes `(2 + 3) * 4 - 6` in the head and yields 14. `branch` picks the smaller and then the larger of two facts, so `a < b` and `a >= b` both run, and yields 5. `loop` counts to 10, adding each step to a sum, and yields 55; `call` builds the factorial of 5 with a recursive rule over a counter, giving 120. The last two exist for the parts that the five conventional programs do not exercise.

`index` is a graph reachability program with four edges and two mutually recursive relations, `path` and `step`. `path` is the transitive closure and is also the base of `step`; `step` is `path` composed with an edge whose target is not the intermediate node. That gives a two-relation recursive component, so the loop carries two delta relations and the recursive rule has two versions. The other rules use the same `edge`, `path` and `pair` relations with different bound columns and different joins, so `stage_index` has several searches to cover with chains: `edge` needs `{0}`, `{1}` and `{0,1}`, while `path` needs `{0}` and `{0,1}`. A `self` rule compares two tuple columns that the same scan binds, which no index can turn into a bound, and a `pick` rule repeats an equality on the same column and contains an equality between two constants, so the parts of the analysis that leave a condition in the filter are visible too.

`negation` derives reachability from `a` and then `unreachable(x) :- node(x), !reach(x)`. The negated atom becomes `NOT EXISTS` over `reach`, the only place where a missing row has to be tested rather than a present one matched. Its nodes are declared in the order `e, d, f, a, b, c`, so the unreachable tuples are derived in a different order from the sorted output and the final print has to sort the symbols. The answer is `d`, `e` and `f`.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_datalog` | Prints the Datalog program: relations with their arity, facts, rules with their body, negated atoms and constraints, and the output relation |
| `stage_ram` | Lowers every fact and rule to RAM statements: one nested loop nest per rule, one delta version per recursive body atom, and the loop that drives a recursive component |
| `stage_index` | Collects the searches of every scan and `NOT EXISTS`, covers them with chains, chooses one index per chain and rewrites the scans to index scans |
| `stage_run` | Interprets the rewritten RAM program semi-naively, prints the rows each SCC and round adds, and reports the size of the output relation |

## What it leaves out

No parser, type checker or front end: the examples are built by hand in C, and the Datalog text is printed from the same builders. The expression language is `+`, `-` and `*` over variables and constants, and the constraints are `=`, `!=`, `<`, `<=` and `>=`; there are no aggregates, functors, records, ADTs or components.

The stratification is the SCC order of the dependency graph, with negation counted as an edge, and it assumes the program is stratified instead of checking it. There is no magic-set transformation, no provenance or subproof, no parallel evaluation and no choice of data structure: a relation is an array of rows and an index is only a column list. Index selection keeps equality bounds only, so a range bound from an inequality is left as a filter, and the chain cover is greedy rather than a maximum matching. The interpreter scans a relation and tests the bounds instead of using a materialized B-tree or trie, and the dumps show the chosen index for each scan rather than the data structure that would implement it.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to the real source at the pinned commit, the files read and not read, the deliberate deviations, and how the entry compares with `polonius` and `egglog`.