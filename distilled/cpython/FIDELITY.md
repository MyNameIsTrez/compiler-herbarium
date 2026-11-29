# Fidelity: cpython

Real design being mimicked: [python/cpython](https://github.com/python/cpython), the bytecode compiler and the eval loop, at commit `9d05428b29508873fb26832eea5d17e0e8de60df` (version 3.16.0a1+dev, a shallow clone of the default branch).

Reference material used:

- Source: the repository above, built with `CFLAGS=-O0 ./configure && make python`.
- Read in depth, all in `Python/`: `compile.c` (`compiler_mod`, `_PyCompile_EnterScope`, `_PyCompile_OptimizeAndAssemble`, `optimize_and_assemble_code_unit`); `codegen.c` (`codegen_enter_scope`, `codegen_function`, `codegen_if`, `codegen_while`, `codegen_jump_if`, `codegen_return`, `codegen_call`, `codegen_addcompare`, the binary operation, assignment and expression statement cases, `codegen_nameop`, `_PyCodegen_AddReturnAtEnd`); `flowgraph.c` (`_PyCfg_FromInstructionSequence`, `_PyCfg_OptimizeCodeUnit`, `optimize_cfg`, `basicblock_inline_small_or_no_lineno_blocks`, `remove_unreachable`, `maybe_instr_make_load_smallint`, `maybe_instr_make_load_common_const`, `basicblock_optimize_load_const`, `optimize_basic_block` for the cases used here, `fold_const_binop`, `remove_unused_consts`, `calculate_stackdepth`, `normalize_jumps`, `optimize_load_fast`, `insert_superinstructions`); `assemble.c` (`write_instr`, `resolve_jump_offsets`, `resolve_unconditional_jumps`, `assemble_emit_instr`).
- Not read: `symtable.c` (the symbol table stage is written from the behavior seen in `dis` output and in `codegen_nameop`, not from its source), `ceval.c`, `bytecodes.c` and `generated_cases.c.h` (the eval loop follows the stack layout that the compiler's output implies), `specialize.c`, the line table and exception table code in `assemble.c`, `get_const_loading_instrs` (read in the independent review, see below), the parser and tokenizer, and the JIT.
- The real interpreter was built and `dis.dis` and `co_code` were compared with the entry's output. See the comparison at the end.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_ast` | Parsing | `Parser/`, `Python/Python-ast.c` | The statement and expression shapes the examples need, printed like `ast.dump` | The tokenizer and parser. The trees are built by hand. A call has one argument, only `<` compares, only `+`, `-` and `*` operate |
| `stage_symtable` | The symbol table | `symtable.c` (not read) | Per scope, each name is local (bound or a parameter) or an implicit global. A module is not an optimized scope, so it gets name ops | Free and cell variables, `global` and `nonlocal`, classes, comprehensions, annotations scopes |
| `stage_codegen` | Code generation | `codegen.c` | An instruction sequence with labels, in the real emission order: `RESUME`, the statements, then `LOAD_CONST None; RETURN_VALUE` appended at the end. Conditions are an expression, `TO_BOOL` and a conditional jump. `if` and `while` use the real label layout and the real pseudo jumps (`JUMP_NO_INTERRUPT` over an else, `JUMP` back). A function is compiled as a nested unit before its `LOAD_CONST`, `MAKE_FUNCTION` and name store. Names and constants go into per-unit tables, and equal constants share a slot | Line numbers and locations, the `NOP`s that `codegen_return` emits only to hold one, the frame-block stack, docstrings and annotations, defaults, closures, the shortcut cases of `codegen_jump_if`, method-call optimizations, and everything outside the five examples |
| `stage_cfg` | `_PyCfg_FromInstructionSequence` | `flowgraph.c` | Labels and instruction after a jump or return start blocks. Jumps point at blocks | Exception handler marking, the cold-block bookkeeping, and the empty block that the real builder makes for a label used at an already labelled position (here several labels at one position share a block) |
| `stage_optimize_cfg` | `optimize_cfg` and `remove_unused_consts` | `flowgraph.c` | In the real order: inline a jump to an exit block of at most 4 instructions (`MAX_COPY_SIZE`), remove unreachable blocks, turn `LOAD_CONST` of 0 to 255 into `LOAD_SMALL_INT` and of `None` into `LOAD_COMMON_CONSTANT`, the peepholes (`LOAD_GLOBAL; PUSH_NULL` into one instruction, `COMPARE_OP; TO_BOOL` into a `COMPARE_OP` with the bool bit, folding of two small ints under `+`, `-`, `*`), remove NOPs, then drop unused constants while always keeping slot 0 | Jump threading, folding of other types and operators, tuple and set folding, `SWAP` optimization, removal of redundant jumps, NOP pairs, line-number based inlining, the second `remove_unreachable`, the other common constants (`True`, `False`, `-1`, `""`, `()`), and the checks for uninitialized locals and the cold-block reordering that `_PyCfg_OptimizeCodeUnit` runs after this stage |
| `stage_assemble` | `_PyCfg_OptimizedCfgToInstructionSequence` and `_PyAssemble_MakeCodeObject` | `flowgraph.c`, `assemble.c` | Stack depth by walking the blocks, `NOT_TAKEN` after a forward conditional jump, `LOAD_FAST_BORROW`, unconditional jumps resolved to `JUMP_BACKWARD`, offsets in code units with each instruction followed by its cache entries, jump arguments relative to the end of the jump and its caches, and the bytes with the real opcode numbers | Backward conditional jumps (the reversal plus a new block), the abstract interpretation of `optimize_load_fast` (see below), superinstructions, `EXTENDED_ARG` and the retry loop it needs, the line and exception tables, `co_flags`, the other `co_*` fields, the code object itself |
| `stage_run` | The eval loop | `ceval.c`, `bytecodes.c` (not read) | A frame with fast locals and a value stack, the callable and NULL slot below the arguments, a `V_CODE` that `MAKE_FUNCTION` turns into a function, a module dictionary with `print` as the one builtin, a trace of every instruction | Specialization and the inline caches (they are skipped over and never written), interpreter-in-interpreter frames (a call recurses in C, where the real loop pushes a frame and continues), reference counting, exceptions, the JIT |

## Deliberate deviations

- `optimize_load_fast` is reduced to its outcome for these inputs. The real pass simulates the stack and keeps `LOAD_FAST` when a value could outlive the local it came from (a store to the local while the value is on the stack, or a value left on the stack at the end of a block). None of the examples stores to a local of a function or leaves a value across blocks, so every `LOAD_FAST` becomes `LOAD_FAST_BORROW`, and the code stops with an error if a block starts with a value on the stack.
- The fold of constants looks for two `LOAD_SMALL_INT`s directly before the operation. The real `get_const_loading_instrs` skips NOPs between the loads and accepts any constant-loading opcode, so the real pass folds more cases than this entry.
- Only integer constants from 0 to 255 are supported. A larger literal, or a fold whose result is larger, stops with an error, where the real compiler keeps a `LOAD_CONST` and uses `LOAD_SMALL_INT` only for the values that fit.
- Where the real code tests a condition that the examples never make false, such as a `LOAD_GLOBAL` that is not followed by `PUSH_NULL`, this entry stops with an error instead, so that every line and branch is covered.
- There are no locations, so none of the line-number rules that decide whether a block is inlined are present. Only the "small exit block" rule is. The real function also inlines a block that has no line number and no fallthrough, which none of the examples needs.
- The Lua examples become Python programs by dropping `local`, and `local function` becomes `def`, so every name at module level is a global and gets `LOAD_NAME` and `STORE_NAME`. The functions use `LOAD_GLOBAL` for `fact`.

## Comparison with the real tool

Command: `python -I -S` on the Python version of each example, with `dis.dis(code, show_caches=False, adaptive=False)` and `co_code`, `co_stacksize`, `co_names` and `co_consts` of the code objects, from the commit above.

- Matches: for all five examples the final instructions, the argument of every instruction, the cache entries, and therefore the whole `co_code` byte string are identical, for the module and for `fact`. `co_stacksize` and `co_names` also agree, and so do `co_consts`, including the kept slot 0 (`(2,)` for `fact`, `(0,)` for the loop, `(3,)` for the branch).
- Differs: no line table and no exception table, so the code object is not complete.
- Not compared: the intermediate forms. The real compiler has no switch to print the sequence, the blocks or the optimizer's passes. They are built from the source that was read.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/cpython/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-29 | The agent that wrote the entry (no self review was recorded) | The source files listed above, and the committed dumps | No self review row was written when the entry was added, and none has been reconstructed since. The independent review below is the only recorded check of these claims. |
| 2026-11-29 | An independent review (subagent, different session from the author) | `Python/codegen.c`, `Python/flowgraph.c` and `Python/assemble.c` at `9d05428b29508873fb26832eea5d17e0e8de60df`; the interpreter rebuilt from that commit and run with `dis` on all five examples; the five `dumps/*/stages.txt`; `symtable.symtable` on the same programs | The stage mapping, the read and not-read lists and the deviations hold. The byte-for-byte comparison was re-derived: every `code` line, `co_stacksize`, `co_names` and `co_consts` of the module and of `fact` match the dumps, including the kept const slot 0. Corrections: the README no longer says the examples are written as Python (they are Lua, translated by hand in `main.c`); the label-merging difference, the other common constants, the uninitialized-local and cold-block passes, and the NOP-skipping operand search are now in the stage table and the deviations. The entry had no Review table, so this row is the first |
