# pypy

A cut-down meta-tracing JIT, after PyPy's RPython JIT.

## The idea

PyPy does not trace the guest program. It traces the interpreter that runs the guest program, which is why the same JIT serves a language that was never designed for one.

- **The interpreter marks its own loop.** `jit_merge_point` at the top of the dispatch loop says which variables are *green* (part of the loop key) and which are *red* (live across the back edge). `can_enter_jit` at the back edge counts the visits and arms the tracer when the loop is hot. Here the green is the pair `(proto, pc)`, so the guest bytecode position is part of the key, and the reds are the registers that the loop body reads before writing.
- **Recording replays one interpreter iteration.** The dispatch on the green pc is constant in the trace, so it disappears, and the recorded body is straight-line operations on the red registers. Every time the trace depends on the type of a value it records a guard, and every register read is a guard or a load from an earlier operation.
- **Promotion turns a red into a constant.** `PROMOTE` records `guard_value n == 10`; the `rewrite` pass then replaces later uses of `n` with that constant, turning `int_lt x, n` into `int_lt_k x, 10`.
- **A guard failure leaves the trace.** The trace only covers what it saw. If a guard fails, the interpreter resumes at the guest instruction that the guard checked. If a red has a new type, the tracer records a *bridge* from the failing guard to the merge point and enters that one bridge whenever a type guard fails from then on, so a second call with float arguments gets a float trace.
- **The optimizer chain works on the recorded trace.** `rewrite` specializes comparisons, `pure` removes guards that are already established, `intbounds` proves and removes a redundant comparison from a bound it already has, and `virtualize` drops the `new` operations of boxes that never escape. Each pass prints the trace and the rules it fired.

The entry is checked against seven programs in [`examples/`](examples/). The first five are the conventional ones, copied from [`distilled/clang`](../clang/examples/). `promote` exercises greens, promotion and the `intbounds` proof. `bridge` calls one function first with integer and then with float arguments, so the type guards fail and a bridge is recorded. The form after each stage is in `dumps/<example>/stages.txt`.

| Example | What it exercises |
|---------|-------------------|
| `hello` | A string load and a call to the printing helper |
| `arithmetic` | Integer add, multiply and subtract |
| `branch` | A forward jump and two arms |
| `call` | A recursive call |
| `loop` | A hot loop, arms the merge point and makes a trace |
| `promote` | Two promoted reds, a rewritten `int_lt_k`, a guard that `intbounds` proves redundant, and the unprovable arms of the same proof |
| `bridge` | An int trace and a float bridge, with `to_float` temporaries and a guard exit at the type change |

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_interp` | Writes the guest bytecode, prints the merge point of each function, classifies every register as a red or a temporary, and shows where `can_enter_jit` sits |
| `stage_trace` | Runs the program, counts the back edges, records one iteration at the hot merge point, then records a second time at a failing type guard and closes it as a bridge |
| `stage_optimize` | Runs `rewrite`, `pure`, `intbounds` and `virtualize` in that order on the main trace and the bridge, printing the trace and the fired rules after each pass |
| `stage_run` | Interprets the optimized traces, takes a guard exit back into the interpreter or into a bridge, and prints the guest output with the entry, guard-exit and bridge counts |

## What it leaves out

There is no RPython toolchain and no machine code: `code.bin` is accepted and ignored, and the trace is run by a small interpreter of the trace operations. A guard does not carry a snapshot. When it fails, the interpreter resumes at the guest pc that the guard checked, which is enough because the trace writes the guest registers directly. There is one trace and one bridge per program, no loop invalidation, no re-recording from the header, no unrolling, no virtualizable frame or heap, and no strings, allocations or calls inside a recorded loop. The optimizer chain is four of the real passes: `string`, `earlyforce`, `heap` and `unroll` are absent. The guest language is a register bytecode with integers, floats and strings, built by hand instead of compiled from Lua.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to the real PyPy meta-tracer, which files were read, what each stage keeps and drops, and the deliberate deviations.