# bulfinch

A cut-down copy of Bob Nystrom's Bulfinch: every expression is compiled into the destination register its parent chose, the special destination `DISCARD` makes whole subtrees emit nothing, and a call's callee, arguments and result share one window of registers.

## The idea

Bulfinch is a sandbox for working out a register machine and a compiler for it. The whole code generator follows one rule: an expression never decides where its value goes.

- **The parent names the destination.** `visit(expr, dest)` passes the register down. There is no register stack that the expression itself pushes results onto: a `ConstantExpr` writes into `dest`, a `NameExpr` copies a local or an upvar into `dest`, and a `CallExpr` names `dest` as the register its result lands in.
- **`DISCARD` is a real destination.** When the parent does not want the value, it passes `-1`. A literal or a name then emits no instruction at all, a sequence compiles every expression but the last with `DISCARD`, and an assignment to an upvar still runs its value expression in a temporary. A discarded call cannot disappear the same way, because the call still has to happen: it reserves one register for a result nobody reads. The `discard` example shows the difference between the two.
- **Every local is reserved before the first temporary.** A call argument may declare a local: `foo(2, var a = 3)` parses, and the `2` is compiled before the declaration is seen. The compiler is therefore two passes. A name resolver visits the whole function first, gives every parameter and every `var` a fixed local register, and flattens upvar chains, so code generation already knows the final layout when it starts.
- **A call is one shared window.** The callee's registers begin at the caller's first argument register, so a callee's parameter register `r0` is the caller's first argument slot, with no copying into a new frame. The function to call sits in the register just below the window, and the result destination can be anywhere below it. `RETURN` writes through the caller's `CALL`, whose `A` operand the VM reads one instruction back.
- **Closures look outward one link at a time.** A name that is not a local is searched in the enclosing function, then in its enclosing function. Every function on the way back records an upvar entry, so a grandchild reaches a grandparent's local through two hops. Code generation emits one `ADD_UPVAR` or `ADD_OUTER_UPVAR` pseudo-instruction per entry after the `CLOSURE`, and the VM fills the closure's list from those.

This is a different bet from Lua's compiler. `distilled/luac` keeps each expression as a descriptor and allocates registers by expression descent with a free-register stack (`luaK_exp2nextreg`, `freeexp`), because the parser is the code generator and results are produced bottom up. Bulfinch decides the destination top down before the subtree is compiled, so it needs no descriptor kinds and no free-register stack for results, only a high-water mark of temporaries. `distilled/puc-lua` takes the other half of the same Lua design and runs hand-written prototypes; Bulfinch is interesting because the compiler and the VM were written together around the destination convention.

The `window` example makes the register sharing visible: in `emit(add(inc(2), var a = 3))`, `emit`'s frame starts at the slot that holds `add`'s result (the argument to `emit`), and `inc` returns into the slot that is `add`'s first argument.

Real Bulfinch has strings only. Its lexer has no number literal, and its VM has no arithmetic, comparison or print. The examples here therefore use primitive functions supplied by this VM, `print`, `add`, `sub`, `mul` and `lt`, and the `expected.txt` of every example is still the output of real Lua 5.4 running its `program.lua`.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_ast` | Prints the hand-built expression tree |
| `stage_resolve` | Assigns every local a register, flattens upvar chains and marks globals |
| `stage_frame` | Prints the `[params][locals][temporaries]` layout and each function's register count |
| `stage_codegen` | Compiles with destinations, `DISCARD` and the shared call window |
| `stage_run` | Executes the bytecode and prints the instruction trace and counters |

## Examples

`hello`, `arithmetic`, `branch`, `call` and `loop` are the five conventional programs, copied unchanged from `distilled/clang/examples/`. Two more exercise the design:

- `discard` puts a function literal, a call, a string, a number, a name, a global assignment and an `if` in non-final positions. The dump shows which of them emit nothing and which reserve a slot anyway. The global assignment compiles to nothing at all, as in the real `Compiler`, which has no branch for globals.
- `window` nests calls and declares a local in argument position, so the dump shows a callee frame starting inside its caller's call window and a result written back into the caller's `CALL` destination.

## What it leaves out

There is no lexer or parser: each example's tree is built by hand in `build_<example>`, because the repository leaves parsing out. The compiler keeps Bulfinch's expression forms (`fn`, `if`, `var`, assignment, call, name, string, sequence) and its full pipeline, with these simplifications:

- The resolver is one recursive walk that creates a fresh upvar entry for every reference, as the real `NameResolver` does, so a name used twice appears twice in the upvar list.
- A discarded `if` tests a temporary instead of the destination, because the real compiler passes `DISCARD` down as the condition register. The `discard` example relies on this.
- `var` and local assignment copy from the local to a different destination with `MOVE`, as in the real compiler; the equal-destination case is skipped rather than compared, which no example reaches.
- The VM closes no upvalues on return. No example returns a closure, and the real VM's `RETURN` closes open upvars; here an upvalue is just the absolute stack index of a captured register.
- Values are integers, strings and closures, and truth is an integer nonzero. Real Bulfinch tests a condition by whether it is a non-empty string, so every value that is not a non-empty string, closures included, is false there.
- There is no garbage collector, no `for`, no `while`, no boolean operations and no error handling. Recursion and tail recursion through closures stand in for loops.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to `Compiler.java`, `NameResolver.java` and `VM.java`, which files were read and which were not, the deviations in detail, and a comparison with `distilled/luac` and `distilled/puc-lua`.