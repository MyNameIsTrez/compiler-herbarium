# cranelift

A cut-down version of the acyclic e-graph (aegraph) middle end of Cranelift: pure instructions leave the layout, a scoped GVN map over the dominator tree turns them into e-classes, directional rules add other representations as union nodes, cost-based extraction picks one, and elaboration writes the chosen nodes back under their dominators.

## The idea

The layout of a CLIF function holds both the side-effecting skeleton and the pure arithmetic. The aegraph pass removes the pure instructions from it entirely, so afterwards a block contains only its terminator, its stores, its calls and the loads that are not pure, and every pure value is a node hanging off the skeleton. That removal is what makes the e-graph acyclic: a pure node can only refer to values that already existed when it was created, so it can never be used below its own definition.

- **The GVN map is scoped, by the block where a value becomes available.** A pure enode is identified by its opcode, type and operands, so `n * 3` written twice becomes one e-class. The map lives on the current dominator-tree path: visiting a block pushes a scope, leaving a subtree pops the entries made below it. An entry is written at the scope of the block where its value becomes available, the latest of its operands' available blocks. A value available only inside one arm of an `if` is therefore not visible in the sibling arm, while a value whose arguments all come from the entry block is visible in both arms and in the loop. Constants are always written at the root scope, which is why the loop body can reuse the `1` from the entry block.
- **Rules are directional.** A rewrite may only produce something no worse than what it replaces. A rule that drops a use, such as `x * 1 -> x`, must subsume the old enode: the e-class is narrowed to the right-hand side, so the dropped operand can never be chosen for a use where it is not available. Rules that keep every representation, such as `x * 8 -> x << 3`, create a union node. The e-class is then a tree of union nodes whose leaves are the different ways to compute the same value.
- **A union node records where the e-class is available.** Every rule builds its new form from the original enode's operands, so the new node is available in the same block, and the union keeps that block. A representation that exists only inside a loop therefore stays inside the loop.
- **Extraction prices each representation.** The cost of a pure node is its opcode cost (constants 1, add, sub and shift 3, multiply 10, anything else 4), multiplied by 1024 for every loop that dominates its block, plus the cost of its operands. A union picks the cheaper child; a tie keeps the first. The result is one value per e-class.
- **Elaboration places the survivors.** Walking the elaborated blocks in dominator order, every operand is demanded from its e-class, the chosen pure node is emitted in the block where it is available, and unused pure nodes are simply never demanded, so they disappear.

The examples are hardcoded as the builder calls a CLIF front end would make. They are checked against the Lua programs in [`examples/`](examples/), and the intermediate form after each stage is in `dumps/<example>/stages.txt`.

The `gvn` example computes `n * 3 + 1 + k` in both arms of an `if` and again in the loop body, with `k` read through a load whose memflags promise `readonly`, `notrap` and `can_move`. The load is pure for the e-graph, so the whole expression is one e-class available at the entry block and the loop body reuses it. The `rewrite` example keeps `x` opaque behind an identity function and then shows every rule firing: reassociation, constant propagation, `x * 8` and `x * 2` strength reduction, `x * 1`, `x + 0`, `x - 0`, `x - x`, and a chain of seven nested adds.

The `saturate` example is the stress case: every value is written in several spellings, so 45 rewrites fire (13 of them subsuming) and 32 union nodes are built, the identity rules subsume a class whose root is already a union, congruence turns the enodes built on the merged operands into GVN hits, and each of twelve doublings unions the doubled and the shifted form of its operand, which is the union root the previous doubling produced. The e-classes therefore nest twelve deep, extraction prices a class whose representations cost up to 98, and the dump shows the thirteen three-representation classes and the growing cost of the chain.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_clif` | Prints the hand-written typed function with its block parameters, pure and effectful instructions |
| `stage_egraph` | Computes the dominator tree and loop depths, empties the pure instructions out of the layout, deduplicates and rewrites them through the scoped GVN map, and prints the e-classes as union trees |
| `stage_extract` | Assigns each representation its cost and picks the cheapest one per e-class |
| `stage_elaborate` | Demands the chosen nodes from the skeleton, places each one in its available block, and drops the pure nodes nobody uses |
| `stage_run` | Interprets the elaborated function and prints its output |

## What it leaves out

No lexer or parser: each example is a hardcoded sequence of builder calls. No ISLE: the rules are a small hand-written table instead of compiled rewrite rules. No x86-64 lowering, instruction selection or register allocation: the elaborated function is interpreted, so there is no `code.bin`. No call inlining, no alias analysis beyond the `readonly, notrap, can_move` test, no CFG simplification after a rewrite, no skeleton GVN of mergeable instructions, and no e-class size limits or rewrite-depth limits.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to Cranelift's `egraph` pass, the files that were read and the ones that were not, and what was dropped or simplified.
