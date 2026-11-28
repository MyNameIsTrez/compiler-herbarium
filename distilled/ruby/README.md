# ruby

A cut-down YJIT, the lazy basic block versioning JIT that CRuby runs beside the YARV interpreter.

## The idea

YJIT does not analyze a program ahead of time, and it does not record traces. It waits until a basic block is first reached, then compiles that block once for the types of the values it is about to use. The compiled block starts with a guard for each local it reads: if a later entry brings another type, the guard exits to the interpreter, which hands the compiler the types it just saw, and the entry becomes another version of the same block. The program's own executions decide which versions exist and in what order. That is lazy basic block versioning.

The other half is invalidation. A version that folds a global, assumes a method target or assumes a type is valid only while the assumption holds. The entry keeps an assumption table, and a store to an assumed-constant global drops every version that relied on the old value. The next entry to that block compiles a fresh version from the new value.

The code has no parser and no YARV compiler. Each example is a small stack bytecode written by hand in the shape YARV would produce. `stage_bytecode` splits it into basic blocks, `stage_versions` runs a reference interpreter that creates versions lazily, `stage_codegen` lowers every version to a machine-independent instruction list, `stage_invariants` prints the assumption table and the invalidation events, and `stage_run` interprets the versions and follows their side exits. No machine code is emitted, so there is no `code.bin`.

The entry is checked against the seven programs in [`examples/`](examples/). The five conventional programs each use one version per block. `versions` compiles the `twice` block once for a string and once for an integer, and compiles the `pair` block again when its second argument changes type and a third time when its first argument does. `invalidate` changes a global that a block has folded, so the block is dropped and recompiled twice.

## Stages

- `stage_bytecode`: the guest bytecode, its constants and globals, and its basic blocks
- `stage_versions`: run the program lazily, creating a version at each first entry and a new version whenever a guard side-exits with types it has not seen
- `stage_codegen`: lower every version to loads, guarded operations, branches and exits
- `stage_invariants`: the assumptions each version makes, and the invalidation and recompilation that a store to an assumed-constant global causes
- `stage_run`: interpret the versions, follow their side exits, count the results

## What it leaves out

Values are only integers, strings and false; false is the only falsey value. There are no floats, nil, arrays, hashes, objects, exceptions or blocks, so the guards and the type contexts stay small. A function declares its return type, which makes every operation statically specialized and avoids YJIT's unknown-type path.

There are no inline caches or dynamic method lookup: a call names its target at compile time and is recorded as a method assumption. There are no stack maps, no GC, no machine code and no deferred compilation with patch points. A version is compiled immediately, during the reference run, rather than left as a stub that is patched later. Globals are folded to constants, which is this entry's stand-in for the constant and method invalidation that YJIT tracks, not a model of how YJIT loads an ordinary Ruby global.

## Compared with the other JIT entries

[luajit](../luajit/) records a hot loop into a linear trace with guards and snapshots, and [pypy](../pypy/) meta-traces the interpreter at a merge point. Both make one trace per hot path and leave cold code interpreted. This entry never counts and never records: every block gets a version the first time it is reached, and the unit of compilation is the block and its type context. [truffle](../truffle/) rewrites AST nodes and partially evaluates them; this entry keeps the bytecode and specializes each block at its entry.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to the real source, which parts of it were read, and what was dropped.