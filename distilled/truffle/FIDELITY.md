# Fidelity: truffle

Real design being mimicked: Truffle's self-specializing AST nodes and Graal's partial evaluation of a Truffle interpreter, as described in the PLDI 2017 paper "Practical Partial Evaluation for High-Performance Dynamic Language Runtimes" (Würthinger, Wimmer, Humer, Wögerer, Stadler, Seifert, published in PLDI 2017, DOI 10.1145/3062341.3062381).

Reference material used:

- Source: the Graal repository at `088984a7f1d1f05f644c0ee507a8b63e762e637d`, a scratch clone of `https://github.com/oracle/graal.git`. Files read: `truffle/src/com.oracle.truffle.api/src/com/oracle/truffle/api/nodes/Node.java`, `truffle/src/com.oracle.truffle.runtime/src/com/oracle/truffle/runtime/OptimizedCallTarget.java`, `truffle/src/com.oracle.truffle.sl/src/com/oracle/truffle/sl/nodes/expression/SLAddNode.java`, `compiler/src/jdk.graal.compiler/src/jdk/graal/compiler/truffle/PartialEvaluator.java`, `compiler/src/jdk.graal.compiler/src/jdk/graal/compiler/truffle/CachingPEGraphDecoder.java`, and `compiler/src/jdk.graal.compiler/src/jdk/graal/compiler/replacements/PEGraphDecoder.java`.
- The paper was read in full.
- Not read: the Truffle DSL annotation processor and generated specialization classes, `FrameState`, `FrameWithoutBoxing` and the frame implementation, the inlining policy and call-target counting in `OptimizedCallTarget`, `LoopNode` and on-stack replacement, `GraalCompiler` and the code-installation path, and Graal's canonicalizer, GVN and dead-code elimination. No real Truffle or Graal build was run, so the comparison below rests on the read files and the paper.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_ast` | The AST built by a Truffle language | `Node.java` (the node tree, `replace`, specialization children), `SLAddNode.java` | A tree of typed statement and expression nodes with a child list, and an id per node for the dumps | The parser and the front end of every real language. The tree is built by hand. No source positions, no parent links, no DSL annotations, no object model |
| `stage_specialize` | Self-specializing AST nodes | The specialization and rewriting part of `Node.java`, and the `doAdd` specializations and implicit casts in `SLAddNode.java`; the warm-up behaviour in the paper | A node starts uninitialized, installs one cached operand signature, widens to two cached cases with one check per case, and turns generic after a third signature. An int case that widens to double is announced as a widening, mirroring an implicit cast. Rewrites are printed | The DSL (`@Specialization`, `@ImplicitCast`, guards, specialization ordering), the polymorphism limit and its cache array in the generated code, call-site and loop counters, and the deoptimization that reinstalls a node. The warm-up is a fixed number of top-level statements, not a call or loop count |
| `stage_pe` | Partial evaluation | `PartialEvaluator.java`, `PEGraphDecoder.java` (`PEAppendGraphBuilder`, the PE interpreter loop), and `CachingPEGraphDecoder.java` | The tree is interpreted with its values known where possible. A call target call is inlined when the callee folds to a value. A node with cached cases gets a type check with a frame state before its arithmetic op, and a constant condition leaves only the taken arm | The GraphBuilder and the real `FrameState` object graph, virtual frames and virtual objects, the inlining policy and its size limits, recursive inlining, loop peeling and on-stack replacement, and the caching decoder's call-site cache. Only a single-return callee is inlined, and only by this entry's rule that it leaves no statements |
| `stage_opt` | Graal canonicalization, GVN and dead-code elimination | Not read. This stage is this entry's own stand-in | Guards on constant operands are proved and removed, arithmetic with constant operands is folded and annotated, identical arithmetic becomes one op, and ops no live statement reaches are removed | The real canonicalizer, GVN and DCE were not read. In real Graal these are separate phases; here all four rules share one pass, and the rule set is much smaller |
| `stage_run` | Running the compiled code, and deoptimization | `OptimizedCallTarget.java` (`callBoundary`, `transferToInterpreterAndInvalidate`), the deoptimization description in the paper | The graph runs with a value cache per SSA op, guards are tested, a failed guard increments the count and transfers to the interpreter, and the interpreter then runs the program | No machine code: the graph is interpreted, so there is no code installation, no safepoint, no frame-state reconstruction, no resume at the failed guard. A deopt restarts the whole program in the tree instead. A call left as a `G_CALL` runs the tree interpreter |

## Deliberate deviations

