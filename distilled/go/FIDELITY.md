# Fidelity: go

Real design being mimicked: the escape analysis of the Go compiler (`cmd/compile/internal/escape`).

Reference material used:

- Source: [golang/go](https://github.com/golang/go) at `26a3c1f26e117eba697ef4ad87dd487aea46e58d` (HEAD of the default branch when fetched; files from `src/cmd/compile/internal/`). Files read: `escape/graph.go` (location, edge, hole, `flow`, `teeHole`), `escape/solve.go` (`walkAll`, `walk`, `outlives`), `escape/leaks.go` (the leak encoding), `escape/call.go` (`call`, `tagHole`, `mergedTagHole`), `escape/escape.go` (`Batch`, `initFunc`, `walkFunc`, `flowClosure`, `finish`, `paramTag`, `reportLeaks`), `escape/expr.go` (address-of, dereference, conversion to interface, slice literals, closures), `escape/assign.go`, `escape/stmt.go` (loops, return, declarations).
- Not read: `ir.VisitFuncsBottomUp`, `ir.ContainsClosure`, `ir.ReassignOracle` and the `rewriteWithLiterals` path that uses it, `escape/utils.go` in detail, `escape/alias.go`. `ssa/compile.go` and `ssa/regalloc.go` in this tree are small stubs, so the SSA passes and register allocation were not read and are not in this entry.
- Not built or run: the real compiler was not compiled, so its `-m` output was not compared with this entry's.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_source` | Parsing | `syntax`, `noder` | The Lua source of the example, shown as text | The parser: the source is not read by anything |
| `stage_build` | Type checking and IR construction | `typecheck`, `noder` | The program as a typed tree and its Go listing | See below |
| `stage_escape` | Escape analysis | `escape/escape.go` (`Batch`), `escape/solve.go`, `escape/call.go` | Locations, edges weighted by derefs, a walk from every root, `outlives` with loop depth, parameter tags carried from callees to callers, closures as address-of edges, boxes and slice literals as allocation sites, the verdict messages | See below |
| `stage_run` | Code generation and the runtime | `walk`, `ssagen`, the runtime allocator | Each allocation placed on the stack or the heap as decided, and a check that no stack pointer outlives its frame | The real stages; this is a small interpreter of my own |

## Deliberate deviations

- The typed trees are built by hand per example. There is no front end and no inlining. The Lua-as-`any` lowering is my own.
- Batches (the strongly connected components of the call graph, callees first) are listed by hand. The real compiler computes them with `ir.VisitFuncsBottomUp`.
- Leaks track only the heap. The real bitset also has a bit per result and a bit for mutations and calls. Results are treated as escaping here, and parameters are all pointer-carrying, so no tag is skipped for scalars.
- No expression is forced to the heap for its own size. The real `Batch` also flows every location whose expression must be heap allocated, such as a large slice (`HeapAllocReason` in `escape/utils.go`), to the heap before it walks.
- A closure always captures by reference. The real compiler captures by value a variable that is never reassigned and is small, and tracks `reassigned` and `captured`.
- The solver relaxes all edges until nothing changes. The real one keeps a queue of locations and skips edges whose source already escapes.
- `outlives` has no rule for closure containment, and `flow` has no fast path and no self-assignment filter.
- One parameter and one result per function. No address-of expressions in the source, no maps, `append`, `go`, `defer` or `unsafe`. A `return` inside a loop is not supported.
- `Println` stands in for `fmt.Println`: it stores its first element in a global, so its parameter's content leaks.
- Messages have no source positions.

- `shift` does not abort when a hole would move past one address or one dereference (`derefs < -1` or past the dump table), where the real `escape.go` calls `base.FatalfAt`; the examples never build such a hole, so the dump table would be indexed out of bounds if one did.

## Regenerating expected.txt

Every `examples/<name>/expected.txt` is the output of real Lua 5.4 on that example's `program.lua`, so it does not rest on this entry. Never edit one by hand. From the repository root:

```
for d in distilled/go/examples/*/; do lua5.4 "$d/program.lua" > "$d/expected.txt"; done
```

`scripts/check-expected.sh` re-runs the oracle for every entry and fails if a file differs.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-11 | The agent that wrote the entry (self review, no independent reviewer) | The source files listed above, and the entry's own dumps | Checked when the entry landed, before the independent review was added |
| 2026-11-29 | An independent review (subagent, different session from the author) | `escape/{graph,solve,leaks,call,escape,expr,assign,stmt,utils,alias}.go`, `ir/scc.go` and `ir/func.go` at 26a3c1f, plus the entry's five dumps | The mapping and the listed deviations hold. Corrected `walkOne` to `walk` (no such function at this commit), the README's claim that a dump dies on a dangling stack pointer (the check never fires), and added the missing deviation for `HeapAllocReason`; the not-read note now names `ir.ReassignOracle` and `rewriteWithLiterals` |
