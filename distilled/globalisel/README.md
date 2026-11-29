# globalisel

A cut-down version of LLVM's GlobalISel pipeline: generic machine IR is legalized by a rule table, virtual registers are given a register bank by a Fast pass and by a Greedy pass, and the result is selected to a made-up target and interpreted.

## The idea

GlobalISel exists because SelectionDAG legalizes types and operations in separate phases over a DAG of its own, which costs a second intermediate representation and keeps optimization to one basic block at a time. Its answer is a pipeline of passes over an IR that already looks like machine code but still has unlimited virtual registers and no register classes.

- **The IR is generic machine IR.** A virtual register carries a type (`s8`, `s16`, `s32`, `s64`, `ptr`, `f64`) and nothing else: no register class, no assigned bank, no instruction encoding. Every example starts in this form.
- **Legalization is a rule table, not a pattern matcher.** The rules are consulted per instruction, top to bottom, and each one answers with an action: the instruction is already legal, widen its scalar to a wider type, lower it to a sequence, or call a library routine. A rule that matches applies its change, and the rule table restarts from the top, so rules compose; the entry runs that fixpoint.
- **Widening rewrites the operation, not the type of its result.** An `s8` add becomes two `G_ANYEXT` sources, an `s32` add and a `G_TRUNC` back. The high bits are unconstrained, so the flags of the widened add are cleared. This is why legalization is per instruction and can look at the operands it just produced.
- **Lowering is where target knowledge enters.** A multiply by a small constant becomes shifts and adds, and a multiply by anything else becomes a call to `__mul`. A pointer add becomes integer add of two converted operands and a conversion back. Float-to-int becomes `__fixdfsi`.
- **Register banks are the first allocation decision.** A value in `gpr` can hold a pointer or a load result, `sgpr` holds an integer scalar of any width, and `fpr` holds a float. Giving a bank too early would bake the target in; giving it too late loses the chance to avoid copies. RegBankSelect sits between legalization and selection for exactly that reason.
- **Fast and Greedy are two strategies over the same table.** Fast takes the target's default mapping and repairs every operand that landed in another bank. Greedy evaluates every mapping the table offers for the instruction, adds the local cost and the cost of repairing each operand, and takes the cheapest, so `banks` needs one copy where Fast needs two.
- **Selection is a table.** Once an operation is legal and its operands have banks, the target opcode is a function of the generic opcode and the types, and the register names come from the bank. The entry interprets the selected code instead of encoding it.

The entry is checked against the seven programs in [`examples/`](examples/). Five are the ones `distilled/clang` uses, unchanged, so the two entries can be compared. `legalize` exercises the three actions and `banks` exercises a cheaper Greedy mapping. Each stage's dump is in `dumps/<example>/stages.txt`. There is no `code.bin`: the selected code is interpreted.

## Stages

| Stage | What it does |
|-------|--------------|
| `stage_mir` | Builds the generic machine IR of each function: typed virtual registers, blocks, PHIs, and the calls in the program |
| `stage_legalize` | Runs the rule table over every function to a fixpoint, printing the IR after each rewrite |
| `stage_banks` | Runs RegBankSelect twice, Fast then Greedy, inserting `G_COPY` repairs, and keeps the Greedy result |
| `stage_select` | Maps each legal generic instruction to a target opcode and names the registers by bank |
| `stage_run` | Interprets the selected code and prints the program's output |

## The rule table

| Rule | Action |
|------|--------|
| `G_ADD`, `G_SUB` on `s32`, `s64` | legal |
| `G_ADD`, `G_SUB` on `s8`, `s16` | `WidenScalar` to `s32` |
| `G_ADD`, `G_SUB` on `ptr` | `Lower` to integer add of two converted operands |
| `G_MUL` on `s64` | legal |
| `G_MUL` on `s8`, `s16`, `s32` | `Lower`: shifts and adds when one operand is a small constant, otherwise `__mul` |
| `G_FPTOSI` | `Libcall` `__fixdfsi` |
| everything else | legal |

The order in the table matters: the first rule that matches decides the action, and a rewrite goes back through the whole table. That is the whole of the legalizer.

## What it leaves out

No combiner, no CSE or DCE, no DAG, no scheduling, no encoding. The rule table has five actions where GlobalISel has ten, and no predicate or composite rule. Legalization runs bottom-up in each block to the fixpoint, but the artifacts (`G_TRUNC`, `G_ANYEXT`) are not collected and combined at the end. RegBankSelect has Fast and Greedy but no Global mode, and the cost model is a copy count, not a frequency-weighted instruction cost. Selection is a total function of the opcode and the types, with no partial patterns or fallbacks.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to GlobalISel's source, which files were read and which were not, and what was dropped.
