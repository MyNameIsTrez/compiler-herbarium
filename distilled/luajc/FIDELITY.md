# Fidelity: luajc

Real design being mimicked: LuaJ's `luajc`, the Lua 5.2 bytecode to JVM bytecode compiler in LuaJ 3.0: rebuilding variables and phis from a register bytecode, classifying captured locals as read-only copies or read-write cells, and translating the result into a stack machine.

Reference material used:

- Source: a scratch clone of LuaJ at `daf3da94e3cdba0ac6a289148d7e38bd53d3fe64`. Files read: `luajc/ProtoInfo.java` (block construction, `findVariables`, phi insertion, call argument slots, upvalue setup), `luajc/VarInfo.java` (`collectUniqueValues`, `isreferenced`, the `INVALID` case), `luajc/BasicBlock.java` (branch marking, block list, predecessor and successor links), `luajc/UpvalInfo.java` (the read-only and read-write classification), `luajc/JavaBuilder.java` and `luajc/JavaGen.java` (the emission of locals, phi copies, closures and calls), and `lopcodes.h` from the Lua 5.4 source tree for the instruction formats and the comparison and `FOR` semantics.
- Not read in depth: the Lua 5.2 parser and code generator that produce the bytecode, the rest of the LuaJ VM (`LuaClosure`, `Prototype`, the `lua/` library), and the BCEL class file writer. No paper or documentation was read.
- The real tool was not built or run. It needs a JVM and a BCEL jar, and the entry was written from the source alone, so the comparison below is a reading of the code, not a run of the tool.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_bytecode` | The bytecode a Lua front end leaves in a `Prototype` | The Lua 5.4 code generator (not read), the constants and upvalue fields of `Prototype`, `markBranches` in `BasicBlock.java` | A function per prototype with its instruction array, constants, upvalue list and child prototypes. Blocks are found by marking every branch target and every instruction after a branch, then cutting the code at those points, and each block records its pc range, predecessors and successors | The parser and code generator: every function's instructions and constants are written by hand. Debug information, line numbers, local variable names and the `_ENV` setup are not there |
| `stage_vars` | `findVariables` and phi insertion in `ProtoInfo` | `ProtoInfo.findVariables` (block input, single predecessor copy, phi at a join), `propogateVars`, `VarInfo` (`collectUniqueValues`, `substituteVars`) and `BasicBlock` (`prev`, `pc0`, `pc1`) | One variable per writing instruction, a copy of the register state at every non-boundary pc, a phi at a block start with several predecessors, `collectUniqueValues` with the visited-block set, and substitution of a phi that collects one value. The upvalue pass mirrors `UpvalInfo`: a captured register whose variable changes or whose child writes it is read-write, everything else is read-only | `isreferenced` is not tracked, since no stage consumes it. A phi whose values include `INVALID` is not produced, because this entry leaves an untouched register on its last variable instead of invalidating it after a call. The phi values are collected in the order the walk reaches them, which can differ from the real sorted order |
| `stage_stack` | `JavaBuilder` and the JVM local slots | The local slot allocation and the closure emission in `JavaBuilder.java` and `JavaGen.java` | A stack code with one frame slot per variable, phi values moved into the phi's slot at the end of the predecessor, argument values pushed before a call and results stored after it, a closure bound to its upvalue copies or cells, and a read or write of a cell through the upvalue | The JVM class file, its constant pool, its `StackMapTable`, and BCEL. Each register gets a fresh slot per variable instead of one JVM local per register, so the real compiler emits no phi copies at all where this entry does. Only direct children and `instack` upvalues are handled, and a call passes at most a few integer or string arguments |
| `stage_run` | The JVM and the LuaJ VM | Not in the real source | Nothing of `luajc`. The stack code runs on a value stack with one frame per call, calls recurse, and the builtin `print` writes the program output | All of it. This is this entry's own stand-in for `java` and the LuaJ runtime |

## Deliberate deviations

- The bytecode is hand-written by a builder per example, not parsed, because the repo leaves the front end out. The builders use the Lua 5.4 instruction layout (`op:7 A:8 k:1 B:8 C:8`, `sJ:25`, and `MMBIN` after an arithmetic instruction), because that is the layout a modern front end writes, while the real `ProtoInfo` was written against Lua 5.2. The 5.2 opcodes that 5.4 replaced or removed (`GETTABUP`, `LOADI`, `ADDI`, `LTI`, `GTI`, `VARARGPREP`) are not modelled.
- There are no tables, so `print` is a builtin value in the constant table and a call is `LOADK` of that value followed by `CALL`. Real bytecode reaches it with `GETTABUP _ENV "print"`, and this entry has no `_ENV`.
- `FORPREP` and `FORLOOP` are both kept, with the 5.4 semantics: `FORPREP` pre-tests and writes the control register, `FORLOOP` adds the step and writes both the index and the control register. Only a positive step is supported. This is what gives the loop body two predecessors, so the `phis` example has a real phi and some trivial ones next to it.
- Every variable gets its own frame slot, and the phi copies are explicit in the stack code. Real `luajc` gives each Lua register one JVM local and relies on the JVM to join the paths, so its code has no phi copies; this entry keeps them to show what the phis mean.
- `isreferenced` from `VarInfo` is dropped, because no stage here needs to know whether a variable is read.
- Only direct children are examined, and only `instack` upvalues are bound. A nested closure that reaches a grandparent's local is not built.
- A closure is stored into its destination slot before its upvalues are bound, so a `local function` that captures itself sees the new closure.
- `print` takes one argument and handles integers and strings, and an expression outside that stops the program rather than raising a Lua error.
- The review below is a self review. There is no run of the real tool to compare against.

## Comparison with luajc

The real compiler was read, not run, so the comparison is structural.

- Matches: the block construction cuts the code at branch targets and after a branch, as `markBranches` and the block list do. The register state is copied at every pc inside a block and a phi is placed at the start of a block with several predecessors, as `findVariables` does. Phi resolution walks predecessors and marks visited blocks, as `collectUniqueValues` does, so a loop phi whose back edge adds nothing is removed. A captured register is read-only when no child writes it and no new variable is defined in it, as `UpvalInfo` classifies it. A call's argument registers are its own variables and its results define new ones.
- Differs, because the target is not the JVM. `luajc` writes one JVM local per Lua register, so its phi values need no copies and a live register never moves. This entry gives every variable a slot, so `phis` shows the copies that the phis stand for. `luajc` also emits a class file through BCEL with a constant pool and stack maps, and this entry stops at its own stack code.
- Differs in the bytecode version: the 5.4 layout and the 5.4 `FOR` and comparison shapes, versus the 5.2 shapes that `ProtoInfo` was written for. The `GETTABUP` for `print` is replaced by a constant.
- Differs in what is dropped: no `isreferenced`, no `INVALID` register state, no tables, no varargs, no generic `for`, no nested upvalues.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/luajc/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-28 | The agent that wrote the entry (self review, no independent reviewer) | The LuaJ source files listed above, `lopcodes.h`, and the dumps of the seven examples | The stage behavior was compared with the read code of `ProtoInfo.findVariables`, `VarInfo.collectUniqueValues`, `BasicBlock` and `UpvalInfo`, and the phi removal and the upvalue classification in `phis` and `upvals` were checked against those functions. The parts listed as not read were not checked, and the real tool was not run. An independent review is still open |
