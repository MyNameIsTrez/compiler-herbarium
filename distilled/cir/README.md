# cir

A cut-down ClangIR (CIR): a typed, structured IR whose `if`, `loop`, `switch`, `scope` and cleanup scopes hold nested regions, whose records stay first class until a late x86-64 System V call-conv pass, and whose flattening pass turns the regions into a CFG that gives every cleanup scope one shared destination slot.

## The idea

CIR sits between the AST and LLVM IR. The interesting part is not the syntax of the operations but what keeps working while the program is still structured:

- **Control flow is nested.** `cir.if`, `cir.loop`, `cir.switch` and `cir.scope` contain regions, and a region ends in `cir.yield`, `cir.break`, `cir.continue` or `cir.return`. There is no basic block until the flattening pass.
- **Records survive late.** A record has 8-byte fields. It is a real value that can be loaded, stored, passed and returned. Only the ABI pass decides how it travels: a record of up to two eightbytes is coerced to one scalar argument per field, and a larger one is passed by pointer (`byval`) and returned through a hidden destination pointer (`sret`).
- **The ABI pass classifies everything first.** Every function signature and every call is classified into INTEGER and SSE eightbytes before any of them is rewritten, so a caller and its callee cannot disagree. The rewrite happens while the regions are still nested.
- **A cleanup scope keeps one cleanup for its normal and early exits.** Its body may fall out normally or return; each of those two exits stores a destination id into one slot that lives in the entry block, and both branch to the same cleanup region. After the cleanup, a `switch` on the slot goes to the continuation or to the function's return block. A normal fall-out and an early return therefore share both the cleanup code and its dispatch. A `break` or `continue` in the body is not routed through the cleanup (see [FIDELITY.md](FIDELITY.md)).
- **Flattening is the last structured step.** Regions become blocks, yields become branches, a loop gets condition, body, step and exit blocks, a switch gets a dispatch block and one block per case, and a ternary becomes two arms that write a temporary.

The examples are hardcoded as the CIRGen calls that would produce them. The entry is checked against the programs in [`examples/`](examples/). The IR after each stage, the ABI classification, the flattened CFG, the frame layout and the encoded bytes are in `dumps/<example>/stages.txt`, and the machine code is in `dumps/<example>/code.bin`.

| Example | What it exercises |
|---------|-------------------|
| `hello` | A call to a native routine, no values |
| `arithmetic` | Constants folded by the simplify pass |
| `branch` | An `if` with two yield arms |
| `call` | A recursive call and a one-armed `if` |
| `loop` | Condition, body and step regions |
| `struct` | Two-field records coerced to INTEGER and SSE, a 24-byte record byval and sret, a ternary, a switch, a record parameter that is not first, and a call whose argument is a parameter |
| `cleanup` | A loop with break and continue, two sequential cleanup scopes, a normal exit and an early return, and a void function with no return statement |

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_cir` | Writes the structured CIR: types, constants, arithmetic, comparisons, allocas, loads, stores, calls, records, `scope`, `if`, `loop`, `switch`, `ternary`, cleanup scopes and yields |
| `stage_simplify` | Folds binary operations on constants, a ternary with a constant condition, and a constant `if`; scopes stay for the flattening pass |
| `stage_abi` | Classifies every signature into x86-64 SysV eightbytes and rewrites parameters, returns and call sites, still nested |
| `stage_hoist_allocas` | Moves every alloca to the entry region, in the order it was written |
| `stage_flatten` | Lowers regions to blocks, with the destination slot and the dispatch switch for cleanup scopes |
| `stage_emit` | Selects each flat operation into x86-64 with every value in a stack slot, encodes the bytes and runs `main` |

## What it leaves out

No lexer, parser or AST: the examples call the builder directly. No target lowering, C++ ABI, exception handling, goto solving or empty-branch folding. Records have only 8-byte fields, and the ABI classifier handles no unions, bit-fields, vectors, `long double` or variadic calls. Cleanup scopes are the `normal` kind only, and they must be sequential rather than nested. The back end is a deliberately small stack-slot emitter that repeats the shape of `distilled/clang`, not LLVM: there is no LLVM IR, no instruction selection DAG and no register allocator.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to the real CIR passes, which files were read and which were not, and what was dropped.