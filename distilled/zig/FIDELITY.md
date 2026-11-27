# Fidelity: zig

Real design being mimicked: Zig's semantic analysis, the stage that turns untyped ZIR into typed AIR, with the comptime evaluation, the InternPool and the per-type generic instantiation that go with it.

Reference material used:

- Source: a scratch clone of the default branch of `github.com/ziglang/zig` at `738d2be9d6b6ef3ff3559130c05159ef53336224`, which `git describe` reports as `0.15.0-1503-g738d2be9d`. Files read: `src/Sema.zig` (mainly `analyzeBodyInner`, `analyzeFnBody`, `zirCondbr`, `zirCall` and `analyzeCall` including the memoized-call path, `zirLoop`, `zirBreak`, `zirParam`, `zirRetNode`, `zirStoreNode`, `zirLoad`, `zirAlloc`), `src/Air.zig` (the `Tag` enum and the instruction docs), `src/InternPool.zig` (`Key`, `Key.MemoizedCall`, `FuncInstance`, `getFuncInstance`, `intern`), `lib/std/zig/Zir.zig` (the `Inst.Tag` enum and its payload docs), `src/Type.zig` and `src/Value.zig` (how a type and a value are represented and compared).
- Not read: `src/AstGen.zig`, the parser and tokenizer, `src/Zir.zig` (it does not exist at that commit; the ZIR definition is `lib/std/zig/Zir.zig`), the LLVM and self-hosted back ends, `src/codegen.zig`, `src/Compilation.zig`, the incremental compilation and `AnalUnit` machinery, the full coercion and peer-resolution code in `Sema.zig`, error sets and error traces, comptime variables and `ComptimeAlloc`, the branch quota, inline calls, and `src/link`. No design document or blog post was read.
- The real compiler was not built or run for this entry. Every example's `expected.txt` comes from real Lua 5.4 running its `program.lua`, so the output does not rest on Zig.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_zir` | ZIR as AstGen leaves it | `lib/std/zig/Zir.zig` (`Inst.Tag`, the `extra` payload convention), consumed by `analyzeBodyInner` in `src/Sema.zig` | An untyped instruction stream: type instructions, string and integer literals, params, function values, `alloc`/`store`/`load`, arithmetic and comparisons, `condbr`, `block`, comptime block, `loop`, `break`, `repeat`, `call`, `ret`. A block, a `condbr` and a `loop` own bodies indexed out of a side table, as ZIR stores body slices in `extra` | AstGen, the parser and the tokenizer. The ZIR is built by hand, one builder per example. Most tags are absent (structs, arrays, optionals, error unions, switches, `try`, `defer`, `asm`), and there is no `extra` encoding or string table sharing |
| `stage_sema` | `Sema` | `analyzeBodyInner`, `analyzeFnBody` and the `zir*` handlers in `src/Sema.zig`; interned types, values and function instances in `src/InternPool.zig` | Per-instruction type checking with a stable type and value id from the InternPool, `comptime_int` literals coerced where a concrete type is required, comptime-known arithmetic and comparisons folded, `condbr` on a comptime condition analyzing only the taken body, a comptime call running the callee's body and being replaced by its value, memoization of that call by declaration and argument values (`Key.MemoizedCall`), a generic function instantiated once per set of type arguments (`getFuncInstance`), and comptime locals held as values rather than as AIR slots | The full coercion and peer resolution rules, error sets and error traces, optionals, aggregates, `defer`, inline and noinline calls, inferred error sets, the branch quota, runtime safety checks, comptime variables and `ComptimeAlloc` (a comptime local is one interned value in a table), incremental compilation, and the analyser's dependency tracking. A type is a small structural record compared with `memcmp`, not a `Key` in a sharded hash map, and a function instance is keyed by the declaration and its comptime argument values, not by the full `FuncInstance` extra data |
| `stage_air` | AIR | `src/Air.zig` (`Tag`, `Inst`) | A typed instruction stream per function: `arg`, `alloc`, `store`, `load`, `add`, `sub`, `mul`, `cmp_lt`, `cmp_eq`, `block`, `loop`, `repeat`, `br`, `cond_br`, `call`, `ret`, each with its result type | Most AIR tags. No liveness, no memory model beyond one slot per local, no debug info, no reference or `Ref` validation, and no instruction interning |
| `stage_run` | The back end and the machine | Not in `Sema.zig` or `Air.zig`; in real Zig it is `src/codegen` and `src/link`, then the running program | An interpreter that walks the AIR, keeps a value per instruction and a value per local slot, and follows `br`, `cond_br`, `repeat` and `call` | All of code generation, linking and machine execution. This stage is this entry's stand-in for the back end, and it also serves as the observable output of the last stage |

## Deliberate deviations

