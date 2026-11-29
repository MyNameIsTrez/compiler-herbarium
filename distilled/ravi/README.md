# ravi

A cut-down copy of Ravi, a typed Lua. It keeps Lua's bytecode and adds a second family of opcodes for values whose type the compiler has proved, so the same dispatch loop runs both families: the generic instructions test a value's tag, and the typed arithmetic and comparison instructions do not.

## The idea

Lua's compiler knows a little about the types of some expressions: a numeric literal is an integer or a float, and a local can carry an annotation. Ravi writes that knowledge into a bitmask on every expression and every local, and the code generator uses it to choose an opcode.

- **Every value has a mask.** One bit per type: nil, boolean, integer, number (Ravi's name for a float) and string. An expression whose type is not known has every bit set, which is `any`.
- **An annotation is the local's mask.** `local a: integer = ...` gives `a` the integer bit. An unannotated local stays `any`: Ravi does not infer a type for it from its initializer, so `local b = a + 2` is `any` even when `a` is an integer. The entry copies that.
- **A numeric `for` types its control variable from its bounds.** Ravi requires the initial value, the limit and the step to have the same integer or number mask. This entry's step is always the integer 1 and it compares only the two bounds, so `mixed`'s `for x = 1.0, 3.0` gets the number mask where Ravi would leave `x` as `any` (see FIDELITY.md). `typedloop`'s integer loop selects the typed `FORPREP_I1` and `FORLOOP_I1`; the number loop stays on the generic `FORPREP` and `FORLOOP`.
- **The mask picks the opcode.** If both operands are exactly integer the generator emits `ADDII`, `SUBII`, `MULII`, `DIVII` or `LT_II`; if both are exactly number it emits `ADDFF`, `SUBFF`, `MULFF`, `DIVFF` or `LT_FF`. Anything else falls back to the generic `ADD`, `SUB`, `MUL`, `DIV` or `LT`.
- **A store checks the masks.** A value with the local's exact mask is stored with `MOVEI` or `MOVEF`. A value that is `any` gets a `TOINT` or `TOFLT` first. A mask that is neither the local's exact mask nor `any` is rejected, as `check_valid_store` does in the real compiler.
- **One instruction set, one loop.** There is no guard and no second tier. A typed arithmetic or comparison instruction reads its operands and trusts the mask that stage_typemap proved; the checker has already turned down the stores where that trust would be wrong. Ravi's typed move and conversion instructions do check the value and raise an error when it does not fit, which this entry leaves out. The generic instructions still look at value tags, because their operands may be `any`.

`typedloop` is the smallest demonstration: an integer accumulator and an integer loop variable, so the loop and the addition run on typed opcodes and the counters report zero generic numeric operations. `mixed` puts a float loop, an `any` expression narrowed at a store, and a typed `+` next to a generic one in the same function. The other five examples are the conventional ones, copied unchanged from `distilled/clang/examples/`: `hello`, `arithmetic`, `branch`, `call` and `loop`.

The entry is checked against the seven programs in [`examples/`](examples/). The program after each stage is in `dumps/<example>/stages.txt`.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_ast` | Builds and prints the typed tree of the example, with every annotation written out |
| `stage_typemap` | Infers a mask for every local and every expression, bottom up, and gives a numeric `for` the type of its bounds |
| `stage_check` | Rejects a store whose mask is neither the local's nor `any`, inserts `TOINT` or `TOFLT` for an `any` value, and shows a small program it turns down |
| `stage_bytecode` | Emits typed and generic opcodes, tagging every instruction `T` or `G`, with one constant pool per function |
| `stage_run` | Runs both families in one dispatch loop and prints how many typed and generic instructions ran |

## What it leaves out

No parser: the examples are built by hand in C, and the two examples with annotations also ship an equivalent plain-Lua `program.lua` for the oracle. No tables, strings as values beyond printing, metatables, closures, upvalues, varargs, multiple returns, coroutines, errors, garbage collection or JIT. Of the arithmetic opcodes only `+ - * /` and `<` are kept, and of Ravi's four typed pairings only integer-integer and number-number are emitted; a mixed integer and number pair falls back to the generic opcode. There is no constant folding, so a constant expression keeps its typed instructions.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to Ravi's source at a pinned commit, which files were read and which were not, and the list of what was dropped or simplified.