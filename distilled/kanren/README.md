# kanren

A cut-down miniKanren: a relational program whose relations are C functions that build goals, and a query answered by a lazy, fairly interleaved stream of substitutions. It is the logic-programming entry with no stack machine, no choice-point chain and no trail. A state is a substitution, a failure is an empty stream, and going back to try another clause means running the other half of a stream, which never mutated the first one.

## The idea

A miniKanren program is a set of relations. Each relation is a function of its arguments that returns a goal, and a goal is a function from a state to a stream of states. The interesting parts are what a state is, how two terms become equal, and how the streams of two branches are woven together.

- **Terms and the walk.** A term is a logic variable, an integer, an atom, or a pair. Nothing is tagged on a heap: a variable is a small term carrying an index, and a pair is two term pointers. The walk follows a variable through the substitution until it reaches an unbound variable or a non-variable term. There is no occurs check, as in microKanren, so unifying a variable with a term that contains it builds a cyclic term and reification recurses forever.
- **A substitution is a persistent list of bindings.** A binding is a variable, a term and a pointer to the previous substitution, so extending a substitution leaves the old one intact and a failed branch costs nothing to undo. This is the opposite of the Warren machine's trail: there is nothing to unwind because nothing was overwritten. `unify` walks both terms, compares two pairs argument by argument, binds a variable on either side, and compares atoms and integers for equality.
- **A goal returns a stream.** The stream is `mzero` (empty), a state followed by the rest of the stream, or a suspension holding a computation to run when forced. A conjunction is `bind`, which runs the second goal on every state the first goal yields once that state is reached. A disjunction is `mplus`, which puts the answers of both branches in one stream.
- **Fairness is in the delays.** `mplus` does not run one branch to exhaustion. When the left stream is suspended, it builds a suspension that, when forced, puts the right branch first and the suspended left branch second. `bind` suspends the continuation of the stream's tail. A recursive relation calls itself through a delay, so each expansion produces one answer and a new suspension, and the two branches take turns. A depth-first search that follows the first recursive branch would never return; the interleaved stream still reaches the other branch's answers, which is what the `interleave` example shows.
- **Reification names the unbound variables.** The answer substitution is walked into a term, and each unbound variable is replaced by a fresh name `_.0`, `_.1` and so on, in the order the walk meets it. Two occurrences of one variable get the same name, which is how a shared variable becomes visible in the output.

The entry is checked against the eight examples in [`examples/`](examples/). The relations, the query, the walk and a failed unification, the forced stream, the reified answers and the counters are in `dumps/<example>/stages.txt`.

The five conventional examples are `hello`, `arithmetic`, `branch`, `call` and `loop`. `hello` is a fact that unifies the query variable with a string. `arithmetic` evaluates `(2+3)*4-6` with `evalo`, whose clauses match a Peano numeral and the functors `add`, `sub` and `mul`, with the arithmetic in the Peano relations `addo`, `subo` and `mulo`. `branch` takes a member of `(3 5)` and keeps the one greater than 3, so `lto` succeeds on the second alternative after failing on the first. `call` computes the factorial of 5 with a recursive `facto`; `loop` sums 1 to 10 with a recursive `sumto`.

`interleave` puts two non-terminating generators, `ones` and `fives`, in one disjunction and takes four answers. A depth-first search would answer 1 forever, but `mplus` swaps the suspended branch in at every suspension, so the answers alternate 1, 5, 1, 5 and its dump shows each swap. `unify` has nine small queries: `pair` fails after binding both halves and then succeeds through its second clause, `appendo` recovers the missing prefix of a list, `share` binds two variables to each other so both positions reify to `_.0`, `self` unifies a variable with itself and adds no binding, and the rest show how a partially bound numeral, a dotted pair, a nested car and a plain list `(s a b)` print.

`search` is the deep search. `appendo` splits a seven element list into all eight prefix/suffix pairs, so each answer is reached through a nested chain of delayed `appendo` calls, and `membero` over the numerals 1 to 40 conjoined with `lto(32, _)` has to fail on every member up to 32 before it answers 33 to 40, dropping the long substitution of each failed alternative. Its dump shows the substitution growing by three bindings per split and by 129 at the last numeral, and its counters run into thousands of suspensions and stream nodes, which the `interleave` and `unify` queries never approach.

A logic program is a set of relations, not a sequence of statements, so the examples are queries over one shared program. The relations and their clause alternatives are printed by `stage_relations` from a table that documents the same C builders the queries call.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_relations` | Builds the example's queries, prints the program from a table of relation descriptions, and prints the initial empty substitution |
| `stage_unify` | Shows the walk through a substitution, the binding a successful unification adds, a failure that leaves the substitution unchanged, and equality of two integers, with further failures for unequal integers and for an integer against an atom |
| `stage_stream` | Runs the queries and prints the forced stream: every `mplus` and `bind` event, every suspension and every swap, every answer state, bounded to 96 events |
| `stage_reify` | Walks each answer substitution into a term, names each unbound variable `_.0`, `_.1`, and prints the term |
| `stage_run` | Prints the answers to stdout and the counters to stderr: unifications, walk steps, bindings, suspensions made and forced, stream nodes and answers |

## What it leaves out

No parser and no macro layer: the examples are queries built by hand in C, and the relation text printed by `stage_relations` documents the C functions rather than being read by them.

There are no constraints: no `=/=`, no `symbolo`, `numbero` or `absento`, and no disequality store. Terms are first order, so there is no attributed variable and no constraint propagation. There is no occurs check, following microKanren rather than the `ext-S` of the pinned miniKanren, which does check pairs. Arithmetic is Peano relations only; the answer printer turns a ground Peano numeral into decimal so the output matches the Lua programs, and a partially bound numeral prints as a term. Answers are taken up to a fixed bound per query and the stream trace is capped, so an infinite relation is observed for a while rather than run forever. The stream operators keep miniKanren's shape but are not a Scheme runtime: a suspension is a small tagged record and a goal is a C function, not a closure.

There is no committed choice. The pinned miniKanren has no Prolog-style `!`, but it does have a soft cut: `conda` and `condu`, through `ifa` and `ifu`, keep only the first clause or the first answer of a goal and drop the rest of the disjunction, and `onceo` is built on `condu`. This entry leaves that out: a disjunction is a stream of both branches, and a relation that should commit must not offer the other branch.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to miniKanren at the pinned commit and to microKanren, the files read and not read, the deliberate deviations, and how the entry compares with miniKanren and with `distilled/wam`.