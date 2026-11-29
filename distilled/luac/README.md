# luac

A cut-down copy of the PUC Lua 5.4 compiler: expressions as descriptors, registers allocated by walking the tree, constants folded on the way up, conditions kept as lists of jumps that are patched later, and real Lua 5.4 instruction words at the end. A small VM then runs them.

## The idea

Lua's compiler builds no intermediate code. The parser walks the source and hands each expression to the code generator as an `expdesc`: a description of where its value is, or of the instruction that will produce it, plus the lists of jumps that still need patching.

- **An expression is a descriptor.** `VNONRELOC` means the value is in a register, `VKINT`, `VKFLT` and `VKSTR` are constants, `VRELOC` is an instruction whose destination register is not decided yet, `VJMP` is a jump, and `VCALL` is a call whose number of results is still open. Discharging one of these into a register is the only way a register gets written.
- **Registers are allocated by expression descent.** `freereg` is the top of the register stack. `luaK_exp2nextreg` discharges an expression into the next free register and reserves it; `freeexp` releases the registers of an operand once the instruction that reads it has been emitted. There is no separate allocation pass, and no liveness analysis: the order in which the parser walks the tree is the order in which registers are reused.
- **Constants fold as the tree is walked.** `constfolding` runs before emitting an arithmetic instruction and replaces two constant operands with one, and `finishbinexpneg` turns a subtraction of a small integer constant into `ADDI`.
- **Conditions become jump lists.** `luaK_goiftrue` and `luaK_goiffalse` turn a condition into a list of jumps that leave when it is false or true, `k_concat` joins lists, and `patchlist`/`patchlistaux` fill in the destinations once the target is known. `patchtestreg` decides whether a comparison can write its result into a register or whether a `TESTSET` is needed and the value has to be rebuilt with `LFALSESKIP`/`LOADTRUE`.
- **The output is the real bytecode.** Opcode numbers, operand widths and the `k` flag come from `lopcodes.h`, and `stage_code` prints the words in the shape of `luac -l`. The five conventional examples produce the same instruction sequence as the installed `luac5.4`.

The entry is checked against the five conventional programs in [`examples/`](examples/) and two extra ones, `registers` and `jumps`, that exercise temporaries, folds, multiple results, comparison jumps and short-circuit operators. The tree, the descriptor trace, the listing and the executed instructions are in `dumps/<example>/stages.txt`, and the main chunk's words are in `dumps/<example>/code.bin`.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_ast` | Prints the tree the parser would hand to the code generator |
| `stage_expdesc` | Compiles it, logging descriptors, folds, register allocation and patches |
| `stage_code` | Lists every prototype and its instruction words, in the shape of `luac -l` |
| `stage_run` | Executes the main chunk, printing the instructions that run |

## What it leaves out

There is no lexer or parser: each example's tree is built by hand in `build_<example>`, because the repository leaves parsing out. The compiler half is complete for the constructs the examples use, with these simplifications:

- Arithmetic constants go to registers through `LOADK` or `LOADF` except where `ADDI` or an integer immediate comparison (`LTI`, `GTI`) fits, so the `ADDK`, `SUBK`, `MULK` and similar forms are absent. Table keys and stored values do use the `k` flag.
- `codecommutative` uses `ADDI` only when the right operand is a small integer; a constant left operand is not swapped to the right and is loaded into a register instead.
- `luaK_exp2anyreg` copies an expression that has pending jumps to the top of the register stack instead of reusing its register, and `luaK_exp2anyregup` is absent.
- Jump lists are patched directly, and `luaK_finish` does not retarget a `JMP` that points at another `JMP`.
- `jumponcond` has no `OP_NOT` path, so `not` is not compiled.
- There is no `SETUPVAL`, `OP_CLOSE`, `TAILCALL`, `LEN`, `CONCAT`, or float numeric `for`. `k_nil` emits one `LOADNIL` per call and never extends an earlier one.
- The VM keeps integers, floats, strings, one table for globals, closures and the single C function `print`. It has no metatables, garbage collector, coroutines or error handling, and `MMBIN`/`MMBINI` handlers are no-ops because the emitted arithmetic is already safe.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to Lua 5.4's `lcode.c` and `lparser.c`, which files were read and which were not, the deviations in detail, and a comparison with `distilled/puc-lua`, which takes bytecode as input where this entry produces it.