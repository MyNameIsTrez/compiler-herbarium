# wam

A cut-down Warren Abstract Machine: a Prolog clause set and a query compiled to WAM instructions and run on a heap of tagged cells, an environment and choice-point stack, and a trail. The pipeline is the book's M3 machine with the cut from its chapter 5.

## The idea

A Prolog program is a set of clauses and a query, and the WAM is a stack machine that executes the query against them. The interesting parts are how a clause becomes instructions, how two terms are made equal, and how the machine goes back to a point it passed.

- **Terms live on a heap of tagged cells.** A cell is a reference (`REF`), a pointer to a structure (`STR`), a functor (`FUN`), a constant (`CON`) or an integer (`INT`). An unbound variable is a `REF` that points to itself. A structure is a `STR` cell pointing just past itself to the `FUN` cell, and the functor's arguments follow; a constant has no arguments. Dereferencing follows `REF` cells until one points to itself or to a non-reference.
- **A clause is compiled to get, put and unify instructions.** A variable that must survive a call (here: it occurs in the head and in a body goal, or in two body goals) gets a permanent slot in the clause's environment and is named `Y`; every other variable stays in an `X` register. The head arguments arrive in `A` registers, so the head is a run of `get_variable`, `get_value`, `get_constant` and `get_structure`. A body goal writes its arguments with `put_*` and then `call`s the predicate. `allocate n` pushes a frame with the previous environment and continuation and room for `n` `Y` slots, and `deallocate` restores both. A structure argument that is itself a structure becomes an `unify_variable` into a fresh `X` register, queued and built after the enclosing argument list, so the write cursor stays on the right cell.
- **Unification is a loop over an explicit stack.** The pairs still to unify go on a pushdown list. A pair of variables is a no-op when they are the same cell and a binding otherwise; a variable and any term binds the variable; two structures need the same functor and push their arguments; two constants must be equal. There is no occurs check. Every binding of a cell younger than the last choice point goes on the trail, so it can be undone.
- **Choice points make a call re-entrant.** A predicate with more than one clause starts with `try_me_else`, continues with `retry_me_else` and ends with `trust_me`. The frame saves the argument registers, the environment, the continuation, the previous choice point, the next clause, the trail top and the heap top. Failure jumps to the next alternative. `retry_me_else` restores all of that, unwinds the trail to the saved top and cuts the heap back, so the bindings of the failed attempt are gone before the next clause runs. `trust_me` does the same and then pops the frame. Every answer keeps the choice point chain, so a query enumerates all of its solutions.
- **Cut truncates the chain.** A call records the current choice point in a cut register, as the book's `B0`. A `!` compiles to `neck_cut`, which resets the choice point to that register, cuts the heap mark back to the frame's saved heap top and drops the trail entries that the discarded frames had made conditional. Bindings older than the cut survive.
- **A handful of builtins run in the machine.** `is/2` evaluates `+`, `-` and `*` over integers and unifies the result, `</2` compares two integers, `write/1` renders a term and `nl/0` ends the line. A call to a predicate with no clauses reports the name on stderr and fails. Each query's solutions, with the top-level variables rendered, go to stdout; the dumps go to stderr.

The entry is checked against the eight clause sets and queries in [`examples/`](examples/). The clause set, its compiled code, and the trace and final machine state of every query are in `dumps/<example>/stages.txt`.

The five conventional examples are `hello`, `arithmetic`, `branch`, `call` and `loop`. `hello` has one fact and one query that prints it. `arithmetic` evaluates `2 + 3 * 4`, `10 - 3 - 2` and `2 * 3 + 4 * 5`, then calls `is/2` on `1 + apple` and on an unknown functor, both of which fail. `branch` has two `size/1` facts and a `small/1` clause whose `size` and `<` goals try the alternatives in turn, giving the first value under 6. `call` computes the factorial of 5 with a recursive clause; `loop` sums 1 to 10, again recursively, and returns after ten nested calls.

`backtrack` exists for the trail and for structure unification: a `same/2` clause unifies its two arguments, `match/1` succeeds on `f(a)` against `f(a)` and fails on `f(a)` against `f(b)`, `colour/1` has three facts, and `shape/2`, `kind/1`, `wrapped/1` and `paint/1` build nested structures. Its queries show `retry_me_else` and `trust_me` running, the trail being unwound, and a structure mismatch failing and backtracking. `cut` exists for `!`: `first/1` cuts after `colour/1`, `pick/1` cuts in its first clause, and one query has a cut at the top level. Its dumps show the choice points that the cut discards and the trail entries it drops.

`search` combines the three: it is a route search over eight `edge/4` facts that carry a cost, where `trip/4` walks the map from `a` to `f`, records each edge in a `via(f(To,Tag),Rest)` route and adds the costs on the way back. The first clause ends the walk with a cut. A query enumerates all six routes out of `a`, whose successes are up to five edges deep and leave a trail of 20 entries; another filters them with `<`; a third asks for a cost under 9 and fails, so the machine backtracks through every route to exhaustion. A `twostep/2` clause then calls `edge/4`, one of whose eight clauses is kept, and cuts, which discards the remaining choice points and three trail entries.

A Prolog program is a clause set, not a sequence of statements, so the examples are written that way: predicates have no fixed order beyond the order of their clauses, and a query is a goal sequence rather than a call with a return value.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_clauses` | Prints the clause set: every predicate with its arity and clause count, every clause head and body goal, and every query |
| `stage_compile` | Classifies each clause's variables into `X` and `Y`, emits the WAM instructions for each clause and query, and prints the predicate table, the code with its labels, and the entry address of each predicate |
| `stage_execute` | Runs every query, printing one line per instruction with the `E`, `B`, `H` and `TR` registers, a bounded trace of at most 60 steps, the choice points it creates, retries and pops, the trail it unwinds, and the final heap, trail and environment |
| `stage_run` | Prints the number of solutions of every query and the rendered top-level variables of each |

## What it leaves out

No parser, so every program is built by hand in C and the clause set is printed from the same builders. There is no operator table, no `read_term`, no lists as syntax (a list is just a `./2` structure), and no module system.

The clause compiler has no indexing: every clause of a predicate is tried in source order, with `try_me_else`, `retry_me_else` and `trust_me`, instead of switching on the first argument. It has no last-call optimization and no environment trimming, so a recursive call keeps its frame. The permanent/transient split follows the book's occurrence rule but is slightly more conservative: a variable that occurs in the head and in the first body goal is permanent here, while the book counts the head as part of that goal and keeps it temporary. The unsafe-variable analysis and the trimming analysis are left out. There is no deep cut `!(Y)`, only the neck cut. The cut register is one global, so a query's top-level cut behaves like a neck cut.

The machine has no occurs check, so a cyclic term would make `deref` loop; it does not grow the heap, the stack or the trail, and it does not collect garbage. A query is run to exhaustion and stores at most 16 solutions. Arithmetic is `+`, `-` and `*` over integers with `<`; there is no division, no comparison of other types, no `is/2` error terms and no if-then-else, disjunction or negation. `assert/1`, `retract/1`, exceptions, attributed variables and coroutines are absent.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to the book and to SWI-Prolog at the pinned commit, the files read and not read, the deliberate deviations, and how the entry compares with SWI-Prolog's virtual machine.