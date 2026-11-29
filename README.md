# compiler-herbarium

A collection of heavily cut-down compilers and interpreters, each written from scratch to mimic the design of a well-known real one. Think of it as Rosetta Code for compiler architecture: one small family of tasks, many implementations, laid out so you can compare them side by side. It is also a taxonomy of compilers and interpreters: the map below classifies every design by its pipeline and by how it runs the program: interpreted, compiled ahead of time, compiled while running, or only analyzed.

The repo is meant as a learning resource for people, and as a reference that LLMs can read when researching new ways to do compilation.

![The design space of the entries: what sits between the source and execution, against how the program is run (interpreted, compiled ahead of time, compiled while running, or only analyzed). Filled dots are finished distilled entries, and amber diamonds are original entries.](design-space.svg)

The map shows where each design sits, and where nothing sits yet. Finished entries are filled dots. The placement is a judgement call, and `scripts/check-map.sh` checks only that every entry is on it.

An empty cell and a crossed out cell mean different things. An empty cell has no entry yet: a design could sit there, and one may be added later, so emptiness is not a verdict on the design. A crossed out cell is one this repo has ruled out for good, because no entry can sit there at all: analysis with nothing in between, since there is no representation to analyze, and analysis over a tree, since type checkers, linters and similar source checks are front-end work that this repo leaves out (the same reason Idris 2 is declined).

**What the map does not show.** It places a design by its pipeline, so some properties are invisible on it:

- *Compilers derived from an interpreter.* `luajit-remake`, PyPy and Truffle get their compiler from an interpreter (stencils, meta-tracing, partial evaluation), and sit next to designs that were written by hand.
- *Memory management.* The reference counting of Lean 4 is part of its IR, but no axis shows it.
- *Specialization and compile-time execution.* Julia's type specialization and Zig's comptime are not a point on the when-is-machine-code-made axis.
- *Several IRs at once.* `gcc` and MLIR pass through more than one IR, and sit where their middle IR does. So does CIR, which is a nested-region IR before it is a CFG.
- *Tools about compilers.* Verifiers and superoptimizers of rewrite rules analyze the compiler, not a program, so they have no cell (see [DECLINED.md](DECLINED.md)). A superoptimizer that is given a function and emits code for it is a compiler, but its input is not a program, so it has its own column, "search over candidate programs", and its examples are functions (kernels) instead of programs. What sits between the source and the code is a proposer of candidate programs and an oracle that judges them.

**One goal of this repository is to fill out this map.** Think of it as a bingo board: each cell is a combination of what sits between the source and execution and how the program is run (interpreted, compiled ahead of time, compiled while running, or only analyzed), and the aim is for every cell that a real compiler occupies to hold a distilled entry. A distilled entry comes first, because it is checked against real source. Where a cell is empty and a search finds no open-source compiler or interpreter that sits there, the repo adds an `original/` entry instead, shown as an amber diamond, so the board is covered by designs that are at least tried out. A few cells are crossed out because no design can sit there: the cell either cannot hold one or holds only front-end work. The paragraph above the map gives the one-line reason for each, and an uncrossed empty cell carries no such claim.

It holds two kinds of entries, kept in separate directories:

- `distilled/` holds toy versions of existing, open-source compilers and interpreters.
- `original/` holds new compilers produced by this repo that are not purely distilled versions of an existing design, such as a hybrid of two designs or a new idea tried on the same tasks.

## Why this repo exists

Real compilers are some of the largest and most carefully engineered programs there are. Clang and GCC are millions of lines. LuaJIT is small by comparison, but dense. The ideas that make each design what it is are buried in that code, which makes them hard to learn and almost impossible to combine. This repo pulls each design down to the part that makes it distinctive, in a single file that takes a second to build, and runs every design on the same programs.

Every entry keeps only what is interesting about its design, and leaves out the rest. That is why there is no tokenizer or parser: the examples are hardcoded in the form the design starts from. It is also why the entries leave out the optimizations that nearly every compiler has, such as generic constant folding, dead code elimination and common subexpression elimination, unless the design is built around them (Sea of Nodes is built around global value numbering and peepholes, so its entry has them). The goal is for each toy compiler to boil down to the essence that makes it worth studying when designing a new compiler.

That is useful in a few ways:

- **Learning.** You can read how a Sea of Nodes graph is built, how GCC lowers from GIMPLE to RTL, or how LuaJIT records a trace, in a few hundred lines. The committed dumps show the program after every stage, so you can follow the transformation without running anything.
- **Comparison.** Most entries start from the same five examples, so the designs can be diffed side by side: what the IR looks like, which stages exist, how many instructions come out. [COMPARISONS.md](COMPARISONS.md) reads a few of those choices across entries: where a value becomes a register, how an analysis stops, the same loop in six IRs, where a type fact comes from, and where a captured variable lives.
- **Grounding for LLMs.** A model asked about a compiler design usually answers from memory, and memory is unreliable for details. Each distilled entry is runnable code that is checked against the real source, first by the agent that wrote it and then by an independent review, so a model can read the real thing instead of guessing.
- **A map to the real thing.** An entry is a starting point, not a substitute for the compiler it mimics. Each `FIDELITY.md` names the real source at a pinned commit or tag, says which parts were read and which were not, lists what the entry dropped or simplified, and records both reviews. A person or an LLM weighing several designs can compare the entries first, then clone the real compiler at that commit and read the dropped part when one of the designs looks right.
- **A testbed for new compiler designs.** This is the main reason the repo is shaped the way it is. Once a handful of designs exist in the same small, uniform form, a person or an LLM can invent a new paradigm by combining pieces of them, such as the graph IR of one with the trace recording of another, or by implementing an idea from a recent research paper. The result lives in `original/`, starts from a working baseline, and must pass the same examples, the same sanitizer builds and the same 100% coverage rule as everything else. The cost of an experiment is a few hundred lines of C and a few seconds, and a broken one fails loudly instead of quietly producing wrong output.