- The ZIR is written by hand for each example. That is the repo's rule for every entry: the front end is not the interesting part, and Zig's front end is AstGen, which is not the design being distilled.
- Every function has one interned `fn` type. The real InternPool interns a full function type (parameter types, return type, calling convention) and `getFuncInstance` builds one per generic instantiation. Here the parameter and return types live on the instance and the AIR function, so the type id alone never answers a signature query.
- A type is `struct ip_type` with a kind, a bit count and a signedness. Equality is `memcmp`. The real `InternPool.Key` is a tagged union with dozens of cases and a hash map behind it. The same simplification applies to values: `struct ip_val` compared byte for byte.
- `coerce` only turns a `comptime_int` into a concrete integer type. Zig also coerces integer widths, pointer mutability, array to slice and more. Any other implicit conversion is a compile error, and that branch is marked unexecuted because no example reaches it.
- Generic instantiation is triggered only by `comptime T: type` parameters, and the key is the declaration plus the interned type values. Real `getFuncInstance` also keys on the return type, the inferred error set, `noalias`, `noinline` and the other parameters that shape the instance.
- The comptime call memo is a linear table keyed by `(decl, arg value ids)`, and it prints `cache hit` or `run its body now`. The real cache is `InternPool.Key.MemoizedCall`, which additionally stores the branch count and refuses to memoize when a comptime variable could change state.
- A function whose body reaches its end gets no AIR `ret`. Real Zig analyzes the body with an implicit `ret_void` (or `ret_tok`). This entry prints that event and lets the interpreter treat the end of a body as a void return.
- A runtime loop lowers to an AIR `block` that holds an AIR `loop`, which is what `zirLoop` builds. The body's tail `repeat` and a `break` to the enclosing block are emitted directly. This entry does not model the `Block` chain with `runtime_cond`, `runtime_loop` and `break_target` that real Sema threads through analysis; one global target table and a loop stack stand in for it.
- The `print` declaration has no ZIR body and is a builtin call. Real Zig's `@import("std").debug.print` is an ordinary generic function over a format string, and the entry has none of the formatting machinery.
- `code.bin` is accepted and ignored, because no machine code is produced.

Throughout `main.c`, no expression puts two state-changing calls in one argument list, declaration list or initializer list, and no two builder calls are sibling operands, because the order in which they run would then be unspecified. Each side-effecting call is its own statement. That keeps the order in which instructions and interned values are created identical under gcc and clang, so the dumps are byte-identical across the two compilers. This rule applies to the hand-written ZIR builders and to every later stage alike.

## Comparison with the real Sema

The paths that the examples exercise were compared against the read source, not against a built Zig.

- **The dead side of a comptime branch is not analyzed.** `zirCondbr` resolves the condition; when it is comptime-known it returns through `analyzeBodyInner` on the taken body only. The `comptime` example relies on this: its `else` adds a string to an integer, which would be a type error if it were analyzed. The dump shows `sema: condbr on comptime false, analyze only the else body` and then only the else body's instructions.
- **A comptime call runs the callee and is replaced by its value.** `analyzeCall` enters a comptime scope, analyzes the callee body and returns the result as an `Air.Inst.Ref`. This entry does the same in `sema_comptime_call`: it binds the parameters, walks the body with `comptime = 1`, and returns the value. The dump shows a comptime block whose break value is the call's result.
- **A repeated comptime call hits a memo.** `analyzeCall` looks up `Key.MemoizedCall` with the function and the argument values and returns the stored result without walking the body. `sema_comptime_call` looks up the same key, prints `comptime: cache hit @sumTo = i64(55), body not run`, and returns it. The two calls in the `comptime` example produce one body walk and one hit.
- **A generic function is one instance per type.** `analyzeCall` calls `getFuncInstance` with the comptime arguments; the InternPool returns the existing instance when the key repeats. The `generic` example calls `scale` at `i64` twice and the dump shows `instantiate @scale [i64] -> fn instance #2` then `reuse @scale [i64] -> fn instance #2`, while the call at `u8` makes instance #3. The AIR contains two `scale` functions, one per type.
- **Types and values are stable ids.** The dump's `intern_pool: type i64 -> type #3` lines and the `type #N` equality in the Sema log are this entry's version of an `InternPool.Index`. Asking for the same `i64` twice, here from two different builders, returns the same index.

What was not compared: how the real Sema lowers each AIR tag, the exact order in which real Sema interns types, the real `Block` and `Scope` state, and the real back end's output. The entry's AIR is a typed stream with no liveness or memory model, so its instruction selection would not match the real self-hosted back end anyway. No real Zig was built at the pinned commit, so the comparison rests on the read source alone.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/zig/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-28 | The agent that wrote the entry (self review, no independent reviewer) | The source files listed above, and the seven examples with their `expected.txt` from Lua 5.4 | The stage mapping and the behaviours listed under "Comparison with the real Sema" were checked against the read code of `Sema.zig`, `Air.zig` and `InternPool.zig`, and the dumps were checked for the comptime cache hit, the dead-branch skip and the generic reuse. The coercion rules, error sets, comptime variables and the back end were not read, and the real compiler was not built at the pinned commit. The parts listed as not read were not checked. An independent review is still open |