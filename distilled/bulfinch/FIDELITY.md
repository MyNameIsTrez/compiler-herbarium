# Fidelity: bulfinch

Real design being mimicked: Bob Nystrom's Bulfinch, the register-machine compiler and VM he wrote while working out how a compiler should pass values around.

Reference material used:

- Source: [munificent/bulfinch](https://github.com/munificent/bulfinch) at commit `286f4a8b2266935075a4d47d90220c54d7bd66cc` ("Add \"if\" expressions to work on flow control.", 2012-08-30): `Compiler.java`, `NameResolver.java`, `VM.java`, `Op.java`, `Function.java`, `FunctionExpr.java`, `Name.java`, and the expression node shapes in `AssignExpr.java`, `CallExpr.java`, `IfExpr.java`, `NameExpr.java`, `SequenceExpr.java`, `StringExpr.java`, `VarExpr.java`. `bytecode.txt` was used to check the intended register layouts and the note about a `var` in argument position. `README.md` was read for the project's scope.
- `test/closure.bf` and several other `test/*.bf` programs were read for how closures, upvars and calls are written.
- Not read: `Lexer.java`, `Parser.java`, `BulfinchParser.java`, `Bulfinch.java`, `BulfinchScript.java`, `Token.java`, `TokenType.java`, `ParseException.java`, `ExprVisitor.java`, `CallFrame.java`, `Closure.java`, `Upvar.java`, `UpvarRef.java`, and the rest of `test/`. The parser is left out of this entry, and the lexer was checked only far enough to confirm that the language has string literals and no number literal.
- The real implementation was not built or run. Its Java needs a JVM and this repository keeps every entry as a single C file. Everything below was checked against the source, and the `expected.txt` files are real Lua 5.4 output.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_ast` | The expression tree the parser hands to the compiler | The `Expr` subclasses listed above, and the builders in `BulfinchParser.java` (not read) | The node shapes the compiler walks: number, string, name, call, function, `var`, assignment, `if` and sequence, printed as an s-expression | The lexer and the parser. Each example's tree is built by hand in `build_<example>`, because the repository leaves parsing out. The number node is an addition, see below |
| `stage_resolve` | Name resolution | `NameResolver.java`: `resolve`, `resolveName`, the local map and the upvar lists on `Function` | Locals in declaration order with parameters first, a name searched outward through the enclosing functions, every function on the way back adding an upvar entry, globals left unresolved, and the real debug names `parent:constantIndex` (`main:0`, `main:1:0`) | The resolver is one walk over the tree; the real one keeps separate `Name` scopes and a symbol table, which this entry replaces with a flat list of local names per function. The real parser's scoping order is kept |
| `stage_frame` | Register layout | `Compiler.java`: `mNumRegisters`, `push`, `pop`, and the constructor's `mUsedRegisters = mFunction.getLocals().size()` | Params and locals first, temporaries above them, a high-water mark as the register count, and the fact that every local is reserved before any temporary is allocated | This stage is this entry's own addition: the real compiler only accumulates the count inside `Function`, while the entry prints the whole layout. The compiling itself happens once, before this stage prints |
| `stage_codegen` | Code generation with destination registers | `Compiler.java`: `visit(AssignExpr)`, `visit(CallExpr)`, `visit(FunctionExpr)`, `visit(IfExpr)`, `visit(NameExpr)`, `visit(SequenceExpr)`, `visit(StringExpr)`, `visit(VarExpr)`, `compile`, `compileConstant`, `write`, `push`, `pop`, `startJump`, `endJump`, `startJumpIfFalse`, `endJumpIfFalse` | `DISCARD = -1`, the destination passed down to every expression, a discarded call reserving a result slot (but not generating a value), a discarded literal or name emitting nothing, the `MOVE` after a `var` or local assignment when the parent wants the value, the condition register used by `JUMP_IF_FALSE`, the jump patches with `offset = ncode - index - 1`, and the `ADD_UPVAR`/`ADD_OUTER_UPVAR` pseudo-instructions after `CLOSURE` | See the deviations. Nothing about the destination convention or the call window is dropped |
| `stage_run` | Execution | `VM.java`: `run`, `call`, `return`, the `Op` dispatch, the stack and the call frames | One flat value stack, a base index per frame, a callee frame starting at the caller's first argument, `RETURN` writing into the caller's `CALL` destination, `JUMP`/`JUMP_IF_FALSE`, globals, upvar load and store, and closure creation through the pseudo-instructions | No garbage collector, no upvalue closing, and no `CallFrame` class: frames are a fixed array. See the deviations |

## Deliberate deviations

- The examples' trees are written by hand, and there is no lexer or parser. Everywhere else the real walk is kept: a sequence compiles all but its last expression with `DISCARD`, a call pushes its result slot, then its function register, then one register per argument, and a function's body is compiled with its own fresh `Compiler` and a result register pushed first. `build_<example>` for `window` declares a local in argument position, the case the two-pass layout exists for.
- **Number literals.** Real Bulfinch's lexer has strings only. The entry adds an `N_NUM` node and numeric constants, because the examples need values for `add`, `sub`, `mul` and `lt`. Nothing else about the language changes.
- **Primitive functions.** Real Bulfinch's VM has one kind of callable, a compiled closure, and its only `test` programs hand-write bytecode for built-ins. This entry registers `print`, `add`, `sub`, `mul` and `lt` as native closures. `lt` returns integer `1` or `0`.
- **Truthiness.** Real Bulfinch's `JUMP_IF_FALSE` tests a string for being empty. This entry's conditions are `lt` calls, which return a number, so the VM tests `u.i != 0`. The instruction and the destination convention are unchanged; only the value test differs.
- **A discarded `if`.** The real `visit(IfExpr)` compiles the condition into `dest`, so with `DISCARD` it would emit `JUMP_IF_FALSE -1`. The entry pushes a temporary for the condition when `dest == DISCARD`. The `discard` example exercises it; a real Bulfinch program never writes an `if` in a position where its value is discarded.
- **`var` and local assignment when the destination is the local.** The real compiler writes the `MOVE` only when `(dest != DISCARD) && (localRegister != dest)`. The entry omits the equality test and always emits the `MOVE` when `dest != DISCARD`, because the tree walk never passes a local's own register as the destination of its own `var` or assignment: the parent chooses a temporary. This keeps the branch honest without an unreachable comparison.
- **Global assignment.** The real `Compiler` has branches for locals and upvars only, so an assignment to a global silently compiles nothing, and its value expression is not visited either. The entry does the same and the `discard` example shows the empty result.
- **Upvar lists.** The real resolver creates a fresh `UpvarRef` per reference, so a name used twice appears twice in the list. The entry keeps that behaviour, which makes the `loop` dump show repeated entries such as `u0:i`, `u1:i`. A smarter resolver would reuse an entry; the real one does not.
- **No upvalue closing.** The real `VM` closes an upvalue when the frame that owns its stack slot returns. This VM leaves upvalues open, so it would read a dead slot if an example returned a closure. No example does, and the entry says so in `stage_run` rather than carrying the closed-upvalue list.
- **No call-frame objects or collector.** Frames are a fixed array and every object lives in a static arena. The real code allocates `CallFrame` and `Closure` objects and relies on the JVM's collector.
- The VM has no `for`, `while`, `and`, `or`, comparisons other than `lt`, or error handling; the examples use recursion and closures instead. These are additions of the host VM, not of the compiler being mimicked.

## Comparison with the real design

- `bytecode.txt` gives the layouts for `var` declarations, calls, closures and upvars. The entry's dumps match those: locals occupy the low registers, the function register is pushed before the arguments, `CALL` names a result register below the window, and `RETURN` reads a register rather than an immediate.
- The register counts are the real compiler's high-water marks. In `window`, `add`'s result slot is below its function register and `inc` owns the argument slot at the bottom of that window, which is what the shared-window comment in `bytecode.txt` describes.
- The jump encoding matches: `Compiler.endJump` writes `ncode - index - 1`, and `stage_codegen` prints each jump as `+offset -> target`.
- The real compiler's output has no listing, so the `stage_codegen` text, the `stage_frame` layout and the `stage_run` trace are this entry's own formats. They show the same registers and instructions the real `Function` holds.
- The real `Compiler` names nested functions `parent:constantIndex`; the dumps use the same scheme, for example `main:1:0` for `advance` inside `sum_from`.

## Comparison with distilled/luac and distilled/puc-lua

`distilled/luac` is the compiler of PUC Lua 5.4. It keeps expressions as descriptors (`VNONRELOC`, `VKINT`, `VRELOC`, `VCALL`, and jump lists) and allocates registers by expression descent with a free-register stack. Bulfinch has no descriptors: the parent names the destination before the subtree is compiled, and there is no free-register stack, only a high-water mark. Lua also emits constants into operand slots through `LOADK`/`ADDK` and patches conditions as jump lists; Bulfinch emits a `CONSTANT` into a named register and tests one condition register.

`distilled/puc-lua` is the VM half of that design: it takes hand-written prototypes and runs them. Bulfinch's VM was written together with its compiler, so its register window and its upvar entries assume the compiler's layout. Both use one stack and a base index per frame. Bulfinch's CALL names its result register in the instruction, which Lua's `CALL` does not: Lua always puts results at the top of the caller's window. Neither entry has a collector or error handling.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/bulfinch/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`hello`, `arithmetic`, `branch`, `call` and `loop` are copied unchanged from `distilled/clang/examples/`, so their `expected.txt` is already the same file. `discard` and `window` were generated with the loop above.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-29 | The agent that wrote the entry (self review, no independent reviewer) | The Java files listed above at the pinned commit, `bytecode.txt`, the `test` programs named above, and the dumps in `dumps/` | `visit`, `push`/`pop`, the jump patches, `compile`, the `CLOSURE` pseudo-instructions, the resolver's outward walk and `VM.run`'s call and return were read against the source and re-derived on the dumps. The register layouts and the shared call window were checked against `bytecode.txt`. The real implementation was not built or run, so the comparison is source-only. The parts listed as not read were not checked, and no independent review was made. An independent review is still open |

## Determinism

The dumps are byte-identical between gcc and clang, and `scripts/check-entry.sh` compares them. Nothing in a dump depends on allocation order, pointer values or the order of evaluation: every array is filled in source order, each side-effecting call is its own statement, and no two calls share an argument list, a declaration list, an initializer list or the operands of one operator. All objects come from static arenas, which also keeps the sanitizers from reporting leaks.
