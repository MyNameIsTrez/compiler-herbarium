# Fidelity: c--

Real design being mimicked: C--, the portable assembly language of Norman Ramsey, Simon Peyton Jones and Christian Lindig, as specified by the 2.0 specification and implemented by Quick C--.

Reference material used:

- Specification: *The C-- Language Specification*, Version 2.0 (CVS Revision 1.128), February 23, 2005. Read: sections 1 to 6 (introduction, fundamentals, syntax, top-level structure, procedures and statements) and section 8 (the run-time interface: activations, stacks and continuations, walking a stack, the numbering of variables and continuations, and the location coding). Not read: section 7 (Expressions) beyond the forms used in the examples of sections 1 and 6, and section 9 (the FAQ).
- Source: [nrnrnr/qc--](https://github.com/nrnrnr/qc--) at `ec56191b669729e7ce8181a2bd97a912842ea716` (the archived default branch, `new release notes`). Files read: `doc/index.nw` (module order and the shape of the compiler), `src/preast2ir.nw` and `src/ast2ir.nw` (the AST and its translation to IR), `rtl/rtl.nw` (register-transfer lists), `src/runtimedata.nw` (the frame data emitted for the runtime), `src/spans.nw` (the record that becomes frame data), `runtime/pcmap.nw` (the pc map and its location coding), `runtime/runtime.nw` (walking the stack and the `caller vfp = callee vfp + inalloc - outalloc` formula), `src/call.nw` and `src/x86call.nw` (calling conventions), `src/placevar.nw` (placing variables in registers or frame slots), `src/vfp.nw` (the virtual frame pointer), `src/memalloc.nw` (allocating the frame block), `interp/test/cut.c--` (a `cut to` test) and `interp/underflowhandler.nw`.
- Not read: the lexer and parser (`src/parser.nw`), Quick C--'s liveness analysis (`src/live.nw`, `src/liveset.nw`), its CFG modules (`src/cfg.nw`, `src/cfgutil.nw`, `src/cfgx.nw`), instruction selection with camlburg, the back ends other than the x86 calling convention, the Cmm/PAL runtime library, the test interpreter (`src/interp.nw` and the `interp/` runtime), and the rest of the test suite. No paper was read beyond the specification.
- The real Quick C-- was not built or run for this entry. The comparison below is by reading the source, not by producing its intermediate forms.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_program` | The AST of a compilation unit | `src/preast2ir.nw` and `src/ast2ir.nw` (the AST each consumes), `doc/index.nw` (where parsing sits) | The forms the examples use: the target directive, imports, a data section, procedures with typed parameters and locals, labels, `if` and `goto`, calls with several results, `jump`, `return`, `cut to`, and continuation declarations | The lexer and parser. The AST is written by hand by one builder per example. No constants, type definitions, global registers, span or alignment directives, nested procedures or foreign calling conventions |
| `stage_cfg` | AST to IR: a CFG whose blocks hold RTL and whose edges are separate | `src/ast2ir.nw` (the translation), `rtl/rtl.nw` (the register transfers) | Basic blocks with ordered effects (assignment, store, call), a terminator per block, labels and join blocks, a call split at the call site, and continuations as entry blocks with their own bodies | Only the flat statements the examples need. No `switch`, `with`, `save`, spans or nested procedures. Quick C--'s CFG and Zipcfg modules were not read, so edge placement and block ordering are this entry's own |
| `stage_frame` | Frame layout, calling conventions and the frame data recorded for the runtime | `src/placevar.nw`, `src/vfp.nw`, `src/memalloc.nw`, `src/call.nw`, `src/x86call.nw`, `src/spans.nw`, `src/runtimedata.nw`, `runtime/pcmap.nw`, `runtime/runtime.nw` | A backward liveness analysis over the CFG, each local placed in a register or at an offset from `vfp`, one incoming and one outgoing deallocation size per procedure, a frame-data record for every block, the locations of live pointer locals, continuation blocks with their parameter locations, and the `caller vfp = callee vfp + inalloc - outalloc` stack-walk formula | The automaton-based variable placement and the calling-convention automata. No register allocator, spilling, stackdata labels, spans, guards or pc map index. Each block gets one map, not one per return address. Locations are only register or offset; a dead local is simply absent instead of encoded as DEAD |
| `stage_run` | The C-- test interpreter, together with the front-end runtime | `interp/test/cut.c--` (the shape of a `cut to` continuation), `interp/underflowhandler.nw` (the run-time side of a continuation) | Activations with registers and slots, a call that suspends one activation, a `jump` that replaces it, a `return` that resumes the caller, a `cut to` that destroys younger activations and resumes a continuation, and a stack walk at a collection point | Quick C-- selects machine code; this stage interprets the CFG and emits no `code.bin`. The activation stack is an array and a continuation is an index into a per-activation table. The collector, the heap and the `print_int`, `print_string` and `alloc` primitives stand in for a front-end runtime and are not Quick C-- code. The test interpreter itself was not read |

## Deliberate deviations

- The front end is hardcoded rather than parsed, because the repository leaves out tokenizers and parsers. Each example has one builder that writes the AST a C-- front end would hand over.
- `stage_run` interprets the CFG instead of selecting instructions. This follows `distilled/ghc`, which interprets STG in place of generating Cmm. The entry therefore writes no `code.bin` and never shows machine code, register allocation or an assembly encoding.
- One calling convention for everything: the callee deallocates, so `inalloc` and `outalloc` are related by one formula for calls, jumps and returns. Quick C-- deallocates a normal call in the caller and a tail call in the callee. The uniform rule keeps one stack walk for every frame and makes the frame data easier to read, at the cost of differing from the real ABI.
- Variable placement is a single-block test: a local used in exactly one block stays in a register, and every other local gets a frame slot. Quick C-- uses an execution-estimate automaton (`src/placevar.nw`) and a register allocator, neither of which is reproduced.
- The frame data is one stack map per block. Quick C-- records a pc map keyed by return address, with spans, stackdata labels and continuation block sizes. Here a block's map lists the live pointer locals that the collector may read, and nothing else.
- A continuation is an index in a fixed per-procedure table of at most two entries, addressed as `CONT_BASE + activation * 64 + index`. In C-- a continuation is a pointer to a live frame, and the runtime can create one. This entry only lets the program name one with `continuation` and pass it as a `bitsp`.
- The memory model is fixed: 32-bit little-endian words and pointers, an eight-cell heap of two-word cells at `HEAP_BASE`, data strings at `DATA_BASE` and continuation values at `CONT_BASE`. There is no alignment, no endianness or pointer-size generality, no global register, no foreign call and no second stack.
- The collector runs only when the arena is full, not on a byte count or at a chosen allocation point. It is a mark-sweep over eight cells with no compaction, no write barrier and no cycle handling; the example lists are acyclic, so the guard against marking a cell twice cannot run.
- `alloc` takes a size argument and ignores it. Every cell is eight bytes: a value word and a next word.
- The limits are deliberately tiny: eight procedures, 32 variables per procedure, eight parameters and results, two continuations per procedure, 32 activations and 64 blocks per procedure.

## Comparison with the real tool

- Command: none. Quick C-- was not built, so no reference output was produced.
- Matches, by reading: the pipeline order from AST to a CFG of RTL blocks to frame data for a runtime; the location tags DEAD, REGISTER and OFFSET in `runtime/pcmap.nw`; the frame-data fields `inalloc`, `outalloc` and the return address in `src/spans.nw`; the stack walk that computes the caller's frame pointer from `inalloc - outalloc` in `runtime/runtime.nw`; and the meaning of `jump` and `cut to` in section 6.8 and section 8.1.
- Differs, for the reasons in the deviations: no parser, no instruction selection, one map per block instead of a pc map, one uniform callee-deallocates convention, no spans or stackdata, and an interpreted activation stack. The toy collector has no counterpart in Quick C-- at all, since collecting is the front-end runtime's job; Quick C-- only emits the data that makes it possible.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/c--/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-27 | The agent that wrote the entry (self review, no independent reviewer) | The specification sections and Quick C-- files listed above, plus the committed dumps of all seven examples | The stage order, the frame-data shape, the stack-walk formula and the `cut to` semantics were checked against the read text. The differences listed above are deliberate. The parser, the register allocator, the instruction selector and the real tool's output were not read or run, so nothing outside the read files was checked. An independent review is still open |