# Fidelity: hvm

Real design being mimicked: HVM, the Higher-order Virtual Machine by Victor Taelin, and specifically its runtime for interaction nets: the node layout and wire linking, the visit stack and redex bag of the sequential reducer, the local rewrite rules, erasure by `collect`, and readback to a term.

Reference material used:

- Source: the HVM repository at `7365a56cca56a5853c979755891cb86aa343c42d` (the commit this entry was pinned to). Files read: `src/runtime/base/reducer.rs` (the visit stack, the redex bag, and the `visit` and `apply` loops), `src/runtime/base/memory.rs` (node tags and layouts, `link`, `atomic_subst`, `collect`), `src/runtime/rule/mod.rs` (rule dispatch), `src/runtime/rule/op2.rs` (`OP2-NUM` and `OP2-SUP`), `src/runtime/rule/fun.rs` (the strict-argument visit of a function, rule matching and `superpose`), `src/language/readback.rs` (`as_term`, SUP labels and DUP handling), `src/language/rulebook.rs` (how a variable used more than once becomes dups), and `src/language/syntax.rs` (`Term`, `Oper`).
- The pin predates the split of the rules into `src/runtime/rule/app.rs` and `src/runtime/rule/dup.rs`, so those two files were fetched from the repository's default branch and read as well, for `APP-LAM`, `APP-SUP`, `DUP-LAM`, `DUP-SUP` with equal and different labels, `DUP-NUM`, `DUP-ERA` and `DUP-CTR`.
- Not read: `src/api.rs`, `src/main.rs`, `src/lib.rs`, `src/compiler/`, `src/runtime/base/precomp.rs`, `src/runtime/base/program.rs`, `src/runtime/base/io.rs`, `src/runtime/base/debug.rs`, `src/runtime/data/`, and the parallel reducer and GPU paths. No HVM paper or documentation was read.
- The real tool was not built or run for this entry. The rules and the reducer were checked against the source only, and the examples are checked against real Lua 5.4 (see below).

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_net` | Encoding a term into a net, then the first `visit` pass | `rulebook.rs` (dups for multi-use variables), the encoder (outside the runtime), and `visit` in `reducer.rs` | Node kinds APP, LAM, DUP, SUP, ERA, NUM, STR, OP2, FUN and the root, with labels on DUP and SUP, wires as ports, and an initial visit that fills the redex bag | The parser and the compiler. Tagged 64-bit words, the free-list and the precompiled functions. The examples build their terms by hand. REF is this entry's addition (see the deviations) |
| `stage_reduce` | `reduce`, and the `visit` and `apply` loops | `reducer.rs` (the visit stack, the redex bag, `apply`), `memory.rs` (`link`, `collect`), `rule/mod.rs`, `rule/op2.rs`, `rule/fun.rs`, and the fetched `app.rs` and `dup.rs` | The visit stack and the redex bag, a visit that either bags a ready node or visits its children, a rewrite that consumes the two nodes at the ends of one wire, `push_affected` style re-visits, and the rules APP-LAM, DUP-LAM, DUP-NODE, DUP-SUP, DUP-VAL, OP2-NUM, FUN-IF, ERA-X and REF-DEF | Threads, atomics, `fan` and the parallel `blink`, compiled rules, cost counters, APP-SUP, the different-label case of DUP-SUP, DUP-ERA, and the rest of `OP2`'s operators and constructor rules. Erasure is the one-pass `collect`, reduced to the node shapes the examples erase |
| `stage_normal` | The stopped net, before readback | `reducer.rs` (the loop ends when no redex remains) | The normal-form net and its node count, plus the largest redex bag seen | Nothing of the reducer; this stage only prints the net and the counters |
| `stage_readback` | `as_term` | `readback.rs` | Reading the normal form back as `(print v)` with a number or a string, which is the shape the examples reach | Variable names, lambda and application rendering, SUP labels and DUP scopes, and the `as_code` path |
| `stage_run` | Running the IO function and counting | `memory.rs` and `rule/fun.rs` for FUN nodes, `io.rs` for output (not read) | The `print` function node stays inert during reduction and the host prints its argument; the counters are rewrites, nodes allocated and freed, and the maximum bag | IO nodes in the net, native `print` calls, compiled functions, and the cost model |

## Deliberate deviations

- A wire is a union-find class over port slots, not a tagged 64-bit word with a back-pointer. `link` and `atomic_subst` become `uf_join`, there is one thread, and no atomic swap. Nodes are numbered by allocation and never reused.
- `DUP-NODE` generalizes HVM's `DUP-CTR`, which pushes a DUP through a constructor: here it also pushes through an APP, an OP2 and a FUN. The examples need the OP2 case.
- `DUP-SUP` only has the equal-label case. HVM also commutes a DUP and a SUP with different labels; no example produces that pair, because `DUP-LAM` gives its DUP and its SUP the same label.
- `DUP-VAL` copies a NUM or a STR node by value. HVM's `DUP-NUM` does the same for numbers; strings and the other constructors are this entry's simplification.
- There is no APP-SUP rule and no DUP-ERA rule. HVM has APP-SUP; no example applies a superposition. HVM's `dup.rs` has DUP-ERA; erasing a DUP input never happens in these examples.
- `collect` walks APP, OP2, SUP and FUN nodes and frees NUM, STR and ERA directly, but a LAM, a DUP or a REF is freed without walking its children, so those children stay alive in the net. No example erases one of the three, and leaving them is what keeps the one-pass eraser small.
- REF is this entry's addition. At the pin, the term language has no named definition or reference; later HVM versions have a book of definitions, and the front end unrolls a call. Here a REF node names a body that `REF-DEF` copies at the call site, with the parameter's uses split by DUPs. There is no Y combinator and no update frame.
- FUN holds two primitives, `print` and `if`. HVM's functions are native or compiled; `print` is an IO function in its runtime. `FUN-IF` is strict in its condition and erases the branch it does not take.
- The examples are written by hand in a small term language, and the five that are not specific to this entry have the same `program.lua` as the clang entry.

## Comparison with HVM and GHC

Against HVM, the net, the port roles, the local rules and the reducer's two work lists are kept, while the word-level encoding, the parallel scheduler, compiled rules and the IO layer are dropped. The most visible structural difference is the wire: HVM stores a pointer to the other end in the node word and swaps the two ends atomically; this entry stores the wire as a class of slots in a union-find.

Against GHC's graph reduction, the difference is what sharing is. A GHC heap object is a closure or a thunk, evaluation enters it and an update frame overwrites it with its value, and sharing is whatever the mutator allocated. Here a DUP node is the sharing, a SUP is the other half of a copy, and a rewrite eliminates nodes instead of overwriting them. A lambda or an applied expression can therefore be duplicated by a rule, and erasure is a walk over the discarded term rather than the job of a tracing collector. There is no stack of continuation frames: the visit stack and the bag record search, not control.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`. Never edit one by hand. From the repository root:

```
for d in distilled/hvm/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-29 | The agent that wrote the entry (self review, no independent reviewer) | The HVM source files listed above, at the pinned commit, plus `app.rs` and `dup.rs` from the default branch | Every rule was checked against the corresponding HVM rule, and the reducer against the visit and apply loops in `reducer.rs`. The differences listed above were checked against the source, not against a running HVM. The parts listed as not read were not checked. An independent review is still open |

The dumps are printed with `stderr` only. Every side-effecting call in `main.c` is its own statement, so the dumps from `gcc` and from `clang` are byte-identical; `scripts/check-entry.sh` builds with both.