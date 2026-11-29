# cpython-jit

A cut-down copy of CPython's tier-two JIT: a hot bytecode path is recorded as a linear trace of uops, a symbol lattice proves some guards redundant and narrows the rest, the trace is rewritten onto a two-entry cached stack with spills and reloads, and a uop interpreter runs it and exits to the bytecode interpreter when a guard fails.

## The idea

The interpreter counts how often a code location runs. Once it is hot, the tracer runs the bytecode again and writes down what this one path did, as a straight line of uops. The trace then replaces the generic instruction with one that only has to work for the types and constants that the traced path saw, and the trace exits to the bytecode interpreter whenever the next run goes another way.

- **A trace is one path, and its end is an exit.** The recorded path has no branch. Where the bytecode could have gone the other way there is a guard, and the falsey arm or a failing guard leaves through `_EXIT_TRACE` for the bytecode offset that continues the program.
- **The stack and the locals share one pool of symbols.** A `_LOAD_FAST` does not copy a fact, it pushes the same symbol that the local holds, as the real `JitOptRef` shares one `JitOptSymbol`. Narrowing the loaded value through a guard therefore also narrows the local, and a later load of that local sees the narrower fact.
- **The lattice only moves down.** A symbol starts `UNKNOWN`, can become `NULL`, `NON_NULL`, `TRUTHINESS` or a known class, then a type with a version, then a known constant. `_RECORD_TOS_TYPE` is carried in the trace and printed, but the analysis puts no recorded type on the symbol: a guard asks for a version and the analysis either proves the symbol already has it, narrows a symbol with no type to the guarded class, or finds a contradiction when the symbol already carries a different type.
- **A proved guard becomes `_NOP`.** This is the point of the pass. In the real JIT a `_GUARD_TYPE_VERSION` whose `sym_matches_type_version` holds is replaced by `_NOP`, and here it is the same: the `guards` example loses the second int guard on its second use of local `a`, and `loop` loses every guard in its body.
- **A contradiction stops the trace.** When the symbol says `int@v2` and the guard asks for `float@v4` there is no run that satisfies both, so the trace ends in an `_EXIT_TRACE` to the next bytecode. The real JIT instead throws the optimized trace away and keeps the bytecode (`ctx->contradiction`), which is the entry's one large deviation, made so that the case is visible in the dump.
- **Facts also rewrite the operation.** Two known integer constants fold to one `_LOAD_CONST_INLINE`, and the analysis marks both loads dead so the fold leaves no trace of them. An `int + int` becomes `_BINARY_OP_ADD_INT`, and a float addition or multiplication becomes the float uop. When the tier-one interpreter has specialized the bytecode, a real trace already holds those specialized uops; the real `_BINARY_OP` case keeps its opcode and only classifies the result.
- **The cache is indexed by depth.** CPython's `stack_allocate` looks a uop up in `_PyUop_Caching` by the depth it has and writes the `_PyUop_SpillsAndReloads` entry when the depth the uop wants differs. Here the cache holds two values; a push that finds both slots full spills the oldest value to the VM stack, and a call that needs both operands in the cache reloads one. Each row names the depth it starts at and the depth it leaves.
- **The interpreter leaves for bytecode.** The uop interpreter keeps the two cached values apart from the VM stack and flushes them when it exits. Calls run in C. When a guard fails, the exit resumes the bytecode interpreter at the bytecode that the guard was checking, so the rest of the program is interpreted.

The entry is checked against eight programs in [`examples/`](examples/). The first five are the conventional ones, copied unchanged from [`distilled/clang`](../clang/examples/). `guards`, `constfold` and `bailout` are written for this entry: they are the traces that make the guard removal, the fold, the specialization and the exit visible, and between them they reach every bytecode opcode and every branch of the runtime.

| Example | What it exercises |
|---------|-------------------|
| `hello` | A string constant and a call to the printing builtin |
| `arithmetic` | A chain of three folds, all but the last consumed into `_NOP` |
| `branch` | A compare and a jump, then a guard that contradicts the facts |
| `call` | A recursive call, with the function local as `function@v5` |
| `loop` | A hot loop, its guards proved away, and a falsey exit |
| `guards` | Narrowing through a shared symbol, a guard proved, `int + int` specialized, float guards, and a failing int guard at the end |
| `constfold` | `2 + 3` folded to one `_LOAD_CONST_INLINE 5` with both loads dead |
| `bailout` | A trace that records a float guard, then a run with an int, so the guard leaves and the bytecode interpreter finishes the program, including both arms of two jumps and the bytecode add, multiply and subtract |

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_uops` | The guest bytecode and the linear uop trace the tracer recorded, with an `_EXIT_TRACE` for the path not taken |
| `stage_facts` | The forward abstract interpretation: one symbol stack per uop, the fact each uop learned, and the contradiction that stops the trace |
| `stage_optimize` | Re-emit from the facts: proved guards and consumed loads to `_NOP`, folds to `_LOAD_CONST_INLINE`, binary ops specialized, and the dependency bloom filter |
| `stage_stack` | The depth-indexed caching table, with the spill and reload row inserted before a uop whose wanted depth differs |
| `stage_run` | The uop interpreter, its exits to the bytecode interpreter, and the counters for traced uops, removed guards and exits |

## What it leaves out

There is no parser and no tier-one interpreter: each example's bytecode and the trace recorded for it are written by hand in `main.c`, and a trace is one predetermined path, not something the program discovers. The bytecode is a small CPython-shaped stack instruction set (constants, locals, globals, binary and compare operations, truth testing, both jumps, calls and return), not the real instruction encoding or the inline cache entries. The uop set is only the ones the examples need, not the generated `optimizer_cases.c.h`. The symbol lattice keeps the tags the examples show (`UNKNOWN`, `NULL`, `NON_NULL`, `TRUTHINESS`, `KNOWN_CLASS`, `TYPE_VERSION`, `KNOWN_VALUE`) and leaves out tuples, predicates, compact ints, recorded values, recorded types and the borrow and bottom bookkeeping. There is no `_RECORD_TOS` and no overflow guard for a large int, no watches, no invalidation and no re-recording from a failing guard, and one trace per example. The real JIT parses clang object files at build time to get one stencil per uop; a stencil is a fragment of machine code with holes, and that cannot be reproduced in one C file, so this entry ends in a uop interpreter. `code.bin` is accepted and ignored.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to CPython's tier-two optimizer, which files were read and which were not, what each stage keeps and drops, and the deliberate deviations.