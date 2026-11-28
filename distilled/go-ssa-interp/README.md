# go-ssa-interp

A cut-down copy of the SSA interpreter of `golang.org/x/tools` (`go/ssa/interp`): the SSA control flow graph is the executable form, there is no lowering, and phi nodes become parallel copies at block entries.

## The idea

Most compilers in this repository take a middle IR and lower it: QBE selects instructions and allocates registers, clang and GCC go all the way to machine code. The SSA interpreter of `golang.org/x/tools` does not. It builds the SSA of a Go program and then runs that SSA, block by block, dispatching on each instruction. The design is worth keeping for three reasons.

- **The SSA is the executable form.** Nothing sits between a block and its execution. The block loop reads the last instruction of a block (`jump`, `if`, `return`) to decide where to go next, and every other instruction computes a value. That makes the interpreter a direct reading of the SSA semantics: if a stage of the builder is wrong, the interpreter shows it in the output of the program.
- **A value-to-value frame.** The real interpreter is "boxed": every SSA value is held in an `any`, and its dynamic type is one of the Go types. The frame here is a table from the SSA value's index to a small box with a tag (`int`, `string`, `func`) and a payload. Parameters are bound into the table when the call starts, locals would get a zeroed cell, and each instruction writes the cell of the value it defines. A call builds another frame, so recursion is C recursion and each activation has its own table.
- **Phi nodes are parallel copies.** A phi is not executed in the instruction loop. When a block is entered, the interpreter finds the index of the predecessor it came from, reads every phi's incoming value for that index into `phitemps`, and only then writes the phi values. The second step matters when phis feed each other on the back edge: writing them one by one would let the first write change the value the second one reads. This is the swap problem of Briggs et al., and the `swap` example exists to show it.

The dumps make the last point visible. `stage_cfg` prints each phi with its `(value, predecessor)` pairs, `stage_phis` prints the temporary array and the writes for every edge, and `stage_run` prints the blocks and the call frames as they run.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_cfg` | Builds each function as an SSA CFG and prints its blocks, edges and phis |
| `stage_frame` | Lays out the frame: one boxed cell per value with its type and zero value, the locals and the phitemps |
| `stage_phis` | Prints the parallel copy that a phi block performs, indexed by the predecessor |
| `stage_run` | Runs the block loop with a frame per call, prints the output and the counters |

## The examples

The five conventional programs are here unchanged, encoded as SSA CFGs that produce the same text. Two more examples exercise the phi copy:

- `swap` is a loop with two phis that trade values on the back edge. From the loop body the next `a` is the old `b` and the next `b` is the old `a`. Entry from `b2` reads `v4` and `v3` into `phitemp[0]` and `phitemp[1]` before writing either phi, so the swap is correct; writing the phis in order would give both the value of `b`.
- `diamond` is an `if` whose two arms define different values for one variable and join at a phi. Only the arm the condition takes is built at run time, but the CFG and `stage_phis` show both edges, so the dump says which predecessor supplies each value. The other arm is a block in the CFG that never runs, which is exactly what a phi has to describe.

## What it leaves out

No lowering pass of any kind. No interfaces, maps, slices, structs, channels, goroutines or reflection, and no `defer`, `panic` or `recover`. No closures and no pointers, so there are no `Alloc` instructions to give the frame a local cell, and no loads or stores to exercise it. Comparisons are `<` only, and `div` truncates. Every call takes exactly one argument and every function has at most one result.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to the real source, which files were read and which were not, and the deliberate deviations. The short version: the CFGs are built by hand instead of by the SSA builder, the instruction set is small, values are boxed outside a real Go runtime, and the interpreter runs one function at a time without `defer`, interfaces or maps.
