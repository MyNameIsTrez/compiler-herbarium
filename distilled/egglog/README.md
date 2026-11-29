# egglog

A cut-down egglog: equality saturation written as Datalog. Every term is a row of a table, every rewrite is a rule over those rows, and a function with a `:merge` expression is a program analysis that both guides the rewrites and is rebuilt with them.

## The idea

Equality saturation and Datalog look like different things. The first keeps every version of a term that it has ever seen, grouped into e-classes of terms known to be equal, and rewrites the groups until no rule adds anything. The second keeps tables of facts and derives new facts from them until nothing new follows. egglog notices that they are the same engine.

- **An e-node is a row.** Each constructor is a table. `Add` is a table with two e-class columns and one output e-class column, and the row `Add(e0, e1) -> e2` says that e-class `e2` contains the term whose children are `e0` and `e1`. A constructor applied to e-classes is unique, so the row is a key and the output is a function of it.
- **A rewrite is a rule that unions.** `(rewrite (Add x (Num 0)) x)` desugars into a query over the `Add` and `Num` tables whose action unions the class of the left-hand side with the class of the right-hand side. Associativity, distribution and constant folding are all rules of this shape.
- **Union-find is the equality.** Finding an e-class follows a parent array to a root, with path compression and a union by smallest id. Rewrites only move roots. What makes the e-graph more than a union-find is congruence: once two classes are equal, every row that mentions them must be re-keyed, and two rows that become identical must have their outputs unioned. The rebuild after every round does that until no row changes.
- **A function with a merge is an analysis.** `(function val (Expr) i64 :merge (min old new))` maps an e-class to a number. The rule `num-val` sets the value of a `Num` row, and the fold rules read the values of both children and union the parent with a new `Num`. So a fold only fires once its operands are known constants, which is a rewrite guarded by the analysis. In the real tool, a union of two classes that both have a value evaluates the merge expression. Here the merge is printed but never evaluated: a union gives the survivor the absorbed class's value only when it has none, and a second write is dropped as already set. The examples never let two different constants meet, so this difference does not show.
- **Rounds are semi-naive.** A rule is run once per body atom, with that atom restricted to the rows added in the previous round. So a match always includes a row that is new since the last round, and a rule never runs on an entirely old combination. Inserts, sets and unions are idempotent, so a match found from two delta positions costs a duplicate line in the dump but adds no new fact.
- **A body is a join, so it gets a plan.** The compiler flattens each rule body into atoms over the constructor tables and the `val` table, gives every atom an output variable, and orders the atoms greedily by how many e-class arguments are still unbound. The dump calls each step `probe` when it is a lookup in the value table by an already bound class, and `scan` when it walks a table. This is the shape of egglog's relational query plan, without indexes.
- **Extraction picks the cheapest term.** Each constructor has a cost. A class costs the cheapest over its rows of the constructor's cost plus the costs of its children, and the root is expanded from the choices that won. A choice whose child is already on the extraction stack is skipped, because a union can put a class inside itself and the cheapest term must stay finite and acyclic.
- **The schedule decides when to stop.** `(run-schedule (run))` runs the rules once, so a rewrite fires only if its operands are already known when the rule runs. `(run-schedule (saturate (run)))` repeats until a round inserts no row, sets no value and unions no class. `arithmetic` uses `run` on purpose: it folds `2 + 3` to `5` in the first round, but the multiplication above it has no value for its child until a later round, so the extracted term is still a subtraction of a product.

The entry is checked against the seven programs in [`examples/`](examples/). The program, the join plans, every round of matches and rebuilds, the costs and the extracted term are in `dumps/<example>/stages.txt`.

The first five examples are the conventional ones. `hello` has no rules and extracts a `Str`. `arithmetic` is `(2 + 3) * 4 - 6` under `(run)`, and `branch` is `(2 + 8) - (1 * 5)` under saturation. `loop` builds the sum of 1 to 10 as a left-nested chain of `Add` rows and folds it to 55, and `call` builds the product of 1 to 5 and folds it to 120. The term language has no control flow or function application, so these three are encoded as the arithmetic term that each Lua program computes; the rewriting is the point, not the encoding.

The last two exist for the e-graph itself. `assoc` is `(a + b) + (c + 0)`, with the zero and associativity rules and the inputs `a = 1`, `b = 2`, `c = 3`. Saturation rotates the tree in both directions and unions `c` with `Add(c, 0)`, which puts a class inside itself. Extraction refuses the cyclic representatives and picks `(Add (Add (Var a) (Var b)) (Var c))`. `fold` is `(2 + 3) * x + 0` with `x = 2`, with distribution, the fold rules and the zero rules. Saturation builds the distributed sum, the zero rule merges the root with the product, and the analysis folds `2 + 3` to 5, so extraction picks `(Mul (Num 5) (Var x))` at cost 5 over the distributed tree at cost 12.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_program` | Prints the program in egglog's surface syntax, with this entry's own rule-name placement: the datatype, the `val` function and its merge, the cost model, the rules, the schedule, the expression to extract and the inputs |
| `stage_compile` | Flattens every rule body into atoms over the tables, chooses a join order and a delta plan, and builds the initial e-graph from the extracted expression |
| `stage_saturate` | Runs the schedule with semi-naive rounds, applies sets and unions, joins the analysis values of merged classes, rebuilds congruence and prints the facts, unions and values of every round |
| `stage_extract` | Computes the cheapest cost of every e-class and expands the root term, refusing a choice that would recurse into the class being extracted |
| `stage_run` | Evaluates the extracted term over the example's inputs and prints the result; this is this entry's stand-in for a caller using the term, not part of egglog |

## What it leaves out

No parser, macro layer or type checker: the examples are built by hand in C, as the repo requires, and the program text is printed from the same builders. The datatype is fixed to `Num`, `Str`, `Var`, `Add`, `Sub` and `Mul`, with `i64` and `String` as the only sorts.

There are no user datatypes or generics, no containers (sets, maps, vecs), no primitives in rule heads beyond `+`, `-` and `*`, and no `let`, `delete`, `subsume`, `panic` or `:ruleset`. A rule has one action, and the entry only understands the `run` and `saturate` schedule combinators, not `seq` or `repeat`.

The engine has no indexes: every atom scans its table. The join order is greedy and the plan is not costed beyond counting unbound arguments. Semi-naive iteration uses a round stamp on each row and one delta atom per run of a rule, not egglog's timestamped relations, and matches are not deduplicated before their actions run. Extraction uses integer costs and one chosen row per class, not a shared term DAG with cost expressions, and there is no proof or explanation output.

The analysis is partial: a class may have no value, the merge only fills the survivor's absent value from the absorbed class, and the examples never let two different constants meet. Rebuild is sequential and recomputes congruence by rescanning the tables.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to the real source, the files read and not read, and the list of deliberate deviations.