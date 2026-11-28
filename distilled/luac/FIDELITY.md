# Fidelity: luac

Real design being mimicked: the compiler of PUC-Rio Lua 5.4, the front half of the reference implementation that turns source into register bytecode.

Reference material used:

- Source: [lua/lua](https://github.com/lua/lua) at tag `v5.4.7` (commit `1ab3208a1fceb12fca8f24ba57d6e13c5bff15e3`): `lcode.c` in full (expression descriptors, constant folding, register allocation, the jump-list machinery, `luaK_indexed`, `luaK_storevar`, `luaK_ret`, `luaK_finish`), `lparser.c` for the statement and expression builders (`localstat`, `ifstat`, `whilestat`, `forstat`, `fornum`/`forbody`/`fixforjump`, `funcstat`, `retstat`, `explist`, `adjust_assign`, `funcargs`, `singlevar`, `newupvalue`), `lopcodes.h` (opcode numbers, operand layout, `SJ`/`SBx`/`SC`/`k` bit positions), and `lvm.c` (`luaV_execute` handlers for the opcodes this entry emits).
- Output of `luac5.4 -l -l -p` from the installed Lua 5.4.9, used to check the listing and the instruction words. That repository checkout has no `luac.c`, so the listing format is modeled on the printed output, not on its source.
- Not read: the lexer (`llex.c`), the Pratt expression parser and token handling in `lparser.c`, `lobject.c`, `ldump.c`, `lfunc.c`, `ldo.c`, `ltable.c`, `lstate.c`, `lgc.c`, `lapi.c`, `ldebug.c`, and the rest of `lvm.c` beyond the handlers listed above. `luac.c` is not in the repository.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_ast` | Tree of expressions and statements produced by the parser | `lparser.c`: `expr`, `statement`, `localstat`, `ifstat`, `whilestat`, `forstat`, `funcstat`, `retstat` build nodes and call `luaK_*` as they go | The statement and expression node shapes the code generator walks, printed as an s-expression | The lexer and the Pratt parser. Each example's tree is built by hand in `build_<example>`, because the repository leaves parsing out |
| `stage_expdesc` | Expression descriptors, code generation and register allocation | `lcode.c`: `luaK_dischargevars`, `exp2reg`, `discharge2reg`, `luaK_exp2nextreg`, `luaK_exp2anyreg`, `freeexp`, `luaK_storevar`, `luaK_indexed`, `luaK_infix`/`luaK_posfix`, `codebinexpval`, `finishbinexpval`, `finishbinexpneg`, `codecommutative`, `codebini`, `constfolding`, `getjump`, `fixjump`, `getjumpcontrol`, `patchtestreg`, `patchlistaux`, `need_value`, `luaK_patchlist`, `luaK_patchtohere`, `luaK_jump`, `luaK_concat`, `luaK_goiftrue`, `luaK_goiffalse`, `negatecondition`, `jumponcond`, `code_loadbool`, `luaK_ret`, `luaK_setoneret`, `luaK_setreturns`, `luaK_nil`, `luaK_finish`; `lparser.c`: `adjust_assign`, `forbody`/`fixforjump`, `retstat`, `newupvalue` | The descriptor kinds and their discharge, the free-register stack and temporaries, constant folding, RK operands for table keys and stored values, the jump lists and their patch, comparison inversion, numeric `for` with `FORPREP`/`FORLOOP`, multiple results and trailing calls, upvalues and the `k` flag that closes them | See the deviations below. The trace of every descriptor operation is this entry's own addition, the real compiler logs nothing |
| `stage_code` | Bytecode listing | `luac -l` (`PrintFunction` in `ldump.c`, not read) | Instruction numbers from 1, the raw word in hex, mnemonics, operands, `; to N` jump targets, constant and upvalue comments, the `k` flags, and the per-prototype counts | Line numbers, the tables of constants, locals and upvalues, the "N in M out" call comments, and the prototype's source range |
| `stage_run` | Execution | `lvm.c`: `luaV_execute`, `luaD_precall`/`luaD_poscall` in `ldo.c` | One `switch` on the opcode, a register window `base` into one stack, call frames, `top` for variable-length lists, the instruction-skipping convention (arithmetic skips its `MMBIN`, comparisons skip or take the `JMP` after them), `TEST`/`TESTSET`/`LFALSESKIP`, calls and returns, open upvalues that `RETURN` with `k` closes, `VARARGPREP` | No metatables, garbage collector, error handling, coroutines, hooks or stack growth. `MMBIN` and `MMBINI` have no handlers because the emitted arithmetic is already safe. Missing results are padded with nil, which `distilled/puc-lua` does not do |

## Deliberate deviations

- The examples' trees are written by hand. Everywhere else the compiler is the real walk: a statement compiles its expressions left to right, each expression is an `expdesc`, and only discharging a descriptor writes an instruction.
- Constants in operand positions: only `ADDI`, the immediate comparisons (`LTI`, `GTI`, `LEI`, `GEI`), and table keys and stored values use the `k` flag or the immediate field. Every other constant is loaded into a register first, so `ADDK`, `SUBK`, `MULK`, `DIVK`, `IDIVK`, `BANDK` and the rest do not exist here. `s - 200000` is a `LOADK` plus `SUB` where `luac5.4` emits `SUBK`.
- `codecommutative` swaps the operands only for the `ADDI` case (`B_ADD` with a small integer on the right). The general reordering of a constant left operand is dropped.
- `luaK_exp2anyreg` copies an expression that has pending jumps to the top of the register stack instead of reusing its own register. `luaK_exp2anyregup` is absent, because no example needs to force an upvalue into a register for an operand.
- Jump lists are patched directly: the `finaltarget` chain shortcut in `getjump`/`fixjump` is dropped, so a jump to a jump is resolved by the patch rather than by following the chain.
- `jumponcond` has no `OP_NOT` path and `not` is not compiled. `k_prefix_minus` folds a constant and otherwise emits `UNM`.
- There is no `SETUPVAL`, `OP_CLOSE`, `TAILCALL`, `LEN` or `CONCAT`, and numeric `for` only runs over integers. A trailing call in a return keeps `RETURN` with all results instead of becoming a tail call.
- `luaK_nil` emits one `LOADNIL` per call. It never extends an existing `LOADNIL` whose `B` operand is not zero.
- `luaK_indexed` only accepts an upvalue as the table, since `_ENV` is the only one the examples index. When the key is not a constant it first moves `_ENV` into a register and indexes that with `GETTABLE`/`SETTABLE`, where real Lua keeps a `VINDEXUP` and gives `GETTABUP`/`SETTABUP` a register key.
- Folding: `tonumeral` has no pending-jump check (a folded operand in these trees is always a bare constant), integer folds use `__builtin_add_overflow` and friends instead of Lua's unsigned casts, and a float fold is rejected when the result is zero so that `-0.0` cannot appear. Since there is no division or subtraction of infinities here, a NaN result cannot arise, so the NaN check is absent.
- The builders use one shared `_ENV` upvalue whose table holds `print` and the globals the examples assign. An unknown name reads nil instead of raising.

## Comparison with `lcode.c` and `luac5.4`

- Command: `luac5.4 -l -p distilled/luac/examples/<example>/program.lua`
- Matches: for `hello`, `arithmetic`, `branch`, `call` and `loop`, the listing has the same instructions in the same order with the same operands, including the `JMP` offsets, the `FORPREP`/`FORLOOP` targets, and the `RETURN` counts and `k` flag. These five examples were copied unchanged from `distilled/clang/examples/` and their `expected.txt` is real `lua5.4` output.
- `registers` and `jumps` differ in the ways listed above: constants in operand positions become `LOADK`/`LOADF` plus a register instruction where `luac5.4` uses `SUBK` or an immediate comparison, a non-constant `_ENV` key uses `GETTABLE`/`SETTABLE`, changes of the table into a register appear as extra `GETUPVAL`/`MOVE` instructions, and a stored value whose constant cannot be encoded in the `k` field is loaded first. The arithmetic itself, the call and return sequences, the jump offsets and the `for` loops match instruction for instruction.
- The real compiler emits line information and separate constant, local and upvalue tables, which this listing does not.

## Comparison with distilled/puc-lua

`distilled/puc-lua` is the other half of the same design: it takes hand-written prototypes and runs them. This entry compiles the prototypes and then runs the main chunk, so the two share the register model, the instruction encoding and the skip convention, while their VMs cover different subsets of the opcode set. `puc-lua` has integers, strings, one table, closures and one C function; this entry adds floats, computed keys and multi-result calls, but neither has metatables, a collector or error handling. `puc-lua`'s `poscall` drops results a caller did not ask for; here missing ones are padded with nil, so `local a, b, c = pair(1, 2)` can be printed.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/luac/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-28 | The agent that wrote the entry (self review, no independent reviewer) | The source files listed above at the pinned commit, the output of `luac5.4 -l -p` for every example, and the dumps in `dumps/` | The descriptor helpers, the fold, the jump-list patch, `k_storevar`, `k_indexed`, `k_ret` and `k_finish` were read against `lcode.c` and re-derived on the dumps. The five conventional listings were diffed instruction by instruction against `luac5.4`, and every `lua5.4 program.lua` output was diffed against its `expected.txt`. The deviations above were checked in the differing listings. The parts listed as not read were not checked, and no independent review was made. An independent review is still open |

## Determinism

The dumps are byte-identical between gcc and clang, and `scripts/check-entry.sh` compares them. Nothing in a dump depends on allocation order, pointer values or the order of evaluation: every array is filled in source order, every side-effecting call is its own statement, and no two calls share an argument list, a declaration list, an initializer list or the operands of one operator. All objects come from one static arena, which also keeps the sanitizers from reporting leaks.