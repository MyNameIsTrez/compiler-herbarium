# match

A cut-down pattern-match compiler after Luc Maranget's "Compiling pattern matching to good decision trees" and the match compiler in OCaml's `lambda/matching.ml`: a matrix of patterns is split column by column into a decision tree, and the tree is then walked on an example value.

## The idea

- **The input is a matrix.** Each clause is a row of patterns, one per scrutinee, and each column has a type. A wildcard row survives every test. Variables are wildcards while the matrix is decomposed; their bindings are recovered at the leaf from the occurrence path.
- **The column is chosen by branching.** Following the paper, the column with the fewest heads is split first, counting the default child as a head, then the column with fewer wildcards, then the leftmost. `columns` shows why the choice matters: four switches with the heuristic, six with the leftmost column.
- **Specialization and the default matrix.** For every constructor or literal head in the chosen column, the rows with that head keep the head's arguments in place of the column and wildcard rows are copied with fresh wildcards. The wildcard rows form the default matrix, which is compiled only while the signature is incomplete. An integer column is never complete.
- **Or-patterns become rows.** An or-pattern stands for the union of its branches, and a constructor around one expands into the product of its arguments' expansions. The expansion happens before decomposition, and `orpat` shows the two rows of one clause.
- **A clause that can never match is dropped.** Usefulness, Maranget's algorithm and the same one behind OCaml's `Parmatch.check_unused`, checks each expanded row against the earlier unguarded rows. `orpat` drops clause #2 this way.
- **Guards sit at a leaf.** The chosen clause's variables become `bind` nodes, then a guard test. A failed guard continues with the next row of the same leaf matrix, and `loop` shows the same guarded clause under each switch that its pattern survives.
- **Exhaustiveness is the same check.** A useful row of wildcards means some value reaches no clause at all, so the failure leaf is reachable. `nomatch` is the example where it is.
- **The tree is walked, not compiled further.** `stage_run` follows the switches and bindings on the example's value, evaluates guards, and prints the action of the arm it reaches. That stands in for running the lambda that OCaml would build.

The entry is checked against the eight programs in [`examples/`](examples/). The matrix after each step, the final tree, the leftmost tree's size for comparison and the run are in `dumps/<example>/stages.txt`.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_patterns` | Builds the types, the subject and the clauses; expands or-patterns; drops redundant clauses with the usefulness check; prints the initial matrix |
| `stage_matrix` | Chooses a column, specializes every head, builds the default matrix, and assembles switch, bind, guard and arm nodes into a decision tree |
| `stage_tree` | Prints the tree and compares its node and switch counts with a leftmost-column build |
| `stage_run` | Walks the tree on the subject value, showing each switch, binding and guard, and prints the action of the arm that is reached |

## What it leaves out

No parser and no type checker: five small types (`int`, `tag`, `list`, `option`, `pair`) and the examples are built by hand. No type parameters, records, arrays, strings, floats, lazy patterns, aliases, exception patterns or GADTs. Guards are one comparison of a bound integer with a literal, and an arm is a string that is printed. There are no static exit numbers: a failed guard continues locally, where OCaml compiles the remaining rows and patches the guard's failure with them (`Lambda.patch_guarded`), and uses `Lstaticraise`/`Lstaticcatch` only to chain the pieces that precompilation splits off. The column heuristic is the paper's, not the leftmost split with precompiled default environments that `matching.ml` uses today. The tree is not compressed by sharing equal submatrices (the paper's dags with maximal sharing), and switches do not become jump tables or range checks.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the source at the pinned commit, which files were read and which were not, the stage mapping, and the deliberate deviations.