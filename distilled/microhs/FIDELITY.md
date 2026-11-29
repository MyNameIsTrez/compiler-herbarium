# Fidelity: microhs

Real design being mimicked: MicroHs, Lennart Augustsson's small Haskell compiler, for the part that turns a desugared lambda term into combinators and for the graph reducer that runs the result.

Reference material used:

- Source: the MicroHs repository at commit `adebc654ff98c6f66ef0be4360cc18917e34b34a`. Files read: `src/MicroHs/Abstract.hs` (`compileOpt`, `compileExp`, `abstract`, `aK`, `aS`, `aS2`, `aS3`, `aB`, `aB2`, `aB3`, `aC`, `aC2`, `aS'`, `aC'`, and `improveT`), `src/MicroHs/Compile.hs` (`compileToCombinators` and the call that feeds it the desugared module), `src/MicroHs/Desugar.hs` (`eLet`, `letE`, `letRecE`, and the SCC loop that chooses between them), `src/MicroHs/Expr.hs` (the primitive names), and `src/runtime/eval.c` (the node tags, `indir`, `gc_reduce`, the spine stack and the in-place update in the eval loop, and the rules for the combinators and the arithmetic primitives).
- Not read in depth: the parser, the type checker, the rest of the desugarer (pattern matching, classes, deriving), `src/MicroHs/Exp.hs` (an independent review later checked its `Exp` type, and nothing else), the serializer that writes the `.comb` file, the garbage collector, and the I/O primitives. No documentation or paper was read.
- MicroHs was not built or run. The entry is compared with its source only, and the expected outputs come from real Lua 5.4 (see below).

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_core` | The term after desugaring | `src/MicroHs/Desugar.hs` (not read in depth), `src/MicroHs/Expr.hs` | The forms a desugared program has: variables, application, lambda, let, recursive let, integer and string literals, and primitives. The printer writes the term back in a readable syntax | The parser, the type checker, pattern matching, data types, classes and deriving. Each example is a term built by hand, so the front end is a builder per example |
| `stage_lift` | Let handling before bracket abstraction, and the lambda case of `abstract` | `eLet`, `letE` and `letRecE` in `src/MicroHs/Desugar.hs`, and `abstract` in `src/MicroHs/Abstract.hs` | Every lambda chain becomes a named closed term with its free variables as extra leading parameters, a use of the lambda becomes a call that passes them, and a recursive binding becomes `Y (\f. ...)` exactly as `letRecE` writes it | MicroHs has no separate lambda lifting pass: it inlines a cheap or single-use let and otherwise leaves a beta redex, and `abstract` consumes the lambda in place. This entry names each lambda instead, so the dump has named supercombinators, and it keeps a let whose right side does not mention the abstracted variable as a shared let. Constructors and case are absent, and the recursion is only the single recursive binding that `letRecE` handles, not the mutual recursion that MicroHs tuples up |
| `stage_bracket` | `compileOpt` and `compileExp` | `src/MicroHs/Abstract.hs` | The three base rules (`abstract x x` is `I`, application is `S`, and a term where `x` is not free is `K e`) and the S/K rewrites `S K e` to `I`, `S (K e1) I` to `e1`, `S (K e1) (K e2)` to `K (e1 e2)`, `S (K e1) e2` to `B e1 e2`, `S e1 (K e2)` to `C e1 e2`, and `B I e` to `e`. Every rewrite is logged | The other combinators and rewrites that `aS3`, `aC`, `aB2` and `improveT` can produce (`S'`, `B'`, `C'`, `A`, `U`, `Z`, `P`, `R`, `O`, `K2` to `K4`, `C'B`), the `Y (K e)` and `B Y (B K e)` rewrites, and `improveT`. The log itself has no counterpart |
| `stage_graph` | The runtime's term representation and the loader that builds it | Node tags and `indir` in `src/runtime/eval.c`, and the serialized combinator file that the runtime loads | Application nodes with two children, one leaf per combinator, primitive or literal, one node per binding that every use shares, and indirections. The dump shows the parent count and the spine stack | The tagged node headers, the real heap and its collector, bytestring and array nodes, constructor and case nodes, the BFILE reader, and the serialization of a module into a `.comb` file. The graph is built directly from the lifted terms |
| `stage_run` | The eval loop | `eval`, `gc_reduce` and `indir` in `src/runtime/eval.c` | A spine stack of application nodes walked to the head, the arity of every combinator and primitive, in-place rewriting of the redex node, indirections followed on entry, `Y x = x (Y x)`, the K, B, C and S rules, and strict arithmetic | Garbage collection, update frames, the continuation machinery, black holes, exceptions, the FFI, threads, the real I/O primitives and the loader for a `.comb` file. Primitives force their arguments with C recursion where MicroHs pushes a marker on the same stack |

## Deliberate deviations

- The terms are built by hand, one builder per example, because the parser and the desugarer are out of scope. Each builder writes the term a desugarer would produce for the matching Lua program.
- There are no data types and no case. `if` is a primitive of arity 3, `<` returns an integer, and `print_i` and `print_s` print and return 0, which stands in for the IO result that MicroHs threads through its state token.
- A non-recursive let survives into the graph as one shared node. MicroHs removes lets before bracket abstraction (a beta redex for the shared case), so this entry keeps a construct that the real pipeline does not have at this point.
- Only S, K, I, B and C are emitted. The real compiler also uses the larger combinators, rewrites `Y (K e)` to `e`, and rewrites `B Y (B K e)` to `e` in `aB2`; this entry keeps only the rules listed above.
- The reducer is a recursive interpreter. The real `eval.c` is a much larger loop with explicit stack markers, a garbage collector and the I/O and FFI cases, and it loads a serialized combinator module rather than a graph built by hand.
- The graph has a fixed capacity (65536 nodes) and nothing is ever freed. The real runtime collects.
- MicroHs was not built or run, so the comparison below is against the read source and not against a real dump.
- One builder is imprecise: `make_adder` in `compose` refers to `inc` through `c_prim("inc")` rather than to the lifted `inc` binding, so forcing it would not compute `x + 1` (the example never does, because `const` discards its second argument, so no dump depends on that node).

## Comparison with the real design

- The bracket rules are a direct port of the ones in `Abstract.hs`. In `compose`, `\x. f (g x)` reaches `B f g` through `S (K e1) I` and `S (K e1) e2`, and the outer binders reduce it to the single combinator `B`; `const` reaches `K` through `S (K K) I`. Those are the same rewrites the real `aS` and `aB` would fire.
- The real compiler runs `improveT` after `compileExp` and can produce `Z`, `P`, `B'` and the rest, so its final term for the same source can be smaller or use a different combinator. That was not checked against a real dump.
- `fac` uses the same fixed point encoding as `letRecE`: `Y (\f. ...)`. The term passed to `Y` is a function of its argument, not a `K e`, so `improveT`'s `Y (K e)` rewrite would not fire on it; this entry does not implement that rewrite.
- `pipeline` brackets a body fifteen stages deep. Abstracting its parameter turns the stage chain into a right-nested tower of `B`s whose innermost stage is a plain reference to `sq`, and each of the other five binders then abstracts over that whole tower, so the term grows another layer for every binder. The same rewrites keep coming back: `\x. x * x` is `S * I`, and `S (K e1) e2` to `B e1 e2` and `S e1 (K e2)` to `C e1 e2` fire on each layer. That is the subset of `aS`, `aB` and `aC` in `Abstract.hs` that this entry implements; the real `aS3` and `aC` also fire on some of these shapes and produce `S'` and `C'`, which are dropped, and `improveT` was not run, as noted above. Its reduction is the stress case for the spine stack and the in-place update: one call walks the whole chain, so it reduces 408 redexes and allocates 390 nodes on top of the 151 in the initial graph.
- The reducer follows `eval.c`'s model rather than its code: an application chain is walked on a spine stack, the outermost saturated redex is overwritten in place, and later entries follow the indirection that the update left. The real loop is a macro-heavy switch with an explicit stack, a collector and the full I/O surface.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/microhs/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-29 | The agent that wrote the entry (self review, no independent reviewer) | The MicroHs source files listed above, and the `program.lua` files that existed at the time (all except `pipeline`, which was added later) with their expected outputs | The bracket rules, the fixed point encoding and the reducer's update model were compared with the read source, and every example was checked against the output of Lua 5.4. The parts listed as not read were not checked, and no real MicroHs build or dump was available. An independent review is still open |
| 2026-11-29 | An independent review (subagent, different session from the author) | `src/MicroHs/Abstract.hs`, `Compile.hs`, `Desugar.hs`, `Exp.hs`, `Expr.hs` and `src/runtime/eval.c` at `adebc65`, the eight `examples/*/program.lua` files with their `expected.txt`, and every `dumps/*/stages.txt` | The stage mapping and the deviations hold. Corrections made: the trace sentence now says that `Y` unfolds and shared updates still print after the 32-reduction cap; the `fac` note no longer claims `Y (K e)` fires there; the `pipeline` note says the innermost stage is `sq`, not a `C`, and names `aS3` and `aC` as the dropped rules; the dropped lists now include the `B Y (B K e)` rewrite and name bytestring nodes and the BFILE reader; a deviation records that `make_adder` uses `c_prim("inc")`, a node no dump forces. All eight dumps and expected outputs reproduce |

## Determinism

The dumps are deterministic and both compilers produce them byte for byte. `scripts/check-entry.sh` builds `main.c` with gcc and with clang and compares every `dumps/<example>/stages.txt`. To keep that true, no statement in `main.c` has two calls that can allocate or print in one argument list or in sibling operands, because gcc and clang may evaluate those in different orders.