The repo is a set of specimens and a workbench, not a benchmark and not a production toolchain.

[`DECLINED.md`](DECLINED.md) is the list of designs this repo read and turned down, with the source that was read and the reason, so the same idea is not researched twice.

## The idea

Every entry has its own `examples/` directory with the tiny inputs it is run on. Most entries compile (or interpret) the same conventional five programs, from hello world up to a recursive function, each defined by a short Lua program and its exact expected output. The entries do not parse those programs, each hardcodes its own translation, and some entries take other inputs (a function to superoptimize, a set of facts), so the examples are not meant to be the same across entries. An example, as a Lua program:

```lua
print("Hello, world!")
```

There is no tokenizer and no parser. Each entry starts from a hardcoded data structure in the form its real counterpart would use internally, such as a Sea of Nodes graph, an SSA control flow graph or a bytecode prototype. From there it runs the stages that are characteristic of the design and produces either machine code or a running interpreter loop.

What distinguishes the designs lives in the middle of the pipeline, so each entry **dumps its intermediate form after every stage**. The dumps are the main output. Reading them in order shows how a design thinks, and diffing them across entries shows where the designs differ.

## Language and platform

Every compiler and interpreter in this repo is written in C17, so differences between entries come from the design rather than from the implementation language.

Every entry is a single, self-contained `main.c`. There are no shared C files and no headers, so each entry can be read, copied or fed to an LLM on its own. Small helpers such as the `mmap` code runner are deliberately duplicated in each entry. The only dependencies are libc and Linux.

Every entry builds with a single command, and this works for all of them:

```
gcc distilled/<compiler>/main.c
gcc original/<compiler>/main.c
```

This repo is Linux only. Entries may rely on Linux system calls and Linux-specific memory mapping, and no effort is made to support other operating systems.

## What earns an entry

An entry is a compiler design, not a language. The test behind every rule below is whether reading the entry could help someone write a better compiler or interpreter: faster output, faster compilation, fewer bugs or more features. It needs at least one of these:

- a distinct IR or program representation (Sea of Nodes, a CFG of basic blocks, a typed AST walked directly),
- a distinct execution model (a trace JIT, copy-and-patch, a stack machine with no register allocator), or
- semantic machinery that the compiler itself carries out (compile-time evaluation, borrow checking, lazy evaluation).

A language that only differs in surface syntax does not qualify, such as brainfuck, whose compiler is a table. Nor does a compiler that is a thin layer over an existing back end: its back end would repeat `distilled/clang`, and its front end is the part this repo leaves out. A design whose middle IR is the interesting part does qualify, even if LLVM comes last. Declined candidates are recorded in [DECLINED.md](DECLINED.md).

## Real compilers

These are the entries in `distilled/`, each a toy version of a real compiler or interpreter.

The Lines of C column is `cloc`'s count of code lines in the entry's `main.c`, without blanks and comments. `scripts/check-cloc.sh` checks it and `scripts/check-cloc.sh --update` rewrites it.

The Kind column says whether the real design is a compiler, an interpreter or an analysis (a tool that produces facts about a program and no program). A design that compiles to bytecode and then runs it, like CPython, is an interpreter.

The JIT column says whether the real design compiles code to machine code while the program is running (✅), as opposed to doing so ahead of time or never (❌). It is 🟡 when the answer depends on how the design is used, for example an IR that real systems use in both JIT and ahead-of-time compilers.

