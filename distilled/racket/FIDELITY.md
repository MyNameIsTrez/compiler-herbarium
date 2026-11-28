# Fidelity: racket

Real design being mimicked: hygienic macro expansion by scope sets, as described by Matthew Flatt in "Binding as Sets of Scopes" (POPL 2016, extended version) and as implemented by the macro expander of Racket, `racket/src/expander`.

Reference material used:

- Paper: Matthew Flatt, "Binding as Sets of Scopes", POPL 2016. The extended version from the PLT site was read in full for sections 2 (scope sets, bindings, binding forms, use-site scopes, ambiguity), 3.1 and 3.2, section 5 (the expansion model) and section 6 (hygiene). Not read: the remaining sections and appendices.
- Source: [racket/racket](https://github.com/racket/racket) at commit `66decd291a3a5c76675a590646140e4e8a0bcffa`. Files read in part:
  - `racket/src/expander/expand/main.rkt`: `apply-transformer` (line 374) and the introduction scope it makes (`new-scope 'macro'`, `flip-scope` on the input at 381, on the result at 397), `apply-transformer-in-context` (410), `maybe-create-use-site-scope` (451) and the use-site scopes it passes to the transformer, plus the dispatch on macro and identifier forms around line 505.
  - `racket/src/expander/expand/expr.rkt`: the binding forms, where `add-scope` is applied to the formals and the bodies (lines 53 and 55) and to the binder and right-hand side of `letrec` and friends (142 to 214).
  - `racket/src/expander/syntax/scope.rkt`: `flip-scope` (644), and `resolve` (1029) with its candidate scan and accumulation of incomparable scope sets.
  - `racket/src/expander/common/scope-set.rkt`: `scope-set-max` (156) and `scope-set-subset?` (229).
  - `racket/src/expander/syntax/binding-table.rkt`: `binding-table-add` (117), which keys bindings by symbol, then by scope set.
- Not read: the rest of the expander (the module and phase system, the `syntax-case` pattern compiler and transformer protocol, `syntax-local-*`, scope serialization), the reader, and the compiler and virtual machine under `racket/src/`.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_syntax` | Reading a module body into syntax objects, and the module scope | `syntax/scope.rkt` for `add-scope`, and the reader (not read) | Every identifier is a symbol plus a scope set, and the whole program gets the module scope 0 before expansion | There is no reader and no module resolver. One module scope, one top-level sequence, no `require`, no phases, no nested modules |
| `stage_expand` | `apply-transformer`, the binding forms, and the recursive expansion of a module body | `apply-transformer` and the use-site scope functions in `expand/main.rkt`; `add-scope` calls in `expand/expr.rkt`; `binding-table-add` in `syntax/binding-table.rkt` | The introduction scope is created per macro application and flipped on the use and on the result, exactly in that order. Arguments keep the scopes they came with. A binding form adds a fresh scope to the binder and to the body, and `letrec` adds it to the right-hand side too. Binders are registered in a table keyed by symbol and scope set. A macro-introduced binder and the user's binder of the same name do not capture each other | The macro shape is reduced to positional pattern variables and one template. The `plain` mode has no counterpart: it applies a template with definition-site scopes and no introduction scope, to show what the resolution rule does when scope sets are incomparable. The unhygienic mode copies the use form's head scopes onto introduced identifiers, standing in for `datum->syntax`; the real expander creates use-site scopes per argument only when a transformer needs them, and also handles `syntax-local-introduce`, `quote-syntax` pruning and certificates. The top-level forms are expanded left to right, not as Racket's recursive definition context, so a macro definition has to appear before its use |
| `stage_resolve` | `resolve` | `syntax/scope.rkt` 1029 to about 1105, with `scope-set-subset?` and `scope-set-max` from `common/scope-set.rkt` | Every reference is resolved against the finished table. Candidates are the bindings of the symbol whose scope set is a subset of the reference's; a candidate is maximal when no other candidate's scope set strictly contains it; one maximal candidate resolves, none is unbound, and more than one is an ambiguous reference, printed with both candidates | No phases, multi-scopes, cache, certificates or bulk bindings. The entry relies on every binder getting a fresh scope, so no two bindings of a symbol ever share a key and the replace-on-equal-key behavior of `binding-table-add` never comes up. An ambiguity or an unbound identifier ends the run with status 0 instead of raising a compile-time error |
| `stage_run` | Compiling and running the expanded program | Not in the expander; the real pipeline continues in the compiler and VM | A tree walker over the core tree with closures and a chain of binding-indexed cells, so that recursive definitions and higher-order calls work | Racket compiles the fully expanded program to bytecode or machine code. This entry has a tiny core language and no garbage collector, no tail calls and no continuations |

## Deliberate deviations

- The examples are syntax objects built in C. There is no reader, no module body and no source locations.
- A macro is one rule with a fixed number of positional pattern variables. There is no `syntax-case`, no ellipsis, no literal matching, no guards, no `syntax-rules` hygiene computation beyond the scope flip, and no transformer written in Racket.
- The `plain` mode is an exhibit, not a Racket mode. The real `apply-transformer` always creates and flips an introduction scope. Applying a template without one is how a non-hygienic expander behaves, and here it produces an ambiguous reference because the introduced binder and the use-site binder have incomparable scope sets. In Racket, a deliberately unhygienic macro is written with `datum->syntax`, which gives it the use-site context and lets it capture, as the `anaphoric` example's second macro does.
- The unhygienic mode copies all scopes of the use form's head onto every introduced identifier. The real expander allocates use-site scopes around the arguments and uses them only where a binding form demands it, and the transformer chooses the context with `datum->syntax`.
- The binding table is a flat array scanned linearly. It has no per-symbol hash, no phases, no bulk bindings, no certificates and no resolution cache. Every binder is registered at a fresh scope set, so the table never needs to replace an entry with an equal key, which `binding-table-add` would do.
- A binding form is this entry's own `lambda`, `let` or `letrec` handler, with at most two parameters and one binding. The real expander dispatches on the binding form's core or macro binding and `add-scope`s the formals and bodies there.
- The core language is `lambda`, `if`, single-binding `let` and `letrec`, `begin`, application, integers, strings and five primitives. There is no `set!`, `quote`, `define`, `struct`, multiple values or exception handling.
- An unbound or ambiguous reference prints the reason and stops with status 0. Racket reports a compile-time error and runs nothing.
- The run stage is a tree-walking interpreter. Racket's expander hands its output to a compiler and a virtual machine, which this entry does not model.

## Comparison with the real compiler

Racket is not installed on the machine this entry was written on, so no `raco expand` or `racket -e` run was made. What was compared is the source at the pinned commit and the paper: the creation of the introduction scope and its two flips in `apply-transformer`, the order in which a binding form adds its scope to the binder and the body, the subset and maximum operations of the scope-set library, the candidate scan in `resolve` that accumulates incomparable scope sets, and the binding table's symbol-then-scope-set key. The dumps of `hygiene` show the same arithmetic the paper describes: the argument `tmp{0,1}` comes back from the flips with its own scope, while the template's `tmp` has `{0,2}` and then `{0,2,3}` inside the macro's `let`, so the reference to the argument resolves to the user's binding. The dumps of `anaphoric` show the capture that the use-site context produces, and the dumps of `ambiguous` show two maximal candidates, which is the situation `resolve` reports as ambiguous.

The five conventional examples (`hello`, `arithmetic`, `branch`, `call`, `loop`) only exercise resolution and the evaluator; `hygiene`, `anaphoric`, `ambiguous` and `unbound` are the four that exercise the expander itself.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`. The two examples whose expansion is rejected (`ambiguous` and `unbound`) have a `program.lua` that only documents the expected empty output. From the repository root:

```
for d in distilled/racket/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-28 | The agent that wrote the entry (self review, no independent reviewer) | The paper, the source files listed above at the pinned commit, and the dumps in `dumps/` | The two scope flips and the binding-form scopes were read against `apply-transformer` and `expr.rkt`, and the maximal-subset rule against `resolve` and the paper. Each example was traced by hand through the dumps, and every `lua5.4 program.lua` was diffed against its `expected.txt`. No run of the real Racket expander was made, and the parts listed as not read were not checked. An independent review is still open |

## Determinism

The dumps are byte-identical between gcc and clang. Nothing in a dump depends on allocation order, pointer values or the order of evaluation: scopes are numbered in allocation order, scope sets print as sorted bits, every array is filled in source order, and no two side-effecting calls ever share an argument list, a declaration list, an initializer list or the operands of one operator. All objects live in static arenas, which also keeps the sanitizers from reporting leaks.