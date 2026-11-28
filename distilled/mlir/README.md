# mlir

A cut-down version of MLIR's dialect conversion for a module of nested regions: a legality target, a type converter that turns one tensor into four scalars, conversion patterns that rewrite the module against it, and a rollback when a pattern leaves an operation the target still rejects.

## The idea

MLIR has no fixed set of operations. A module is a tree of operations, each carrying its own regions of blocks, and a dialect says what an operation means. Lowering to a target is therefore not a fixed sequence of passes but a legalization: say which operations the target accepts, and let patterns rewrite the rest until every operation is legal.

- **An operation holds regions, a region holds blocks, and a block holds operations.** There is no CFG-wide PHI: a block takes its incoming values as arguments, and `scf.if`, `scf.while` and `tensor.map` each carry their own regions. Every value is typed, and the module prints in the generic form `"name"(%operands) ({regions}) {attributes} : (types) -> (types)`.
- **The target is a legality question.** `func`, `arith` and `scf` are legal; every `tensor` operation is illegal because the target has no tensor type. Two operations are only dynamically legal: a `func.func` whose entry block still takes a `tensor<4xi32>`, and an `arith.muli` whose two operands are constants, which has to be folded.
- **The type converter is 1:N.** One `tensor<4xi32>` becomes four `i32` values, in element order. `i32` and `i1` map to themselves.
- **A pattern replaces an operation and records what each old value became.** The signature pattern turns the entry block argument into four arguments and remaps the tensor uses. The map pattern clones the body once per element, so `tensor.map` and its single tensor value are replaced by four scalar chains. The extract pattern picks one of the four values. The fold pattern replaces an `arith.muli` of two constants by one constant.
- **Failure is all or nothing.** A pattern can produce an operation that is still illegal. In `rollback` the body of the map contains a `tensor.splat`, so the cloned body leaves a `tensor.splat` in the parent block, no pattern covers it, the legalizer prints the diagnostic, and every completed rewrite is undone. The module runs unchanged.

The entry is checked against the seven programs in [`examples/`](examples/). The module after each stage, the legality of every operation, every pattern application with its remappings, and the rollback are in `dumps/<example>/stages.txt`. The interpreter produces no machine code, so there is no `code.bin`.

The `unroll` example takes a `tensor<4xi32>` argument, maps `x + 2 * 3` over it, and extracts all four elements, so the dump shows the 1:N signature conversion, the fold, the four body clones and the four element picks. The `rollback` example is the same shape with a `tensor.splat` in the body, and its dump shows six completed rewrites, the diagnostic for the seventh operation and the module exactly as it was built.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_ir` | Builds the module and prints it in generic operation form |
| `stage_target` | Declares the legal dialects, the dynamic cases and the type converter, then classifies every operation and lists the values the converter changes |
| `stage_convert` | Applies the patterns, records every rewrite and remapping, and either commits the converted module or rolls all of it back |
| `stage_run` | Interprets the module, converted or rolled back |

## What it leaves out

No parser and no verifier: each example is a hardcoded builder for one module. No pass manager, no op traits or interfaces, no symbol tables, no fold hooks and no canonicalizer. The conversion uses a preorder pass over the operation tree with a small fixed pattern list instead of the real cost-based legalization graph, and the patterns only clone body operations that have no regions of their own. A rolled-back operation is reported when the pass over the operations the patterns produced reaches it, not inside the pattern application itself.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to MLIR's source, which files were read and which were not, what was dropped, and how the dumps compare with the real dialect conversion.