- The tree is built by hand, one builder per example, because the repo leaves the parser out.
- Values are one of int, double, bool and an interned string. There is no long, no arrays and no user object, so a string is the only object, and unboxing a string is `strtod`.
- The specialization cache holds at most two cases, then the node is generic. `SLAddNode` has its own set of `doAdd` overloads; the limit and the widening rule are this entry's simplification of the DSL's choices.
- Warm-up is a fixed number of top-level `main` statements, so the examples decide which nodes get specialized before the graph is built. Real Truffle compiles on a call count and installs code while running.
- Constant folding happens while the graph is emitted: `known[]` carries compile-time values, so the taken arm of a constant `if` is never parsed. Graal's partial evaluator emits the nodes and the canonicalizer folds them afterwards. `stage_opt` then folds the guards and removes the ops that folding and dead code left behind.
- Common subexpression elimination in `stage_opt` is a simplification of Graal's GVN. It compares arithmetic ops by kind and resolved operand ids, including interned constants, and does not use a hash map or the dominator tree.
- A call is inlined only when the callee's body compiles to no statements, which in these examples means a single `return` expression. `fact` has an `if` and a `return`, so it stays a `G_CALL`, is never inlined, and its recursion is therefore not unrolled. Real Truffle has a size-based inlining policy and supports recursive inlining with OSR.
- A loop-carried name is read from a slot with a `G_GET` op at the top of every iteration rather than represented with a phi. Guards inside the loop carry a frame state made from the compile-time slot environment.
- The graph interpreter memoizes each op for the duration of the region that holds it and clears the cache of a loop's op range on every iteration. This is how SSA values are reused without a phi.
- A deoptimization throws the graph away and runs the whole program in the tree interpreter. The real runtime reconstructs the frame at the guard and resumes there, which is why the dumps can report a guard exit for a program whose output is still correct.
- No machine code is produced, so there is no `code.bin`. The command line accepts the optional output path and ignores it, as the entry never writes a file.
- The dumps are deterministic and byte-identical between gcc and clang. Node ids are assigned by a post-order walk after the tree is built, so they do not depend on the order in which a C compiler evaluates constructor arguments, and no call that changes state shares an argument list with another.

## Comparison with the real Truffle and Graal partial evaluation

- **Specialization.** `SLAddNode` is generated from `@Specialization` methods such as `doAdd(int, int)`, `doAdd(long, long)` and `doAdd(Object, Object)`. It tests the incoming operand types, rewrites itself when they change, and applies implicit casts for numeric widening. This entry does the same with an explicit signature per arithmetic node and an int-to-double widening flag. It does not have the generated subclass chain or the `@ImplicitCast` machinery.
- **Partial evaluation.** `PartialEvaluator` extends `PEGraphDecoder` and supplies the Truffle-specific policy: it interprets the AST, reads constant frame slots, inlines call targets, and inserts guards for type assumptions. `CachingPEGraphDecoder` caches a decoded call target per call site. This entry keeps the flow (interpret the tree, fold what is known, guard what is not, inline a call that folds away) and drops the policy hooks, the caching, and the real graph builder.
- **Frame states.** In the real system every guard carries a `FrameState` that names the live values and virtual objects at that point, and deoptimization materializes them. This entry records only the compile-time slot environment and prints it, then uses it for nothing else. That is the largest fidelity gap: without frame states there can be no resume at the guard.
- **Deoptimization.** `OptimizedCallTarget.transferToInterpreterAndInvalidate` is the real escape hatch: the installed code is invalidated, the node rewrites in the interpreter, and execution resumes. This entry prints the same sequence of rewrites and guard exits, but resumes by re-running the program in the tree rather than at the guard.
- **Loops and calls.** Real Graal PE emits phis, can peel loops, and can inline recursive calls until it reaches a cut-off, with OSR to enter compiled loops. This entry keeps loop-carried values as slot reads and only inlines a call whose body has no statements left.
- **What the examples show.** `rewrite` shows a node installed for int, widened to double, then made generic by a string, followed by a guard exit and a full interpreter fallback. `pe` shows the opposite: with constant arguments every guard is proved, both arms of `classify` fold to constants, one comparison is proved true and one false, and the final graph has no guard at all.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/truffle/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-28 | The agent that wrote the entry (self review, no independent reviewer) | The six source files listed above, and the PLDI 2017 paper | The stage behavior was checked against `Node.java`, `SLAddNode.java`, `PartialEvaluator.java`, `PEGraphDecoder.java` and `OptimizedCallTarget.java`, and the examples were run under gcc and clang with the sanitizers. The guard, inlining and deoptimization gaps listed above were confirmed against the read code and the paper. The parts listed as not read were not checked. An independent review is still open |