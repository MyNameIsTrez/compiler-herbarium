# c--

A cut-down version of C--, the portable assembly language of Peyton Jones and Ramsey: procedures with typed locals, several results, a guaranteed tail call and `cut to` continuations, plus the stack maps that let a front-end runtime walk the stack.

## The idea

C-- is the language a compiler back end is written in. It is assembly, but the compiler still sees types, procedures and control flow, so it can place variables, lay out frames and record where every live local is. This entry keeps the half that no other entry has: the run-time interface.

- **A value is a bit vector of a declared width.** `bits32` and `bitsp` are the only kinds, and every local lives in a register or a frame slot. Memory is read and written with `bits32[p]`, so the front end, not C--, decides what a pointer points at.
- **Control transfer is spelled out.** A `call` suspends the activation and resumes it at the return block. A `jump` replaces the activation with the callee's and never returns. A `cut to k(args)` destroys every activation younger than the one that `k` names and resumes that activation at the continuation.
- **Each stopping point carries a stack map.** `stage_frame` runs a backward liveness analysis, puts a local in a register when at most one block touches it and in a frame slot otherwise, and records for every block which live locals are where. The maps at call and cut sites are the roots a runtime needs.
- **A front-end runtime uses the maps.** `stage_run` is that runtime for the purposes of the entry: it keeps an explicit activation stack, and when the eight-cell arena is full it walks the activations from the youngest, marks the cells reachable from the pointer locals that the current block's map says are live, and sweeps. A `cut to` destroys younger activations the way an exception handler would.

The front end is hardcoded, not parsed. `stage_program` prints the example as a C-- program, `stage_cfg` lowers it to a CFG whose blocks hold RTL register transfers, `stage_frame` adds frames, the calling convention and the frame data, and `stage_run` interprets the CFG. There is no instruction selection and no machine code, so the entry writes no `code.bin`.

`gc` builds a six-node list while allocating a second, unreachable cell each time, so the forced collection happens with a live spine in the middle of the loop. The dump shows four cells marked and four reclaimed, and the program still prints the sum and the node count. `cut` installs a handler continuation in `main`, calls three procedures deeper, and `cut to` destroys those three activations before printing `unwound` and 7.

The entry is checked against the seven programs in [`examples/`](examples/). The program after each stage and a trace of the machine are in `dumps/<example>/stages.txt`.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to the real source and the list of what was dropped. The short version: no parser, no machine code, a uniform callee-deallocates calling convention, placement by a single-block test instead of Quick C--'s automata, frame data reduced to one stack map per block, and no spans, stackdata labels, foreign calls or multiple stacks.
