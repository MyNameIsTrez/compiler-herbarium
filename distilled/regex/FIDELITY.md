# Fidelity: regex

Real design being mimicked: RE2's regular expression engine: the pattern tree, its simplification, Thompson construction into an NFA program, and the Pike VM that runs the program with one thread per live alternative. RE2 does not ship a backtracking engine; the recursive matcher in this entry is the contrast from Russ Cox's article, not a copy of anything in the repository.

Reference material used:

- Source: [google/re2](https://github.com/google/re2) at commit `2da0056814cf180480a19f5cf811e7e1c054bf6d`. Files read: `re2/regexp.h`, `re2/regexp.cc`, `re2/simplify.cc`, `re2/compile.cc`, `re2/prog.h`, `re2/prog.cc`, `re2/nfa.cc`. Files skimmed: `re2/dfa.cc` and `re2/onepass.cc`, only to see where they sit in the pipeline.
- Articles read in full: Russ Cox, [Regular Expression Matching Can Be Simple And Fast](https://swtch.com/~rsc/regexp/regexp1.html) and [Regular Expression Matching: the Virtual Machine Approach](https://swtch.com/~rsc/regexp/regexp2.html).
- Not read: `re2/parse.cc` (this entry parses its own fixed patterns), `re2/re2.cc`, `re2/bitstate.cc`, the Unicode tables and case folding, the prefilters, and `re2/testing`. The real RE2 was not built, so no output from the real binary was compared; the comparison below is against the read source and against GNU `grep -E`.

## Stage mapping

| Stage in this entry | Real stage name | Where it lives in the real source | Kept | Dropped or simplified |
|---------------------|-----------------|-----------------------------------|------|-----------------------|
| `stage_pattern` | The `Regexp` tree after parsing | `Regexp` and its opcodes in `regexp.h`, `Regexp::ParseState` in `regexp.cc` | One node kind per construct: byte literal, byte class as a range list, `.`, concat, alternate, star, plus, quest, counted repeat, capture, begin text and end text. Captures are numbered left to right and use the slot pair `2n` and `2n+1` | The parser, which was not read. The examples are pattern strings parsed by a small recursive descent parser written for this entry, so escapes, named groups, lazy quantifiers, `{n,m}`, word boundaries and Perl character classes do not exist. A class is kept as a range list rather than RE2's parsed char class flags |
| `stage_program` | `Simplify` then `Compile` to a `Prog` | `Simplify`, `CoalesceWalker` and `SimplifyRepeat` in `simplify.cc`; `Compiler::Cat`, `Alt`, `Star`, `Plus`, `Quest`, `Capture`, `ByteRange`, `EmptyWidth`, `Match` and `Compiler::CompileToProg` in `compile.cc`; `Prog::Inst` and `Prog::Dump` in `prog.h` and `prog.cc` | `{n}` expanded to `n` copies, nested concats and alternates coalesced, the empty string dropped as the identity of concatenation, nullability computed bottom up, and a star over a nullable body rewritten as `(body+)?` (RE2 does the rewrite in `Compiler::Star`; this entry computes nullable in the simplifier and applies it in `compile_star`). Thompson fragments with a begin pc and a patch list of dangling exits, the split and jump of an alternation in priority order, the split and back edge of a star, byte ranges, save slots, empty-width assertions and one final Match | The whole `Prog` optimizer, so `nop` instructions stay in the listing. No char class range merging, no alternation factoring, no `kRegexpAnyChar` byte-class conversion, no case folding, no `Capture` elision, no onepass or DFA preparation, no `kInstAltMatch` match-first shortcut, no reverse program. Instruction counts are bounded by fixed arrays rather than a `PODArray` |
| `stage_pike` | `NFA::Search` | `NFA::AddToThreadq`, `NFA::Step` and `NFA::Search` in `nfa.cc` | A list of threads in priority order, each with its own capture slots. The epsilon closure is followed with an explicit stack and a pc is entered at most once per position. A match records the candidate and later starts are culled, so the result is leftmost; threads with the same start keep running, so the result is longest. The closure explores the first arm of a split before the second. The step count is the number of closure states and byte transitions | The refcounted thread pool and the `PODArray` reuse (threads are copied into fixed arrays), the `kInstAltMatch` shortcut, prefix acceleration, `anchor_start` and `anchor_end` program flags, empty-width flags other than begin text and end text, the context string for word boundaries, `endmatch`, and the DFA, one-pass and bit-state engines, which are not built |
| `stage_backtrack` | The naive recursive backtracker, not part of RE2 | The Spencer style engine in the first Cox article | Depth-first search over the same program: first arm then second, captures saved and restored around a save slot, and the longest end recorded from each start | It is not in RE2 at all. The path guard that refuses to visit the same `(pc, position)` twice on one path is this entry's own addition, so a nullable loop such as `(a?)*` terminates. A real backtracker handles that differently or loops, so some of its exponential work is cut; the `blowup` example still shows the remaining blowup |
| `stage_run` | The match bounds a caller gets back from `Prog::SearchNFA` | `NFA::Search` in `nfa.cc`, which fills the `submatch` spans | The leftmost start and the longest end for every haystack, printed as `pattern <index> <start> <end>` | Only the bounds, not the submatch spans, are on stdout. Captures are visible in the stage dumps instead |

## Deliberate deviations

- ASCII bytes, not UTF-8 runes. A literal, a class and `.` all stand for one byte, and `.` is `[0x00-0xff]` without RE2's newline option.
- Leftmost-longest always. That is the POSIX choice of `grep -E` and matches RE2's `longest` mode, not its default leftmost-first mode. Submatch values are the ones the winning thread carried; POSIX has extra rules for submatches that are not implemented.
- No `{n,m}`. Repetition is exactly `{n}`, expanded during simplification. There is no lazy quantifier syntax.
- No parser for the full syntax, as listed above. A malformed pattern is not handled: the seven patterns are fixed and each one is well formed.
- The backtracker is a deliberate extra stage. RE2's point is that it is not needed, so the entry runs both over the same compiled program and prints both step counts.
- The backtracker's path guard is an addition, not a simplification. Without it the naive engine would recurse forever on a nullable star; with it, the `blowup` pattern still takes 3.9 million steps against the Pike VM's 1392.
- One Match instruction and pc deduplication together mean at most one match candidate per position, which is why the candidate is recorded without comparing starts. The start is already leftmost because later seeds stop once a match exists and later threads are culled at the step.
- No `Prog::Optimize`, so every empty regexp is a visible `nop` instruction rather than being threaded away.

## Comparison with the real engine and with grep

- The thread ordering, the pc deduplication, the capture copy per thread and the culling of later starts follow `NFA::AddToThreadq`, `NFA::Step` and `NFA::Search`. The entry builds the closure at the current position and then consumes the byte; RE2 steps the current list and seeds afterwards. The two orders visit the same states.
- The nullable star rewrite is exactly `Compiler::Star`'s `Quest(Plus(a))` for `a.nullable`, and the `(body+)?` program shape in `dumps/star/stages.txt` matches the instructions that rewrite produces.
- The simplification keeps the parts of `Simplify` this entry can show: `SimplifyRepeat`'s expansion, `CoalesceWalker`'s flattening, and the empty concatenation identity. It does not keep the char class simplifications or the rewrite rules for factored alternations.
- GNU `grep -E -o -b` was run on every haystack with the same pattern. The start and end agree on all 18 haystacks, including the three no-match cases. `a|ab` on `ab` is `0 2` in both, which confirms the leftmost-longest choice.
- The step counts are the entry's own measure (closure states plus byte transitions for the Pike VM, recursive calls for the backtracker), not a RE2 counter. They are compared only with each other.

## Regenerating expected.txt

Each example's `program.lua` is the independent oracle. Regenerate all seven from the repository root with:

```sh
for d in distilled/regex/examples/*/; do (cd "$d" && lua5.4 program.lua > expected.txt); done
```

Then the entry must reproduce the files with `./a.out <example>`.

## Review

| Date | Reviewer | References given to the reviewer | Result |
|------|----------|----------------------------------|--------|
| 2026-11-28 | The agent that wrote the entry (self review, no independent reviewer) | The source files listed above, the two Cox articles, the Lua oracle of every example, and GNU `grep -E` output for every haystack | The program shape, thread ordering, capture handling and nullable star rewrite were compared with `compile.cc` and `nfa.cc`, and every haystack's bounds with `grep -E`. The real RE2 was not built and its parser and Unicode code were not read, so the syntax and the submatch rules beyond the whole match were not checked against the real engine. An independent review is still open |
The dumps are byte-identical between gcc and clang: every call that can have a side effect (instruction or node allocation, tree simplification, stage printing) is one call per statement, never two in one argument list, declaration list, initializer list or pair of sibling operands, so neither compiler's evaluation order can change the listing.
