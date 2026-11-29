# Fidelity: ruby

Real design being mimicked: YJIT, the lazy basic block versioning JIT of CRuby, from
[ruby/ruby](https://github.com/ruby/ruby) at commit
`2a2503265809ac620f0bad89f16b8cdd52d6b101`.

Reference material used:

- Source: `doc/jit/yjit.md`, `yjit/src/core.rs` (`BlockId`, `Context`, `version_map`,
  `get_or_create_version_list`, `gen_block_series` and `gen_block_series_body`, `gen_branch`,
  `invalidate_block_version`), `yjit/src/codegen.rs` (`gen_entry_chain_guard`,
  `gen_single_block`, `gen_getlocal`, `gen_opt_plus` and `gen_putobject`),
  `yjit/src/invariants.rs` (`Invariants`, the `track_*` functions, `rb_yjit_bop_redefined`,
  `rb_yjit_cme_invalidate`, `rb_yjit_constant_state_changed` and `block_assumptions_free`),
  `yjit/src/backend/ir.rs` (the IR op list), and `insns.def` (the YARV instructions the
  examples use: locals, globals, constants, jumps, branches, calls such as
  `opt_send_without_block`, arithmetic, comparison and return with `leave`).
- Paper: Maxime Chevalier-Boisvert and Marc Feeley, "Simple and Effective Type Check Removal
  through Lazy Basic Block Versioning", ECOOP 2015 (arXiv:1411.0352), read. It is the
  source of the lazy versioning argument that YJIT implements.
- Not read: `compile.c` and the YARV compiler, the Prism parser, `vm.c`, `vm_exec.c`,
  `vm_insnhelper.c`, and `insns.def` beyond the instructions above. In YJIT, not read:
  the x86-64 back end and assembler in detail, the outlined code and exit stub machinery,
  the register spilling and `cfp->sp` writeback that keep JIT frames visible to the GC,
  `yjit.c` and `yjit.h`, `stats.rs` and `options.rs`. ZJIT is not read. No RJIT source is
  present at this commit (`rjit.c`, `rjit.h`, `rjit/` and `doc/jit/rjit.md` are absent, and
  `configure.ac` never mentions it), so there was nothing there to read.
- The real Ruby was not built from the pinned commit, and this entry emits no machine code,
  so the comparison below is structural against the read source, not a run of the real tool.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_bytecode` | YARV instruction sequences | `insns.def` (read in part), `compile.c` (not read) | A stack bytecode with locals, globals, constants, jumps, a conditional branch, calls, return, print and halt, in the order YARV would emit the corresponding instructions. `print` and `halt` are this entry's own pseudo-instructions for the call that prints and for ending `main`. Basic blocks begin at function entry, at a jump target and at the instruction after a terminator, as YJIT's `BlockId` names them by instruction index | The parser and the YARV compiler, YARV's encoding and its full instruction set, frame layout, stack-depth checks, special variables, blocks, keywords, splats, exceptions and method objects. Each example is hardcoded in the shape YARV would produce |
| `stage_versions` | Lazy basic block versioning | `BlockId`, `Context`, `version_map`, `get_or_create_version_list`, `gen_block_series` and `gen_block_series_body` in `core.rs`; the ECOOP 2015 paper | A version is made when a block is first entered. It carries one guard per local it reads at entry, and that guard list is its type context. An entry that matches no live version takes its first failing guard as a side exit and compiles a new version for the types just seen. Versions are listed per block in creation order | The `Context` object (stack shape, self type, register mapping, chain depth), stack-shape matching, entry guard chains and patch points, compilation batching, fallthrough block requests, the version limit in `limit_block_versions`, exit stubs and code patching. The reference interpreter here runs the lowered IR, not YARV, so it creates a version synchronously |
| `stage_codegen` | `gen_single_block` and the per-instruction generators | `codegen.rs` (`gen_entry_chain_guard`, `gen_single_block`, `gen_getlocal`, `gen_opt_plus`, `gen_putobject`), `gen_branch` in `core.rs`, the IR op list in `backend/ir.rs` | Each version becomes a list of typed operations. Guards come first and name their exit. A local read becomes a load, a constant or a folded global becomes a constant, the arithmetic and comparison operations become typed operations, a call names its target and arity, and a branch names both target blocks | Instruction selection, registers, frame layout, GC write barriers, inline caches, overflow fixups and code patching. Because every function declares its return type, every operation is already specialized and no type test appears after the entry guards |
| `stage_invariants` | `Invariants` and its assumption tracking | `invariants.rs` (`Invariants`, the `track_*` functions, `rb_yjit_bop_redefined`, `rb_yjit_cme_invalidate`, `rb_yjit_constant_state_changed`, `block_assumptions_free`) | An assumption table keyed by kind and local, global or callee. A version registers a type assumption per guard, a constant assumption per folded global and a method assumption per call. A store to an assumed-constant global invalidates every live version that holds the old value and records the event. The next entry recompiles, and its reason is printed | Method redefinition and CME invalidation, basic operator redefinition, constant state and stable constant names, singleton classes, escaped environments and single-ractor mode. Invalidation walks the version list instead of patching machine code and freeing blocks, and there are no block roots, no GC and no multi-ractor concern |
| `stage_run` | Executing a compiled block and leaving through an exit | The generated code and the exit path (not read) | The lowered versions are interpreted. A guard that holds falls through, a failing guard makes the block entry compile a new version and continues in it, a call pushes a frame, and print writes stdout. The stage resets and reruns to count versions, live and dropped versions, side exits and invalidations | The machine code path, side-exit stubs, interpreter state reconstruction, frame linkage, GC and the real YARV frame. The counts are this entry's own bookkeeping |

## Deliberate deviations

- The input is not parsed. Each example is a hardcoded sequence of bytecode builder calls, which
  follows the repository rule that front ends are left out.
- Values are only integers, strings and false, and false is the only falsey value. There are no
  floats, nil, arrays, hashes, objects or exceptions. Strings come from a fixed pool and
  concatenation truncates at 63 characters.
- Every function declares its return type, so every operation is statically specialized. YJIT
  has `Type::Unknown`, bails out of a block it cannot type, and guards values at their uses.
  This entry never models that path.
- Guards are entry guards on the locals a block reads. YJIT's `Context` also carries the stack
  shape and the self type, plus the register and temp mapping and the inline-block state, and
  its entry guard chain tests the PC before entering. The stack size is not a compare in that
  guard: the entry stub reads it from the frame and passes it in the context that selects a
  version.
- Global reads are folded to constants and a store drops the versions that folded them. YJIT
  tracks constants and CMEs, but it does not fold an ordinary mutable global this way. The
  folding is the device that makes invalidation visible in one small example.
- Calls are direct and a callee is never redefined. The method assumption is recorded, but no
  event invalidates it.
- A version is compiled synchronously inside the reference run. YJIT compiles on entry with
  deferred compilation, can leave a block uncompiled, and patches an entry later.
- No machine code is emitted, so there is no `code.bin`. An interpreter for the instruction
  list replaces the back end, and the run stage uses it.
- `lt` returns integer 1 for true, since only false is falsey. This models Ruby truthiness
  closely enough for the examples, but Ruby's nil is not modelled.

## Comparison with the real tool

The structural comparison below is against the pinned source; neither Ruby nor YJIT was built
or run for it.

- A `BlockId` is an iseq and an instruction index. Here a block is a function and an ordinal,
  and the label `f1:b0` is the equivalent. YJIT stores versions in a per-iseq `version_map`
  indexed by instruction; this entry keeps one flat list and filters it by block.
- `gen_block_series_body` compiles a block, adds it with `add_block_version`, and follows a
  requested fallthrough block. This entry's reference interpreter enters blocks as the program
  reaches them, and creates a version the first time one has none.
- YJIT's entry can start with a guard chain (`gen_entry_chain_guard`) that tests the PC, for
  optional parameters and exception entry, and jumps to the block body or to an entry stub.
  The stub finds or compiles a version for the current stack shape and rewrites the original
  entry to jump to the new entry it just generated. Here the version's guards on the locals are checked at entry by the IR
  interpreter, and a mismatch calls `compile_version` directly with the observed types. The
  effect, one version per observed context and a new version on a mismatch, is the same; the
  mechanism is not.
- `invalidate_block_version` removes a version from the version array, turns the block start
  into an exit, patches incoming branches and frees the block's assumptions. Here `store_global`
  marks the version dead, records the event, and the next entry sees no live match and compiles
  a recompilation. The sequence of assumption, invalidation and recompilation matches, but no
  code is patched.
- YJIT guards values at their uses as well as at entry, with fixnum and type checks around
  `opt_plus` and similar instructions. This entry's entry guards and declared return types
  remove the need for use-site checks, so its IR has none.
- The real YJIT has many more value types, inline caches, register allocation and a machine
  code backend. All of that is outside this entry.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's
`program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository
root:

```
for d in distilled/ruby/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-28 | The agent that wrote the entry (self review, no independent reviewer) | The source files and the paper listed above | The version map, entry guards, side exits and invalidation sequence were compared by hand with `core.rs` and `invariants.rs`, and the bytecode shape with `insns.def`. The parts listed as not read were not checked. An independent review is still open |
| 2026-11-29 | An independent review (subagent, different session from the author) | `doc/jit/yjit.md`, `yjit/src/core.rs`, `yjit/src/codegen.rs`, `yjit/src/invariants.rs`, `yjit/src/backend/ir.rs`, `insns.def`, `NEWS.md`, `yjit.c` and `configure.ac`, all at `2a2503265809ac620f0bad89f16b8cdd52d6b101`, and the entry's own dumps | The version map, the `Context` fields and `Context::diff`, the entry stub, `gen_single_block`, `gen_entry_chain_guard`, `gen_opt_plus`, the `track_*` invalidation paths and the YARV instructions hold against the source. Corrected the mapping: `gen_entry_chain_guard` is in `codegen.rs` rather than `core.rs`, the addition generator is `gen_opt_plus` rather than `gen_plus`, `gen_branch` is in `core.rs`, `Context` has no block handler, the entry guard tests the PC only and the stack size is matched when a version is selected, `insns.def` has no print instruction and returns with `leave`, no stack map generation appears in the read YJIT source (JIT frames are rooted through `cfp->sp`), and RJIT is absent at this commit |

## Deterministic dumps

The dumps must be byte-identical under gcc and clang, and `scripts/check-entry.sh` runs both.
C leaves the order of evaluation of function arguments and initializer lists unspecified, so
this entry never puts two calls that print or otherwise change state in one argument list or
initializer list. Every printed value is computed first or comes from a pure helper. With that
rule the two compilers produce the same bytes for every example, and the committed dumps in
`dumps/` can be regenerated with either one.