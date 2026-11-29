# Fidelity: wam

Real design being mimicked: the Warren Abstract Machine, the instruction set and abstract machine that Prolog implementations compile to, for the book's M3 machine plus its shallow cut.

Reference material used:

- Book: Hassan Aït-Kaci, *Warren's Abstract Machine: A Tutorial Reconstruction*, MIT Press, 1991, the online text at [wambook.sourceforge.net](https://wambook.sourceforge.net/). Read in full: chapters 2 to 5, in particular the term representation, the `get`, `put` and `unify` instructions, the PDL unification algorithm, the environment and choice-point frames, `try_me_else`, `retry_me_else`, `trust_me`, last-call optimization, environment trimming, and the cut with its `B0` register and `neck_cut`.
- Source: [SWI-Prolog/swipl-devel](https://github.com/SWI-Prolog/swipl-devel) at `6429d4acadad7da9ee777a1fc688e24703ad719a`. Files read: `src/pl-vmi.c` (`S_STATIC` and `firstClauseVM`, the `CHP_CLAUSE` entries of the choice-point loop and `nextClause`, `I_CUT` and the `C_CUT` family, the trail-mark checks), `src/pl-incl.h` (`Choice`, `ClauseChoice`, `struct clause_choice`, `struct choice`, `mark`), and `src/pl-comp.c` (`compileBody`, `compileArgument`, `compileSubClause`, `balanceVars` and the instructions emitted for heads and bodies).
- Not read: any part of `src/pl-index.c` beyond the comment on `firstClause`, the garbage collector, the parser and `read_term`, the module system, the foreign interface, the debugger, tabling, attributed variables and coroutines, and the boot Prolog toplevel. SWI-Prolog was not built or run, so there is no reference output to compare with; only the source was read.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_clauses` | A predicate's clause list | The clause list of a SWI `Procedure`, walked by `firstClauseVM` and `nextClause` in `src/pl-vmi.c`; the book's program database | A clause set printed as predicate, head and body, with a query as a goal sequence | The parser, the operator table, `read_term`, modules and the source form. The examples are built by hand in C |
| `stage_compile` | `compileClause`, `compileBody` and `compileArgument` | `src/pl-comp.c`, with the instruction set in `src/pl-vmi.c`; the book's chapter 3 and its figures for `get`, `put` and `unify` | Permanent variables in `Y` slots and the rest in `X` registers, `allocate` and `deallocate`, `get_*` for the head, `put_*` and `call` for a body goal, `put_structure` and `get_structure` with `unify_variable`, `unify_value` and `unify_constant`, and `try_me_else`, `retry_me_else` and `trust_me` for a multi-clause predicate | First-argument indexing, the clause-selection key and cut ranges. Last-call optimization and environment trimming. The book's unsafe-variable analysis and the interference test of `balanceVars`: a variable is permanent here exactly when it occurs in the head and in a body goal, or in two body goals. No special instructions for lists or small integers |
| `stage_execute` | The VMI interpreter loop | `src/pl-vmi.c`; the book's chapters 3 to 5 | The tagged heap with `REF`, `STR`, `FUN`, `CON` and `INT`, dereferencing, the PDL unification loop, a trail of bound cells, the choice-point frame with the argument registers, `E`, `CP`, `B`, the next clause, `TR` and `H`, failure jumping to `B`, `retry_me_else` restoring the frame and unwinding the trail and heap, `trust_me` popping it, and `neck_cut` truncating the chain to the call's `B0` | Structure sharing, the local and global stack split, stack shifting and growth, garbage collection, the trail as segments with marks, `catch` and `throw`, attributed variables, coroutines, tabling, the debugger, and SWI's bounded `C_CUT`, `C_LCUT`, `C_LSCUT` and `I_CUTCHP` variants. The heap, stack and trail are fixed arrays |
| `stage_run` | The toplevel and `write/1` | The boot Prolog toplevel (not read) and the term writer behind `write/1` | Running each query to exhaustion, keeping every solution on the choice-point chain, and rendering the top-level variables after the query returns | The interactive read, the answer unification of the toplevel, portray and formatting options, and all output options. The solutions are printed by `stage_run` after execution, not by the toplevel |

## Deliberate deviations

- **Clause dispatch.** SWI does not use the book's `try_me_else` chain. A call to a predicate with several clauses creates a `CHP_CLAUSE` choice point holding a `struct clause_choice` (the next `ClauseRef` and a search key), and failure calls `nextClause` to walk the clause list, with `firstClauseVM` doing the indexing on the way in. This entry uses the book's `try_me_else`, `retry_me_else` and `trust_me` chain, which puts the next clause's address directly in the code and needs no clause list at run time.
- **Variable classification.** SWI's `balanceVars` balances the variables that must be permanent against an interference cost. This entry uses the book's simpler rule, with no unsafe-variable analysis: permanent exactly when the variable occurs in the head and in a body goal, or in two body goals.
- **Nested structures.** When a structure argument is itself a structure, this entry writes it as an `unify_variable` into a fresh `X` register and builds it after the enclosing argument list has been written. The book writes the nested structure immediately. The queue keeps the write cursor from moving into the nested structure before the outer one is complete.
- **The cut.** Only the book's shallow `neck_cut` is implemented. The cut register is one global set on every call, so a cut at the top level of a query behaves like a neck cut. SWI's `I_CUT` discards choice points after the current frame and has a family of variants for `->`, `*->` and `prolog_cut_to/1`, none of which exist here.
- **Builtins and errors.** `is/2`, `</2`, `write/1` and `nl/0` are native cases in the interpreter, not Prolog predicates or foreign code. An undefined procedure reports its name and fails instead of raising an existence error.
- **Trail and heap limits.** The trail holds cell addresses rather than SWI's tagged trail values with a segment mark. The heap, stack and trail are fixed arrays with no growth and no collection, so the examples are sized to fit.
- **Answer collection.** A query stores at most 16 solutions and runs to exhaustion. There is no interactive toplevel and no way to stop after the first answer.

## Comparison with SWI-Prolog

SWI-Prolog was not installed on the machine where the entry was written, so this is a comparison of designs from the read source, not of output.

- **Kept from the book.** Structure copying, self-referencing `REF` cells for unbound variables, separate `X` and `Y` registers, an environment frame with a previous-environment chain and a continuation, a choice-point frame with the argument registers and the machine registers, a trail whose entries can be undone by a mark, the PDL unification loop, and the `B0` register for the cut. The dump's `E`, `B`, `H` and `TR` names are the book's.
- **Kept from SWI.** The same tagged-cell view of a term, the same distinction between a call's argument registers and a clause's local variables, and the same rule that a term built for a call is written before the call and read by the callee in read mode.
- **Different from SWI.** SWI's clause dispatch is a clause list walked by `nextClause`, while this entry has the book's `try`/`retry`/`trust` code. SWI indexes clauses on the first argument and on some later arguments; this entry tries every clause in order. SWI's `balanceVars` decides permanent variables by interference; this entry uses the simpler occurrence rule. SWI grows and shifts its stacks and collects garbage; this entry has fixed arrays. SWI's cut has several compiled forms; this entry has `neck_cut` only. SWI's term representation packs tags into words and has a separate global stack; this entry uses a five-field struct cell in one heap array. SWI's arithmetic is a full evaluator with error terms; this entry has three operators over integers.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of the example's `program.lua` under real Lua 5.4, so it does not rest on this entry. Each `program.lua` is an independent SLD solver with its own choice-point stack and cut, written from the same clause sets. Never edit an `expected.txt` by hand. From the repository root:

```
for d in distilled/wam/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Determinism

The dumps are deterministic: no pointer, address or time is printed, only heap, trail and frame indices, and the trace stops after 60 steps. Every builder statement in `main.c` performs at most one side-effecting call, so the order in which a C compiler evaluates arguments cannot change a variable number or a heap index. GCC and Clang produce byte-identical `stages.txt` for all eight examples.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-28 | The agent that wrote the entry (self review, no independent reviewer) | The book's chapters 2 to 5 as listed above, and the SWI-Prolog files listed above at the pinned commit | The instruction selection, the heap layout, the trail discipline, the choice-point frames and the cut were checked against the book's figures and text, and the deviations from SWI's clause dispatch, variable balance and cut were taken from the read source. SWI-Prolog was not run, so no output was compared with it. The parts listed as not read were not checked against this entry. An independent review is still open |