| Entry | Lines of C | Mimics | Kind | JIT | What it shows |
|-------|-----------:|--------|------|:---:|---------------------|
| [`distilled/bulfinch`](distilled/bulfinch/) | 1362 | Bulfinch | Compiler | ❌ | Destination-passing code generation: each expression writes to a register its parent chose, `DISCARD` drops subtrees, every local is reserved before temporaries so an argument may declare one, and a call's callee and arguments share one frame window |
| [`distilled/c--`](distilled/c--/) | 1721 | C--, the portable assembly language | Compiler | ❌ | Stack maps as the run-time interface: typed locals placed in registers or frame slots, frame data at every stopping point, a runtime that walks the activations at a collection, and `cut to` destroying the younger ones |
| [`distilled/chibicc`](distilled/chibicc/) | 987 | chibicc, a small C compiler | Compiler | ❌ | An AST walked by a code generator that emits assembly per node with a stack machine, the opposite end of the design space from the IR-based entries |
| [`distilled/cir`](distilled/cir/) | 2524 | ClangIR (CIR) | Compiler | ❌ | A typed structured IR with nested if, loop, switch and cleanup regions, flattened to a CFG with one shared cleanup destination, after a late x86-64 SysV eightbyte ABI pass |
| [`distilled/clang`](distilled/clang/) | 1745 | Clang and LLVM | Compiler | ❌ | AST-free lowering to SSA, mem2reg style cleanup, instruction selection, register allocation |
| [`distilled/clox`](distilled/clox/) | 899 | The bytecode interpreter of Crafting Interpreters | Interpreter | ❌ | A single-pass Pratt compiler that emits stack bytecode with no AST, locals as stack slots, and closures whose upvalues point into the stack until they are closed |
| [`distilled/cpython`](distilled/cpython/) | 1158 | CPython | Interpreter | 🟡 | The compile pipeline from AST to a CFG of basic blocks to bytecode, and the eval loop. The entry has no JIT: real CPython has an optional, experimental one (hence 🟡), and none of its code was read or copied |
| [`distilled/cpython-jit`](distilled/cpython-jit/) | 1541 | CPython's tier-two JIT | Interpreter | ✅ | A hot bytecode path recorded as a linear uop trace, a symbol lattice that shares facts between the stack and the locals and rewrites proved guards to `_NOP`, the int and float binary uops chosen from the facts, a depth-indexed two-entry cache with spills and reloads, and a uop interpreter that exits to the bytecode interpreter |
| [`distilled/cranelift`](distilled/cranelift/) | 1661 | Cranelift (the aegraph middle end) | Compiler | ❌ | An acyclic e-graph: pure nodes leave the CFG layout, a scoped GVN map over the dominator tree deduplicates them and directional rules add union-node representations, cost extraction picks one, and elaboration puts the chosen nodes back under their dominators |
| [`distilled/dialyzer`](distilled/dialyzer/) | 1186 | Dialyzer, the success-typing analysis of Erlang/OTP | Analysis | ❌ | Success typings over the call graph: a call argument is met with the callee's inferred domain, a function's domain is the union over its clauses of what their patterns and bodies demand, the call graph's SCCs are solved callees first until a round changes nothing, and a call whose argument type meets the domain at `none()` is warned about |
| [`distilled/ebpf-verifier`](distilled/ebpf-verifier/) | 1185 | The abstract interpreter of the Linux eBPF verifier | Analysis | ❌ | Every register holds known bits (`tnum`) and a circular range (`cnum`) that refine each other, a conditional jump follows both paths and narrows the registers on each, a state covered by a saved one ends its path, and a backward walk over the path marks only the registers that mattered as precise so that pruning succeeds |
| [`distilled/egglog`](distilled/egglog/) | 1352 | egglog, equality saturation with Datalog rules | Analysis | ❌ | Equality saturation as Datalog: e-nodes are table rows, rewrites are rules that union e-classes, a union-find rebuild closes congruence, a function's `:merge` analysis feeds the rewrites, and cost-based extraction picks the cheapest term |
| [`distilled/flambda2`](distilled/flambda2/) | 1572 | Flambda2, the CPS middle end of OCaml | Compiler | ❌ | A CPS term with no nesting, so inlining means splicing a block into a hole, and one traversal run to a fixpoint: downwards it propagates constants, folds arithmetic and picks the arm of a known switch, upwards it rebuilds and inlines a small function or a linear continuation, drops dead lets, continuations and unread continuation parameters, and logs the rule it used at every call |
| [`distilled/forth`](distilled/forth/) | 825 | jonesforth, Richard W.M. Jones's indirect-threaded Forth | Compiler | ❌ | One dictionary of words for both the compiler and the run time: a colon word is a thread of code-field addresses, NEXT goes through the code field, and `:`, `;` and a prelude of immediate words such as IF and UNTIL extend the compiler from inside the language, with a user immediate word and CREATE/DOES> defining words |
| [`distilled/gcc`](distilled/gcc/) | 1750 | GCC | Compiler | ❌ | GENERIC to GIMPLE to SSA to RTL, with PHI placement, out-of-SSA partitions, combine and a graph-coloring register allocator with copy preferences |
| [`distilled/ghc`](distilled/ghc/) | 704 | GHC (the STG language and its machine) | Compiler | ❌ | Lazy evaluation: closures that are functions, thunks or join points, thunks overwritten with their value by update frames, and a machine whose only stack frames are case continuations and updates |
| [`distilled/globalisel`](distilled/globalisel/) | 1236 | LLVM GlobalISel | Compiler | ❌ | Generic machine IR legalized by a rule table with widen, lower and libcall actions, then Fast and Greedy register bank selection over the same IR, then a table selector to an interpreted target |
| [`distilled/go`](distilled/go/) | 989 | The escape analysis of the Go compiler | Analysis | ❌ | Stack or heap decided by a graph of locations with edges weighted by dereferences minus address-ofs, solved from every root, with parameter tags carried from callees to callers |
| [`distilled/go-prove`](distilled/go-prove/) | 1756 | The `prove` pass of the Go compiler | Analysis | ❌ | Facts walked down the dominator tree with a checkpoint and a restore instead of a join and a fixpoint, two interval domains and two order posets per value, impossible edges removed, and the checks they guarded folded to constants |
| [`distilled/go-ssa`](distilled/go-ssa/) | 1141 | The register allocator of the Go compiler | Compiler | ❌ | One greedy pass over the whole function that evicts the value used farthest away, spills placed afterwards in the dominator tree, and copies added on the merge edges |
| [`distilled/go-ssa-interp`](distilled/go-ssa-interp/) | 794 | The SSA interpreter of golang.org/x/tools | Interpreter | ❌ | SSA executed directly with no lowering: a boxed cell per value, a frame per call, and phi nodes run as a parallel copy through a temporary array at each block entry |
| [`distilled/gso`](distilled/gso/) | 360 | The GNU superoptimizer | Compiler | ❌ | Exhaustive iterative-deepening search for the shortest instruction sequence of a function, over an ISA with a carry flag, tested against the function as an oracle |
| [`distilled/halide`](distilled/halide/) | 957 | Halide | Compiler | ❌ | A schedule kept apart from the algorithm: split, reorder and fuse decide the loop nest and the buffer of each stage, bounds inference walks backwards from the output region through stencil offsets and split rounding, and the nests are interpreted stage by stage |
| [`distilled/hvm`](distilled/hvm/) | 1061 | HVM, the Higher-order Virtual Machine | Interpreter | ❌ | Interaction nets reduced by local rewrites: a principal port per node, a DUP label that makes sharing explicit, a visit stack and a redex bag instead of a control stack, and erasure as a walk rather than a collector |
| [`distilled/jlox`](distilled/jlox/) | 703 | The tree-walking interpreter of Crafting Interpreters | Interpreter | ❌ | A resolver that binds each variable use to a scope distance before the program runs, and a tree walker over a chain of environments with closures |
| [`distilled/julia`](distilled/julia/) | 1290 | Julia | Compiler | ❌ | Abstract interpretation of a CFG to a fixpoint over a type lattice of concrete types, unions, constants and conditional refinements, where a method is specialized once per argument type tuple and a new method definition bumps the world age and invalidates what it captures |
| [`distilled/kanren`](distilled/kanren/) | 1365 | miniKanren | Interpreter | ❌ | Relations as goals over a lazy stream of substitutions: `mplus` and `bind` with delays interleave the branches so a recursive relation that never terminates cannot starve its sibling, bindings are prepended so a failed branch needs no trail, and reification names the unbound variables |
| [`distilled/lean`](distilled/lean/) | 1342 | The reference counting passes of the Lean 4 compiler | Compiler | ❌ | Reset and reuse turn a dead constructor into an in-place update when the cell is not shared, borrowed parameters are inferred by a fixpoint, and inc and dec are placed by a backward liveness walk that treats projections of a live object as free borrows |
| [`distilled/luac`](distilled/luac/) | 2693 | The compiler of PUC Lua 5.4 | Compiler | ❌ | Expressions as descriptors carried down the tree: register allocation by expression descent with a free-register stack, constants folded on the way up, conditions as jump lists patched later, multiple results and a trailing call, and real Lua 5.4 instruction words |
| [`distilled/luajc`](distilled/luajc/) | 1329 | LuaJ luajc | Compiler | ❌ | Register bytecode rebuilt into variables and phis, trivial phis removed, captured locals copied or shared, and a stack code with a slot per variable run on a small machine |
| [`distilled/luajit`](distilled/luajit/) | 756 | LuaJIT | Interpreter | ✅ | A tracing JIT: a hot loop is recorded into SSA IR with guards and snapshots, unrolled by copy-substitution with PHIs, and assembled backwards with register allocation. Only the `loop` example makes a trace. |
| [`distilled/luajit-interpreter`](distilled/luajit-interpreter/) | 948 | LuaJIT | Interpreter | ✅ | The assembler interpreter as x86-64 machine code generated at startup: pinned registers, dispatch at the end of every handler, tables as the mode switch, hot counters, a recording hook, and an exit handler. The hot loop of `loop` gets a template trace. |
| [`distilled/luajit-remake`](distilled/luajit-remake/) | 407 | LuaJIT Remake and Deegen | Interpreter | ✅ | A copy-and-patch baseline JIT: stencils with holes, copied and patched per bytecode, with the jump to the next bytecode cut off. The entry has only the JIT, not the interpreter that the real VM tiers up from |
| [`distilled/luau`](distilled/luau/) | 1647 | Luau | Compiler | ✅ | Bytecode that carries source type annotations, a register-tag analysis over basic blocks, and an IR over VM stack slots whose `CHECK_TAG` guards fall back to the bytecode interpreter; constant propagation over block chains, dead store marking, and an IR interpreter |
| [`distilled/maglev`](distilled/maglev/) | 1662 | V8 Maglev | Compiler | ❌ | A bytecode prepass finds blocks, branch targets and loop headers, one forward abstract interpretation builds SSA with loop phis created before the body, Smi feedback becomes an int32 node behind a check whose deopt frame resumes the bytecode interpreter, and one forward walk allocates four registers and spills the oldest value |
| [`distilled/match`](distilled/match/) | 1538 | Maranget's pattern-match compiler and OCaml's `lambda/matching.ml` | Compiler | ❌ | A pattern matrix: the column with the fewest heads is chosen, every constructor or literal in it gets a specialized matrix with its arguments in place, the wildcard rows form a default matrix, or-patterns expand into rows, and a usefulness check drops a clause that can never match |
| [`distilled/microhs`](distilled/microhs/) | 1218 | MicroHs | Interpreter | ❌ | Every lambda erased by bracket abstraction into S, K, I, B and C, so a function captures no environment at all, and a spine stack reduces the combinator graph in place with each redex node overwritten by its result; a recursive binding is a Y fixed point that unfolds into a cycle |
| [`distilled/mlir`](distilled/mlir/) | 1167 | MLIR | Compiler | ❌ | Dialect conversion against a legality target: operations that carry nested regions, a 1:N type converter from one tensor to four scalars, patterns that rewrite the tree and remap every use, and a rollback that undoes every rewrite when a produced operation is still illegal |
| [`distilled/pallene`](distilled/pallene/) | 1182 | Pallene, a typed Lua compiled to C | Compiler | ❌ | Garbage collection roots for compiled code: a live-variable analysis finds the collected variables alive at each point where the collector may run, they get Lua stack slots by greedy coloring, and only their assignments are mirrored into the slots. A toy collector at every allocation crashes the program if the analysis is wrong |
| [`distilled/polonius`](distilled/polonius/) | 809 | Polonius, the Rust borrow checker as Datalog | Analysis | ❌ | A program analysis as rules over tables of facts: the front end writes facts, a semi-naive engine derives liveness, the loans each origin holds and the borrow errors |
| [`distilled/puc-lua`](distilled/puc-lua/) | 491 | The reference Lua interpreter | Interpreter | ❌ | Register bytecode and the dispatch loop |
| [`distilled/pypy`](distilled/pypy/) | 1151 | PyPy's meta-tracing JIT | Interpreter | ✅ | A meta-tracing JIT: the interpreter is the tracer, so a hot loop is recorded once at its green merge point, promoted reds become constants, type guards and a bridge handle a float caller, and rewrite, pure, intbounds and virtualize clean the trace before it runs |
| [`distilled/qbe`](distilled/qbe/) | 1630 | QBE | Compiler | ❌ | Pruned SSA from an IL with mutable temporaries, the ABI as register copies, backward instruction selection, and a backward register allocator with hints and parallel moves on edges |
| [`distilled/racket`](distilled/racket/) | 1177 | Racket's macro expander | Compiler | ❌ | Hygienic expansion by scope sets: every identifier carries a set of scopes, a binding is keyed by symbol and scopes, a reference resolves to the largest subset, and a macro application flips a fresh introduction scope on the use and on the result; an unhygienic macro that copies the use-site context captures instead |
| [`distilled/ravi`](distilled/ravi/) | 1536 | Ravi, a typed Lua | Interpreter | 🟡 | One instruction set with a typed and a generic family: a bitmask on every local and expression picks `ADDII` or `ADD` at code generation, a store check inserts the conversion or rejects the program, and one dispatch loop runs both families without a guard. The entry has no JIT: real Ravi has an optional LLVM one (hence 🟡), whose source was read only by search |
| [`distilled/regalloc2`](distilled/regalloc2/) | 2277 | regalloc2 | Compiler | ❌ | A backtracking allocator with no spilling pass: live ranges merged into bundles, requirements met in a lattice whose bottom is a conflict, and a bundle that does not fit is either evicted by a strictly heavier one or split at its first conflicting point, with a second chance, one spill slot per spillset, and parallel moves whose cycles break through a scratch register |
| [`distilled/regex`](distilled/regex/) | 1118 | RE2 | Interpreter | ❌ | A pattern tree simplified and compiled by Thompson construction to an NFA program, run by a Pike VM whose threads keep their own captures in priority order, with a recursive backtracker over the same program showing where the exponential comes from |
| [`distilled/rembulan`](distilled/rembulan/) | 1634 | Rembulan, Lua 5.3 to JVM classes | Compiler | ❌ | Resumable functions: every function has an `invoke` and a `resume` entry, a pause copies only the live slots of each frame into a saved state and a resume unravels it with a switch on the state. A type lattice with literals is run together with branch inlining to a fixed point, so a known condition deletes an arm |
| [`distilled/ruby`](distilled/ruby/) | 1254 | YJIT, the JIT of CRuby | Interpreter | ✅ | Lazy basic block versioning: a block is compiled the first time it is reached, for the types its locals hold then, and every local it reads becomes an entry guard; an entry that fails a guard exits to the interpreter and compiles another version for the types just seen, and a store to a folded global drops the versions that assumed it |
| [`distilled/rustc`](distilled/rustc/) | 1354 | rustc | Analysis | ❌ | A borrow checker that solves regions as a graph: outlives constraints condensed into SCCs and swept once in dependency order, loans as a forward may-analysis whose scope falls out of the region solution, and two-phase borrows as a reservation that is activated at the call |
| [`distilled/salsa`](distilled/salsa/) | 882 | Salsa, the incremental query system behind rustc | Analysis | ❌ | A compiler as a graph of memoized queries: each body records the queries it reads while it runs, an edit bumps one revision and stamps one input field, and a red-green check walks the recorded edges in read order, re-runs only a forced body and backdates an equal value so the change stops there |
| [`distilled/sbcl`](distilled/sbcl/) | 2436 | SBCL (its constraint propagation over IR1) | Compiler | ❌ | A flow fact as a hash-consed set of `typep`, `<` and `eql` constraints, two paths joined by intersecting their sets, the dropped fact put back as one covering `typep` synthesized from the union of what the paths imply, iterated in Tarjan SCC order, then used to rewrite `eql` refs, widen numeric types and delete redundant checks |
| [`distilled/sea-of-nodes`](distilled/sea-of-nodes/) | 1445 | Cliff Click's Sea of Nodes IR (see [SeaOfNodes/Simple](https://github.com/SeaOfNodes/Simple)) | Compiler | 🟡 | Graph IR with floating nodes, scheduling, instruction selection |
| [`distilled/souffle`](distilled/souffle/) | 1958 | Soufflé, Datalog lowered to a relational algebra machine | Compiler | ❌ | Datalog to RAM: every rule becomes a loop nest, a recursive rule gets one delta version per recursive body atom, scans are rewritten to indexes chosen by a chain cover, and an interpreter runs the program semi-naively |
| [`distilled/sqlite-vdbe`](distilled/sqlite-vdbe/) | 1008 | The query planner and virtual machine of SQLite | Interpreter | ❌ | A SELECT planned with a cost model in LogEst (which loop for each table, which table is outer), then compiled to register bytecode for a cursor machine, with a covering index and a deferred table seek |
| [`distilled/stoke`](distilled/stoke/) | 506 | STOKE | Compiler | ❌ | Stochastic search over whole programs: random moves accepted by Metropolis-Hastings on a cost of wrong bits plus instruction count, with a cost function that stops early |
| [`distilled/tcc`](distilled/tcc/) | 724 | The Tiny C Compiler | Compiler | ❌ | One-pass code generation from a lazy value stack: constants and locals loaded only when needed, comparisons kept in the CPU flags, forward jumps as chains patched later |
| [`distilled/terra`](distilled/terra/) | 2103 | Terra | Compiler | ❌ | A quote captures a level-1 term with the level-0 environment around it, escapes run level-0 code and splice their values in, every binder is renamed to a fresh symbol for hygiene, and the specialized term is typechecked once per integer key before the reachable functions are lowered |
| [`distilled/truffle`](distilled/truffle/) | 1614 | Truffle and Graal partial evaluation | Compiler | ✅ | AST nodes that rewrite themselves as they see new operand types, and a partial evaluator that interprets the tree into a graph of type guards and folded constants, inlines calls whose arguments are known, and discards the graph when a guard fails |
| [`distilled/virgil`](distilled/virgil/) | 1115 | The whole-program middle end of Aeneas, the compiler of Virgil | Compiler | ❌ | The initializers run at compile time and leave a heap, reachability from `main` keeps only the methods, classes, fields and heap objects that can matter (a field read as one constant is folded, an unread one is deleted), instantiations of a generic function share a copy unless their operations or callees differ (partition refinement over the call graph), and objects and tuples are laid out as scalars |
| [`distilled/wam`](distilled/wam/) | 2219 | The Warren Abstract Machine of Prolog | Interpreter | ❌ | Clauses compiled to get, put and unify instructions over a tagged heap, with a trail and choice points so failure backtracks, and a cut that truncates the choice-point chain |
| [`distilled/winch`](distilled/winch/) | 1276 | Winch, the baseline JIT of Wasmtime | Compiler | ✅ | A single pass by abstract interpretation with no IR and no allocator pass: a shadow stack of constants, latent locals, registers and spill slots, a constant as an immediate, a full register class spilling every register and latent local, and labels bound from the structured control flow as it is read |
| [`distilled/wizard`](distilled/wizard/) | 1007 | The side table and in-place interpreter of the Wizard WebAssembly engine | Interpreter | ❌ | A validator that walks structured control flow with a stack of open blocks writes one entry per branch (pc delta, side table delta, values to keep and to drop), so the interpreter runs the original bytes with a pc and a side table pointer and never scans for an `end` |
| [`distilled/wren`](distilled/wren/) | 736 | The Wren virtual machine | Interpreter | ❌ | Every operator is a method call: names with their arity are interned in one symbol table, and a class finds a method by indexing an array with the symbol. Calling a function pushes a frame in the one loop |
| [`distilled/zig`](distilled/zig/) | 2116 | Zig | Compiler | ❌ | Untyped ZIR type-checked and lowered to typed AIR by a Sema that evaluates comptime blocks, skips the dead side of a comptime branch, memoizes a comptime call by its arguments, and instantiates a generic function once per type |

