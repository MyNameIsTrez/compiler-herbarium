# racket

A cut-down hygienic macro expander after Matthew Flatt's "Binding as Sets of Scopes" and the expander in `racket/src/expander`: an identifier is a symbol plus a set of scopes, a binding is keyed by the symbol and its scopes, and a reference resolves to the binding whose scope set is the largest subset of the reference's own. Macros are applied by flipping a fresh introduction scope on the use and on the result, which is what keeps a macro's binding from capturing a user's identifier.

## The idea

- **Syntax objects, not trees.** A syntax object is an identifier, a number, a string or a list of syntax objects. An identifier carries its name and a scope set, so the same symbol can mean different things in different places. `stage_syntax` adds the module scope, 0, to everything, the way a reader attaches the module context to a module body.
- **A binding table keyed by symbol and scopes.** Core forms and primitives are bound at `{0}`. A binding form adds a fresh scope to the binder and to the parts of the body where the binder is in scope, then registers the binder at that scope set. `let` does not add the scope to its right-hand side; `letrec` does, and a lambda adds one scope to its parameters and body.
- **Resolution takes the largest subset.** Every binding of the symbol whose scope set is a subset of the reference's is a candidate. A candidate is maximal when no other candidate has a strictly larger scope set that still fits. One maximal candidate resolves; none is an unbound identifier; two or more is an ambiguity, because no binding is more specific than the rest. `ambiguous` is the example that reaches that error, and `unbound` the other.
- **A macro application flips an introduction scope.** Following `apply-transformer`, the expander makes a fresh scope `i`, flips it on the whole use (`flip-scope` both adds and removes, so every identifier in the use gains `i`), instantiates the template with the argument syntax, and flips `i` on the result. Arguments lose the scope they never had, while identifiers that come from the template keep it. The macro's own binder and the user's `tmp` then have incomparable scope sets and cannot capture each other, which is what `hygiene` shows.
- **The unhygienic variant copies the use-site context.** `anaphoric` has a second macro whose introduced identifiers take the scopes of the use form's head, the way a `datum->syntax` transformer does. Its `it` binder then has exactly the user's `it` scopes plus the new `let` scope, so it is the largest subset for the body's `it` and captures it. The hygienic macro in the same program does not.
- **A template without an introduction scope can be ambiguous.** `plain` is a deliberate third mode: the template keeps its definition-site scopes and no `i` is flipped. The introduced `tmp` gets the new `let` scope, the use-site `tmp` keeps the user's scope, and a reference inside both carries both. Neither candidate contains the other, so the reference is ambiguous instead of captured.
- **Expansion is a left-to-right walk.** A `define-syntax` in head position registers a macro; a macro or core form in head position is expanded, and everything else is an application. Every identifier in an expression position is carried into the core tree unresolved. The program is a sequence of top-level forms, not Racket's recursive definition context, so a macro has to be defined before it is used.
- **Resolution closes the table, then the tree runs.** Once expansion is finished, `stage_resolve` resolves every remaining identifier against the finished table and prints the binding it found. `stage_run` walks the core tree with an environment of binding-indexed cells: closures capture the chain, `letrec` patches its cell after the right-hand side is evaluated.

The entry is checked against the nine programs in [`examples/`](examples/). The syntax objects after each step, the binding table, the expansion trace, the core tree before and after resolution, and the run are in `dumps/<example>/stages.txt`.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_syntax` | Adds the module scope 0 to every identifier and prints the program as syntax objects |
| `stage_expand` | Prints the initial binding table, then expands the program left to right: resolves heads, flips an introduction scope for a hygienic macro, copies the use-site context for the unhygienic one, and records each binder in the table before printing the core tree |
| `stage_resolve` | Resolves every identifier in the core tree against the finished binding table, reporting an unbound or ambiguous reference, and prints the tree with binding numbers |
| `stage_run` | Evaluates the core tree with closures and an environment chain and prints the program's output |

## What it leaves out

No reader and no modules: the examples are built as syntax objects in C, there is one module scope, and no `require`, phases, nested modules or forward references. No `syntax-case`: a macro has a fixed list of positional pattern variables and one template, selected by a small mode tag. The input flip and the result flip are the real ones, but there is one introduction scope per application and no per-argument use-site scope allocation, no `syntax-local-introduce`, no `quote-syntax` scope pruning, and no certificates in the binding table. A binding form's scopes are added by this entry's own `lambda`, `let` and `letrec` handlers rather than by the real expander's binding-form dispatch.

The core language is `lambda` (one or two parameters in the examples), `if`, single-binding `let` and `letrec`, `begin`, application, integer and string constants, and the primitives `print`, `+`, `-`, `*` and `<`. There is no `set!`, no `quote`, no structs, no multiple values, no tail-call requirement and no garbage collector: everything lives in static arenas. The evaluator is a tree walker, not Racket's compiler and virtual machine, and the real expander's error continuation is reduced to printing the reason to stderr.

An ambiguous or unbound reference ends the run with no output and status 0, where Racket reports a compile-time error and does not run the program.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the source at the pinned commit, which files were read and which were not, the stage mapping, and the deliberate deviations.