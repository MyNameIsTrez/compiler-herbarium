# hvm

A cut-down version of HVM, the Higher-order Virtual Machine: a program is an interaction net of APP, LAM, DUP, SUP, OP2 and function nodes, reduced by rewrites that each look at one wire, from a visit stack and a bag of redexes. A label on a DUP node is what makes sharing explicit.

## The idea

- **A node has one principal port.** An APP, a LAM, a DUP, a SUP, an OP2 and a function each have one principal port and a few auxiliary ports. A wire joins two ports, and a pair of principal ports facing each other on one wire is a redex. The root node says which wire the program's result flows out of.
- **Every rule is local.** `APP-LAM` substitutes an argument into a lambda. `DUP-LAM` copies a lambda by copying its body and putting the binder in a SUP. `DUP-SUP` cancels a DUP against a SUP. `DUP-VAL` copies a number or a string. `DUP-NODE` pushes a DUP through an APP, an OP2 or a function, one new DUP per auxiliary port. `OP2-NUM`, `FUN-IF` and `ERA-X` compute, choose a branch, and erase. `REF-DEF` inlines a call. Each rule rewrites the two nodes at the ends of one wire and leaves the rest of the net alone.
- **The order does not decide the result.** The rules are confluent: where two of them overlap, either order ends at the same net. The reducer therefore just takes any redex it can find.
- **A DUP is sharing, a SUP is its other half.** A variable used twice is one DUP node whose two outputs carry the same label. When such an output meets a constructor, `DUP-NODE` copies the constructor and puts a DUP on each field, which is how a duplicated expression becomes two cheaper expressions. When the copies meet a SUP with the same label, `DUP-SUP` cancels them and the sharing disappears. The label is carried on every copy, so in HVM it is what stops a DUP from cancelling against an unrelated SUP; this entry copies the label but does not compare it, and relies on each example having one fan-out (see the deviations).
- **Erasure is a walk, not a collector.** There is no garbage collector. A node is freed when a rule consumes it, and when a rule discards a subterm the term is walked once and freed. A wire with no producer, such as a DUP output, takes an ERA so that the term arriving there later is erased too.
- **A call copies its definition.** A recursive function is a named body. Each call makes a fresh copy of that body and splits the argument wire for the uses of the parameter, the way HVM's rulebook inserts a DUP for a variable that is used more than once and allocates a rule's right-hand side afresh on every application. There is no Y combinator and no update frame.
- **The reducer is HVM's, run with one thread.** HVM's single loop drives the visit, apply, blink and steal states; with one worker it never steals, so only the visit stack and the bag are in play. A visit stack holds the nodes still to look at, and a bag holds the redexes waiting to fire. Visiting a node either puts it in the bag or visits its children; after a rewrite, every node on a wire the rewrite touched is visited again. The dumps print the visit stack and the bag after every rewrite, so the search order is visible.
- **Readback.** The normal form is read back to a term. These examples all end at `(print v)` with `v` a number or a string, which is the shape the reader handles.

## How it differs from GHC and from egglog

GHC evaluates a closure to weak head normal form: a thunk is overwritten with its value by an update frame, and sharing lives in the heap objects the mutator allocated. HVM has no thunks and no update frames. Sharing is a DUP node in the net, so a lambda or an application can be copied, not only a value, and reduction is a set of local interactions rather than a machine that enters closures. Since the net itself is the program, erasure needs no tracing collector.

egglog saturates an e-graph with equalities and rebuilds congruence classes until no rule fires, then extracts a cheapest term. HVM consumes its net: each rewrite removes the nodes it matched, and reduction stops when no principal ports face. A DUP label looks like an e-class id, but it is not one: it only decides which DUPs and SUPers may cancel, and nothing is ever extracted.

| Example | What it exercises |
|---------|-------------------|
| `hello` | An ignored lambda argument, erased by `ERA-X` |
| `arithmetic` | A chain of `OP2-NUM` rewrites on constants |
| `branch` | `FUN-IF` with a strict condition and one branch erased |
| `call` | Recursive `fact` through `REF-DEF`, with DUPs splitting the three uses of `n` |
| `loop` | Recursive `sum`, with more calls and erasures |
| `annihilate` | `DUP-LAM` copies the identity function, then `DUP-SUP` cancels the copies |
| `share` | `DUP-NODE` and `DUP-VAL` fan one arithmetic expression out to two uses |

The entry is checked against the programs in [`examples/`](examples/). The net after building, every rewrite with the stack and the bag, the normal-form net and the read-back term are in `dumps/<example>/stages.txt`.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_net` | Builds the net, prints its nodes, ports and wires, and the initial redex bag |
| `stage_reduce` | Fires redexes from the visit stack and the bag, and prints each rewrite |
| `stage_normal` | Prints the normal-form net, its node count and the maximum bag size |
| `stage_readback` | Reads the normal form back to a term |
| `stage_run` | Prints the result and the counters |

## What it leaves out

No lexer or parser: the examples build their terms directly. No APP-SUP rule, no label comparison in `DUP-SUP` (so no commuting case for a DUP and a SUP), no `DUP-ERA`, and `DUP-NODE` covers only APP, OP2 and FUN rather than every constructor. HVM's `collect` has no counterpart to `ERA-X`: erasure happens inside `collect` itself, so this entry's eraser rule is its own. Erasure walks numbers, strings, erasers, APP, OP2, SUP and function nodes, and frees a lambda, a DUP or a reference without following its children. Readback handles only the shapes the examples reach. There is one thread, no atomics and no tagged 64-bit words; a wire is a union-find class of port slots instead, and the re-visit after a rewrite has no counterpart in HVM.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to HVM's source, which files were read and which were not, and what was dropped.