Every row is a finished entry. A design that this repo read but did not distill is a row in [DECLINED.md](DECLINED.md).

Only open-source compilers and interpreters get an entry. The real source code is required to distill a design down to its essence, and it is what each entry's `FIDELITY.md` and review pass are checked against. A design that is only documented, or whose source is closed (like MSVC), is out of scope.

## Original compilers

These are the entries in `original/`. They are new designs that do not have a single real counterpart, so they have no `FIDELITY.md`. Each one has a `README.md` that says what idea it tests and which distilled entries it builds on or differs from. The Kind and JIT columns use the same values as above.

| Entry | Lines of C | Idea | Kind | JIT | Builds on |
|-------|-----------:|------|------|:---:|-----------|
| `original/naive` | 284 | The simplest possible compiler: a stack machine IR where every instruction expands to a fixed run of x86-64 bytes, with no analysis and no optimization. It is the baseline the other entries are measured against. | Compiler | ❌ | Nothing. Related to V8's Sparkplug, see its README |

## Layout of an entry

Each entry follows the same shape, so the same file names can be opened in different directories and compared. Distilled entries live in `distilled/<entry>/` and original entries in `original/<entry>/`:

```
<entry>/
  main.c            the whole compiler: the hardcoded input, then one clearly marked section per stage
  README.md         what the design is, what this version leaves out
  FIDELITY.md       how each stage maps to the real compiler (distilled entries only, see FIDELITY.md at the repository root)
  examples/<example>/         one input, with its expected.txt and the program.lua, goal.txt, query.sql or program.js that defines it
  dumps/<example>/stages.txt  the intermediate form after each stage, for each example
  dumps/<example>/code.bin    the final machine code for each example, for entries that generate any
```

