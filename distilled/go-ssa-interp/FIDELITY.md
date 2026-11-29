# Fidelity: go-ssa-interp

Real design being mimicked: the SSA interpreter of `golang.org/x/tools`, `go/ssa/interp`, which runs the SSA form of a Go program directly, with a boxed value per SSA value and a parallel copy for the phi nodes at each block entry.

Reference material used:

- Source: [golang/tools](https://github.com/golang/tools) at commit `03dfcdfadf4218c49f2261588045bf3f85d9df98`. Files read: `go/ssa/interp/interp.go` (`frame`, `get`, `visitInstr`, `prepareCall`, `call`, `callSSA`, `runFrame`, `executePhis`, `Interpret`), `go/ssa/interp/ops.go` (`constValue`, `zero`, `asInt64`, `binop`, `unop`, `callBuiltin` with `print`/`println`/`len`/`cap`, `conv`), `go/ssa/interp/value.go` (the boxed `value` list, `tuple`, `array`, `iface`, `closure`, `writeValue`, `toString`), and the `Function`, `BasicBlock`, `Parameter`, `Const`, `Phi`, `Call`, `BinOp`, `UnOp`, `Jump`, `If`, `Return` and `CallCommon` types in `go/ssa/ssa.go`.
- Not read: the SSA builder (the `ssa` package's `builder.go`, `lift.go`, `source.go` and `blockopt.go`), the source-level front end, and the interpreter's support for interfaces, maps, slices, structs, channels, `select`, `defer`, `panic`/`recover`, closures, reflection and goroutines beyond the dispatch cases in `visitInstr` (`lookupMethod`, `runDefer`, `runDefers`, `doRecover` and their helpers). `external.go`, `map.go`, `reflect.go` and the tests were not read either. The real interpreter was not built or run, so its dumps were not compared with this entry's.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_cfg` | SSA construction (`ssa` package), shown as the CFG the interpreter walks | `go/ssa/ssa.go` (`Function`, `BasicBlock`, `Parameter`, `Const`, `Phi`, `Call`, `BinOp`, `Jump`, `If`, `Return`) | A CFG of blocks with predecessors and successors, function parameters, phis as the leading instructions of a block, constants, jumps, `if` with a true and a false successor, and calls whose callee is an SSA value | The builder and the front end: every CFG is built by hand. Constants are instructions here, where the real `Const` is a value and not an instruction. No block optimizations (`blockopt.go`'s jump threading and block fusion), no dominators, no source positions, no free variables or globals |
| `stage_frame` | Frame setup in `callSSA` | `interp.go` (`callSSA`, `frame`, `get`), `ops.go` (`zero`, `constValue`) | A frame per call: a table from SSA value to a boxed value, the parameters bound from the arguments, a locals array, and the `phitemps` array. Every entry prints its type and its zero value | The `env` is an array indexed by the value's number instead of a map keyed by the value. There are no `Alloc` instructions, so the locals stay empty; there are no free variables and no globals. The box is a C struct instead of Go's `any`, so it carries one of three payload kinds (`int`, `string`, `func`) or nil instead of every Go type |
| `stage_phis` | `executePhis` | `interp.go` (`executePhis`) | The index of the predecessor is found in the block's predecessor list, every incoming value is read into `phitemps`, and only then are the phi values written to the frame. The dump shows the temporary array and the writes for each edge | The real code slices one reused `phitemps` buffer and traces through `EnableTracing`; the entry prints the copy instead of tracing. No `ssa.Phi` type switch, no "unreachable" guard for a phi in the dispatch |
| `stage_run` | `runFrame`, `visitInstr`, `call`, `callSSA`, `callBuiltin`, `binop`, `constValue` | `interp.go` (`runFrame`, `visitInstr`, `call`, `callSSA`), `ops.go` (`binop`, `constValue`, `callBuiltin`), `value.go` (`toString`) | The block loop, the continuation values (`K_NEXT`, `K_JUMP`, `K_RETURN`), phis at block entry only, a real frame per call with C recursion, and the program output. Counters for blocks, instructions, phis and edge copies are printed | One dispatch function covers the eleven instructions of this entry. There is no panic/recover, defer, goroutine, interface, map, slice, struct, channel, pointer, closure or reflection. Values are not printed in Go's `println` style; the two builtins print an int or a string with a newline |

## Deliberate deviations

- The CFG is built by hand per example, because the repository leaves the parser and the SSA builder out. Each builder writes what the builder would produce: a block order, predecessors in block order, phis as the instructions at the head of the block (the real SSA has no block parameters; a `Phi` is an instruction whose `Edges` are indexed by the predecessor).
- Constants are instructions that write a frame cell, so a block can contain them. In the real SSA a `Const` is a value resolved on demand, and `get` computes its boxed value each time.
- The instruction set is `const`, `add`, `sub`, `mul`, `div`, `cmp`, `phi`, `call`, `jump`, `if`, `return`. `cmp` is `<` only, `div` truncates, and there is no check for division by zero. No `rem`, shifts, bitwise operations, conversions or unary operators. There is no `bool`: `cmp` writes an integer 0 or 1 and `if` takes the true edge when its condition is non-zero, where the real `If` branches on a `bool`.
- A call takes exactly one argument and a function returns at most one value. `print_int` and `print_str` stand in for the variadic `print` and `println`, which in the real interpreter write to stderr; here the program output goes to stdout because that is the contract of every entry in this repository.
- The frame's box is a C struct with a tag, an integer, a string index and a function index. It cannot represent Go's full set of dynamic types, and the entry makes no attempt at Go's untyped constants.
- There are no `Alloc`, `Store` or load instructions and no pointers, so a function has no locals in practice: every source variable is a value or a phi. The frame still prints the empty locals table.
- There are no free variables, globals, interfaces, maps, slices, structs, channels, `defer`, `panic` or `recover`, and no goroutines. The interpreter is one function at a time on the C stack. There is also no `externals` table: every callee is an SSA function or one of the two builtins, where `callSSA` looks up a function without a body by name in `externals`. `Interpret` is not there either: the entry calls its last hand-built function directly, with no package `init`, no `os.Args` and no exit code.
- The block-entry trace and the four counters are this entry's own addition; the real interpreter can trace instructions with `EnableTracing`, but it does not count them.
- The dumps never contain an address, a pointer or a map iteration order. Values are numbered per function, in creation order.

## Comparison with qbe and go-ssa

QBE starts from an IL whose temporaries may be reassigned, builds pruned SSA, then leaves SSA for the System V ABI, instruction selection, register allocation and emission. This entry starts where QBE's `ssa` pass ends: the CFG is already SSA and it is the last form the program has. There are no dominators, no frontiers, no ABI, no registers and no machine code.

`distilled/go-ssa` is the register allocator of the Go compiler, the stage that turns SSA into a two-register machine with spills. The real allocator meets the same parallel-copy problem on merge edges, and solves it with moves, loads and cycle breaking; that entry issues its moves in order and drops the cycle breaking. This entry is the other choice the same project makes for testing: keep the values in boxes and make the copy explicit in a temporary array. Read together, the two entries show the two uses of SSA, one lowered and one executed.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/go-ssa-interp/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-29 | The agent that wrote the entry (self review, no independent reviewer) | `go/ssa/interp/interp.go`, `ops.go` and `value.go` at the commit above, and the instruction and phi types in `go/ssa/ssa.go` | `executePhis`, `runFrame`, `visitInstr` and `callSSA` were compared with the C block loop, the phi copy and the per-call frame, and the boxed `value` list with the `int`/`string`/`func` tag. The builder, the front end and the interface, map, defer and reflection machinery were not read, so they were not checked. The real interpreter was not built or run. An independent review is still open |
| 2026-11-29 | An independent review (subagent, different session from the author) | `go/ssa/interp/interp.go`, `ops.go`, `value.go`, `external.go`, `go/ssa/ssa.go`, `builder.go`, `blockopt.go` at the commit above, fetched from raw.githubusercontent.com | The stage mapping, the read/not-read lists and the deviations hold: `executePhis` does find `Preds` index, fill a reused `phitemps` and then write the envs; `callSSA` does build the env map, the zeroed locals and bind the params; `print`/`println` do write to `os.Stderr` via `toString`. Corrections: `Phi` is a leading instruction with `Edges`, not a block parameter; `blockopt.go` (jump threading, block fusion) added to the not-read list and to the dropped column, replacing the "critical-edge removal" claim, which is not in the source; `toString` moved to its correct file; the `bool` and `externals` gaps and the absent `Interpret` added to the deviations; the go-ssa comparison no longer credits that entry with cycle breaking it does not have |

Every call that can have a side effect or touch shared state is its own statement. No argument list, declaration list, initializer list or pair of sibling operands holds two of them, so gcc and clang produce byte-identical dumps.