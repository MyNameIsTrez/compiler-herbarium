# Fidelity: tcc

Real design being mimicked: the Tiny C Compiler (TinyCC), its x86-64 code generator.

Reference material used:

- Source: [TinyCC/tinycc](https://github.com/TinyCC/tinycc) at `aade7bafb59641660bc9a0e21ad0a9a4a1ed346e` (HEAD of `mob` when cloned, shallow). Files read: `tccgen.c` (`gsym`, `vsetc`, `vset_VT_CMP`, `vset_VT_JMP`, `gvtst_set`, `gvtst`, `save_reg_upstack`, `get_reg`, `gv`, `gv2`, the start of `gen_op`, `expr_infix`, `expr_landor`, `block` for `if`, `while`, `for`, compound statements and `return`, `check_func_return`, the start of `vstore` and `gen_function`), `x86_64-gen.c` (`gsym_addr`, `gjmp`, `gjmp_addr`, `gjmp_append`, `gjmp_cond`, `gen_opi`, the parts of `load` for constants, locals, registers and flags, the SysV `gfunc_call`, `gfunc_prolog`, `gfunc_epilog`), and the value location defines and `SValue` in `tcc.h`.
- Not read: `tccpp.c` (the preprocessor and tokenizer), `unary` and the type machinery in `tccgen.c`, `gen_opic` (constant folding), `store`, `tccelf.c` (sections and relocations), the debug and bounds-checking code.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_source` | Preprocessing and tokenizing | `tccpp.c` (`next`) | The token numbering: single characters stand for themselves, `TOK_LT` is the condition code | The tokenizer and preprocessor: each example's tokens are written down by hand |
| `stage_codegen` | Parsing and code generation in one pass | `tccgen.c` (`unary`, `expr_infix`, `block`, `gen_function`, `gv`, `gen_op`, `vstore`, `gvtst`, `gsym`), `x86_64-gen.c` (`load`, `gen_opi`, `gjmp_cond`, `gsym_addr`, `gfunc_call`, `gfunc_prolog`, `gfunc_epilog`) | The value stack with locations and flags, lazy loading by `gv`, immediate forms, flags consumed by `gvtst`, jump chains threaded through rel32 fields, the prologue patched after the body, the implicit `return 0` of `main`, the jump after `return` that is left out for the last statement | See below |
| `stage_export` | Linking and loading | `tccelf.c`, `tccrun.c` | The bytes of the program in one buffer, run from `main` | Sections, symbols and relocations. TCC puts strings in `.rodata`, relocated at link time. Here they follow the code, and their references are a jump-style chain resolved at the end |

## Deliberate deviations

- The tokenizer is replaced by hand-written token arrays, and there are no error messages: the tokens are well formed, so `skip` never checks.
- The language is the subset the examples use: `int` only, functions with `void` or one `int` parameter, `int x = e;`, assignment, `if`/`else`, `while`, `return e;`, blocks, calls with exactly one argument, string literals as call arguments, and `+ - * <`, with a comparison as the condition of `if` and `while`. There are no other types, pointers, arrays, unary operators, loops other than `while`, or declarations without an initializer.
- No constant folding. TCC's `gen_opic` folds `2 + 3` to `5` before any code exists, which every compiler does, so it is left out. The code for `(2 + 3) * 4 - 6` therefore shows the immediate forms and the lazy load of constants that TCC uses when only one operand is constant.
- Registers are never spilled. TCC's `save_reg` and `gfunc_call`'s `save_regs` store live registers to temporary locals, and `get_reg` frees one when none is left. At most two values are in registers at a time here, and none lives across a call in the five examples, because a local is only loaded when an operation needs it. A call result still on the value stack when a later call runs is not saved, so `f(1) + f(2)` would be miscompiled; no example has one.
- Flags are only used as a condition. TCC can also turn them into 0 or 1 in a register (`VT_CMP` in `load`), chains of `&&` and `||` (`VT_JMP`, `VT_JMPI`, `gjmp_append`, `expr_landor`), and `gvtst` handles both the true and the false jump. Here a comparison is always the condition of an `if` or `while`, and the jump is taken when it is false. `gvtst` also assumes the condition is already in the flags, whereas TCC's `gvtst_set` compares any other value against 0 first.
- `gv` asks for any integer register, and `gfunc_return` moves the value to rax afterwards. TCC has register classes, so `gv(RC_IRET)` loads straight into rax. The arguments are also moved into rdi after `gv`, as in `gfunc_call`.
- `expr_infix` always recurses for the right operand. TCC skips the call when the next operator does not bind tighter, which gives the same result.
- Only the `<` condition exists, so the inverse code is `op ^ 1`, as in `gvtst`, with `jge` as the one jump.
- The jump after `return` is skipped for every `return` at the top level of the function body. TCC also tests the next token, so it skips the jump only when `}` follows and emits one when another statement does, after which `CODE_OFF` keeps that dead code out of the output. Here a statement after a top-level `return` stays reachable and is still emitted. No example has a top-level `return` followed by another statement.
- Locals are not scoped. Real `block` opens a scope and pops the block's symbols when it ends (`new_scope`, `prev_scope`, `sym_pop`), so an inner declaration shadows the outer one. Here a local stays allocated until the function returns, and a name resolves to the first declaration, so a shadowing declaration is invisible.
- Offsets in `rbp` addressing fit in 8 bits, backward jumps are short, and constants are immediates of 8 bits. TCC chooses between the short and the 32-bit forms.
- A parameter is stored to a local with a 64-bit `mov` and read back with a 32-bit one, as in `gfunc_prolog`. Locals are 4-byte aligned from the frame pointer down.
- Functions are placed before they are called, so a call is a known rel32. TCC emits a relocation for every call and resolves it at link time.
- `print_int` and `print_str` are hand-assembled `write` system calls placed first in the code, standing in for libc.

## Comparison with the real tool

Real TCC was built from the same commit (`./configure && make -j2`, in a scratch clone since removed). Each example was written as C, with `print_int` and `print_str` declared but not defined, compiled with `tcc -c`, and disassembled with `objdump -d -r -M intel`. The five programs were also linked with a small `printf` based definition of the two functions, and run.

- Command: `tcc -c <example>.c -o <example>.o`, then `objdump -d -r -M intel --no-show-raw-insn <example>.o`
- Matches: for `branch`, `loop` and `call`, the instructions of every function are the same, in the same order and with the same registers: the prologue and its `sub rsp` size, the 64-bit store of the parameter and 32-bit loads, `cmp` against an immediate or `ecx`, `jge`, `jmp` back to the loop head, `sub`, `imul ecx, eax`, `mov eax, ecx`, the `mov eax, 0` that ends `main`, and `leave; ret`. The frame size also agrees (16 for functions with locals, 0 for `main` in `arithmetic`). All five programs print exactly `expected.txt` when built with real TCC.
- Differs: real TCC folds `(2 + 3) * 4 - 6` and emits `mov eax, 0xe`, where this entry emits the arithmetic (folding is left out, see the deviations). Real TCC emits a relocation for every call, where this entry resolves calls itself. `hello` was not compared, because its string and `print_str` are this entry's own stand-ins for the C library.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/tcc/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-11 | The agent that wrote the entry (self review, no independent reviewer) | The source files listed above, and the entry's own dumps | Checked when the entry landed, before the independent review was added |
| 2026-11-29 | An independent review (subagent, different session from the author) | `tccgen.c` (`gvtst`, `gvtst_set`, `gv`, `get_reg`, `save_reg_upstack`, `expr_infix`, `block`, `check_func_return`, `gfunc_return`), `x86_64-gen.c` (`load`, `gen_opi`, `gjmp`, `gjmp_addr`, `gjmp_cond`, `gsym_addr`, `gfunc_call`, `gfunc_prolog`, `gfunc_epilog`), `tcc.h` (value location defines, `SValue`, `TOK_LT`), at `aade7bafb59641660bc9a0e21ad0a9a4a1ed346e`; real TCC built from that commit and the five examples compiled with it; the dumps of all five examples | The stage mapping, the files read and not read, the comparison with real TCC, and the dumps hold. Corrected the return-jump deviation (the jump is skipped for every top-level `return`, and dead code after it is still emitted), noted that a call result is not saved across a later call, added the missing scope and shadowing deviation and the comparison-only condition, and clarified the README wording about the examples |