Entries keep the same section order and the same `stage_*` function naming, so two `main.c` files can be diffed against each other.

## How to read an entry

The files are ordered for reading, not for building:

1. `README.md` states the idea and what this version leaves out, in a page.
2. `dumps/<example>/stages.txt` shows the program after every stage, so the design can be followed without reading C.
3. `main.c` is the whole compiler: the hardcoded input, then one section per stage, in the order the dumps show them.
4. `FIDELITY.md` maps each stage to the real source at a pinned commit, lists what was read and left out, and records the author's self review and an independent review.

To compare designs, read their stage lists and dumps side by side. [COMPARISONS.md](COMPARISONS.md) does that for a few themes: register allocation, how an analysis stops, one loop in six IRs, type facts and guards, and captured variables. `scripts/check-comparisons.sh` checks that every dump and stage it names still exists.

## Building, running and checking

Every entry builds with plain gcc and plain clang, with no flags, for example `gcc distilled/cpython/main.c`, and is then run as `./a.out <example> [code.bin]`, where `<example>` is the name of a directory in the entry's own `examples/`:

- stdout is the program's output, which must equal `<entry>/examples/<example>/expected.txt`.
- stderr is the intermediate form after each stage.
- If a path is given, the final machine code is written there.

The dumps in each entry's own `dumps/` directory are committed, so the intermediate forms can be read without building anything. They must be deterministic, which means no pointers, timestamps or other run-dependent values in them. `scripts/check-entry.sh` does the work:

