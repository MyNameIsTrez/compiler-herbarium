# zig

A cut-down version of Zig's semantic analysis: an untyped ZIR stream is type-checked, its comptime parts are evaluated while the compiler runs, and every function is lowered to typed AIR that an interpreter then executes.

## The idea

Zig splits the front end in two. AstGen turns the syntax tree into ZIR, an untyped instruction stream with no types on its values. Sema (`src/Sema.zig`) walks that stream, checks types, evaluates whatever is comptime-known, and writes typed AIR (`src/Air.zig`), which is what the LLVM back end or the self-hosted back end consumes. Types and values live in the InternPool (`src/InternPool.zig`), which gives every distinct one a stable index.

- **ZIR carries no types.** `%a = add %b, %c` says nothing about the operands. Sema asks for each operand's type, checks that they agree, and gives the result a type. A literal is `comptime_int`, an arbitrary-precision integer, until something forces a concrete type, and then Sema coerces it.
- **A comptime branch is not lowered at all.** `condbr` on a comptime-known condition analyzes only the taken body. The other body is never type-checked, so it may be nonsense: the `comptime` example has an `else` that adds a string and an integer, and Sema never looks at it.
- **A comptime call runs now.** When the callee is called in a comptime context, Sema walks the callee's body itself and replaces the call with the value it returns. Loops in that body are run iteration by iteration, and the arithmetic folds as it goes. The result is memoized by declaration and argument values, as `InternPool.Key.MemoizedCall` does, so the second identical call answers from the cache and does not run the body again.
- **A generic function is one instance per type.** A `comptime T: type` parameter is not lowered: it is bound to the type value at the call site. The function instance is keyed by the declaration and its comptime arguments in the InternPool, so `scale(T, x, k)` at `i64` twice reuses the first instance and its AIR, while a call at `u8` makes a new one.
- **Comptime memory is a table of values.** A local inside a comptime body needs no pointer or slot: `alloc` records its type, `store` writes an interned value into the table, and `load` reads it back. At runtime the same instructions become `alloc`, `store` and `load` on an AIR slot.
- **A runtime loop is a block around a loop.** `zirLoop` lowers to an AIR `block` that contains an AIR `loop`. The body's tail is `repeat`, and a `break` becomes a `br` to the surrounding block, so a `break` that leaves a loop for an outer block works the same way. A block whose break carries a value gets that value's type.

The entry is checked against seven programs in [`examples/`](examples/). Five of them are the conventional examples every entry uses, copied from `distilled/clang`. `comptime` exercises compile-time calls, the memo, a dead comptime branch and a runtime loop; `generic` exercises one function instantiated at two integer types. The ZIR, the Sema log and the typed AIR are in `dumps/<example>/stages.txt`.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_zir` | Builds and prints the untyped ZIR: declarations, parameter and function bodies, locals, arithmetic, `condbr`, `block`, `loop`, `break`, `repeat`, calls and `ret` |
| `stage_sema` | Type-checks the ZIR and lowers it to typed AIR: folds comptime values, runs comptime loops and calls, skips the dead side of a comptime `condbr`, interns types and function instances |
| `stage_air` | Prints the typed AIR of every analyzed function, with each value's type |
| `stage_run` | Interprets the AIR and prints the program's output |

The entry generates no machine code and ignores the `code.bin` argument.

## What it leaves out

No tokenizer, parser or AstGen: each example's ZIR is built by hand. No LLVM or self-hosted back end, no machine code, no error unions, optionals, structs, arrays, slices or floats, and no pointer types beyond a local's `*T`. Comptime evaluation covers integers, booleans, strings and types, not the full language. The InternPool is a flat table with linear lookup, not a hash map with sharded storage. A type is compared field by field, not by a canonical key.

See [FIDELITY.md](FIDELITY.md) for the mapping to Zig's source, which files were read and which were not, and what was dropped.