```
scripts/check-entry.sh distilled/<compiler>            # build, run, check output, check dumps are up to date
scripts/check-entry.sh --update distilled/<compiler>   # also regenerate the committed dumps
```

The script builds at `-O2` by default, the same level CI uses, because it is the level most likely to expose undefined behavior and flow-based warnings, so a local pass means a CI pass (`OPT=-O1` selects another level). CI runs it for every directory under `distilled/` and `original/`, with both gcc and clang (`CC=clang scripts/check-entry.sh ...`), so a new entry is picked up without editing the workflow. With clang the script adds `-fno-sanitize=function`, because that check crashes on calls into generated machine code. CI also compiles every `main.c` once with plain `gcc main.c` and plain `clang main.c`, with no flags.

### Coverage

Every entry must have 100% line and branch coverage, so there is as little cruft in the C code as possible. An entry's only inputs are the examples, so running all of them has to reach every line and take every branch of the compiler. Code that no example needs does not belong in the entry, and neither does a branch whose other side never runs. The script also runs the entry with no arguments and with an unknown example, and once without a `code.bin` path, so the usage and optional-argument branches count too.

```
scripts/coverage-entry.sh distilled/<compiler>
```

The script needs `gcc` and [gcovr](https://gcovr.com) (`pipx install gcovr==8.8`). It is a separate build from the one above, at `-O0` and without sanitizers, because the optimizer and the sanitizers add compiler-generated branches that no run can take. CI runs it for every entry.

This also keeps entries honest about what they leave out. A stage that needs a path no example takes, such as register spilling, is either dropped and listed under "Dropped or simplified" in `FIDELITY.md`, or exercised by a new example that is added to every entry.

Some code can never run, such as the failure path of a failed `mmap`. It may be excluded with a gcovr comment (`// GCOVR_EXCL_LINE`, `// GCOVR_EXCL_BR_LINE`, or a `GCOVR_EXCL_START` to `GCOVR_EXCL_STOP` block), and each exclusion should say why on the same line. Use them sparingly, since every exclusion is cruft the check cannot see.

## Running generated code

Every entry that generates machine code runs it the same way: the code is copied into an `mmap`ed buffer, the buffer is made executable with `mprotect`, and the entry's own `main.c` calls it in-process. No entry writes an ELF file or invokes an assembler or linker, so the only thing that differs between entries is the compilation design.

- The generated code is a function that takes one integer argument and returns an integer. It returns to `main` instead of exiting.
- It prints with raw `write` syscalls and makes no libc calls. Printing an integer therefore includes converting it to decimal in the generated code.
- A string lives in the same buffer as the code and is reached with a RIP-relative `lea`, so there is no data section or relocation to model.
- The three rules above are the default for ahead-of-time compilers. A design whose point is a runtime that the generated code calls into may differ. `distilled/luajit-remake` passes a frame pointer, calls a C helper to print, and reads constants from memory at addresses patched into the code.
- ISO C forbids casting the `mmap` result straight to a function pointer, and `-Wpedantic` rejects it, so entries `memcpy` the pointer into a function-pointer variable instead. They also define `_DEFAULT_SOURCE` at the top, because strict `-std=c17` hides `mmap`.
- Each entry that generates machine code writes its final code bytes to the path it is given, which ends up as `dumps/<example>/code.bin`. It can be disassembled with `objdump -D -b binary -m i386:x86-64`. This replaces the object file you would get from a conventional toolchain.
- An interpreter generates no machine code, so it runs its bytecode in its own dispatch loop instead and has no `code.bin`.

## When is an entry done

A distilled entry is a toy version of a real design, so "done" has to mean more than "it prints the right text". It is done when all of these hold:

- `scripts/check-entry.sh` passes, which means the output is correct and the committed dumps are up to date.
- `scripts/coverage-entry.sh` passes, which means 100% line and branch coverage.
- `scripts/check-fidelity.sh` passes, which means every `stage_*` function in `main.c` is in the `FIDELITY.md` mapping table and the other way around.
- `scripts/check-review.sh` passes, which means its `FIDELITY.md` records an independent review below the author's self review.
- `scripts/check-cloc.sh` passes, so the Lines of C column of the README tables is current. Run it with `--update` after changing a `main.c`.
- Every stage that defines the design is present, in the same order as in the real compiler. For example, GCC lowers from GIMPLE to RTL, and LuaJIT records a trace, builds trace IR and then emits machine code.
- Every stage is simplified, never dropped. A toy keeps the full pipeline and shrinks each stage, for example a register allocator that colors an interference graph but does no live-range splitting or coalescing, instead of leaving out register allocation or replacing it with a stack slot per value.
- Its `FIDELITY.md` is filled in. Each stage is mapped to the real compiler's stage name and a location in the real source, and every deliberate deviation is listed with a reason.
- Its `FIDELITY.md` Review table holds two rows: the author's self review, and an independent review by someone who did not write the entry. The independent reviewer re-reads the pinned source, checks the stage mapping, the deviations and the entry `README.md` against it, and records what was checked, what was corrected and what was not read. `scripts/check-review.sh` checks only that the row exists; what the row says is a judgment call.

A review is done against the real source and, where the real tool can print its own intermediate forms, against those dumps. Useful tools are `clang -emit-llvm` with `-mllvm -print-after-all`, `gcc -fdump-tree-all` and `-fdump-rtl-all`, `luac -l -l`, and LuaJIT's `-jbc` and `-jdump`. Output will not be identical, but the stages, their order and the shape of the data should match.

A reviewer, human or LLM, is given those references and checks specific claims. Asking a model from memory whether a design matches is not enough, because it can misremember how the real compiler works. An LLM is useful for the mechanical checks, such as filling in the stage mapping, spotting missing stages and confirming that the listed deviations match the code. Whether the remaining deviations are acceptable is a human decision. The author's own review is not a substitute for the independent row: a claim that is wrong is hardest to see for the person who wrote it.

An original entry has no real counterpart to check against, so it is done when `scripts/check-entry.sh` and `scripts/coverage-entry.sh` pass and its `README.md` states the idea, the distilled entries it builds on and how it differs from them.

## Examples

Hello world alone makes most designs look alike, because the differences show up with control flow and with values that live across instructions. Each entry therefore ships its own `examples/<name>/` directories, and an entry is done only when it passes all of them. An entry may add examples that exercise the part of the design it is about. [CONTRIBUTING.md](CONTRIBUTING.md) lists the five programs that most entries start from and where to copy them.

Some designs are about scale, and their extra examples are stress cases rather than new language features: `distilled/regalloc2`'s `pressure` puts enough values in flight that the allocator has to evict and split, `distilled/go-ssa` has its own pressure case for the same reason, `distilled/microhs` has one for a wide combinator graph, `distilled/wam` has one for many choice points on a long trail, `distilled/cpython-jit` has one for a hot guarded loop that leaves the trace, `distilled/maglev` has one where a deopt happens inside a loop with twelve values live across the back edge, `distilled/ghc` has one for a long chain of unevaluated thunks that are then forced, `distilled/clox` and `distilled/forth` each have one that recurses until their fixed frame or return stack is nearly full, `distilled/kanren` has one for a search that leaves thousands of suspended goals, `distilled/regex` has one for a thread list that stays wide for every byte of the input, `distilled/souffle` has one whose closure takes thirty semi-naive rounds, `distilled/cranelift` has one where many rewrites union the same e-class, and `distilled/sea-of-nodes` has one where the same long expression is written twice in each of three loops, so GVN shares it and the scheduler and allocator see a much wider graph. A stress example is worth adding when a stage in `FIDELITY.md` is described as dropping a path "because no example needs it": the example is what turns that sentence into something the reader can see in a dump.

Every `expected.txt` has a reproduction recipe: the entry's `FIDELITY.md` (or `README.md` for an original entry) has a "Regenerating expected.txt" section with the commands and the oracle that produces the file, such as real Lua 5.4 or gcc. `scripts/check-expected.sh` re-runs every recipe in CI.

Examples are checked for correct output, not timed. Designs can still be compared with numbers that do not need a stopwatch, such as emitted instruction count, code size in bytes, or the number of IR nodes at each stage.

## Non-goals

- Measuring or optimizing performance. The compilers stay tiny, so speed numbers would say little about the real designs.
- Parsing a real language, or including the optimizations that every compiler shares.
- Being a production tool. These are specimens, not products.
- Compilers for languages that add no compiler design, see "What earns an entry".
- GPU compilers. They mostly add a different target and runtime rather than a new compiler design, and they would need their own examples and a CI that can run GPU code.
