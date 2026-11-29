# regex

A cut-down copy of RE2's regular expression engine: a pattern is parsed to a tree, simplified, compiled to an NFA program, and run as a Pike VM, with a recursive backtracker beside it as the contrast.

## The idea

A regex engine answers one question: where does a pattern match in a string? The obvious way is to walk the pattern recursively and try the alternatives one at a time. That is fast when the first choice is the right one and exponential when it is not. RE2's answer is to compile the pattern to a program and run every live alternative at once, one byte at a time.

- **The pattern tree.** A node is a literal byte, a byte class, `.`, a concatenation, an alternation, `*`, `+`, `?`, a counted repetition, a capturing group, or the `^` and `$` assertions.
- **Simplification.** `{n}` is expanded to `n` copies, nested concatenations and alternations are flattened into one node, the empty string is dropped from a concatenation, and nullability is computed bottom up. A star over a nullable body is rewritten as `(body+)?`, RE2's rewrite that gives the loop the second split it needs for the right priority.
- **Thompson construction.** Every node returns a fragment: an entry instruction and a list of dangling exits. Concatenation patches one fragment's exits to the next entry, alternation adds a split in priority order (with a jump over the next arm in this entry's layout; RE2 patches the exits instead), and a star adds a split and a back edge.
- **The Pike VM.** At each byte the engine keeps a list of threads in priority order. Entering the list follows every empty transition from the thread's pc with an explicit stack, so a long `a*` cannot overflow the C stack, and drops a thread whose pc is already in the list. Each thread carries its own capture slots. A match is recorded at the current position, no thread is started to its right afterwards, and threads that started later than the match are dropped, which gives the leftmost match. Threads with the same start keep running, so the longest match from that start wins. The work is linear in the haystack for a fixed pattern.
- **The backtracker.** The same program is run by a recursive matcher that tries the first arm of a split, then the second, and records the longest end reached from each start. It is fast when the first path matches and is the engine that blows up on a pattern like `(a?){18}a{18}`. A visited `(pc, position)` guard on the current path stops a nullable loop from recursing forever.

## The stages

`./a.out <example>` prints the match for each haystack on stdout, one line per haystack: `pattern <index> <start> <end>` or `pattern <index> none`. The stages are written to stderr and committed under `dumps/<example>/stages.txt`:

- `stage_pattern` prints the parsed tree with capture numbers.
- `stage_program` prints the simplified tree, then the program: one line per instruction, with the start pc.
- `stage_pike` prints the thread list at every position, the match candidates as they appear, and the step count.
- `stage_backtrack` prints the backtracker's result and step count, so the two counts sit next to each other.
- `stage_run` is the stdout summary above.

## What it runs on

Not the five Lua programs. A regex engine's input is a pattern and a haystack, and no Lua program is a pattern, so the [`examples/`](examples/) are eight patterns: `literal`, `classes`, `alternation`, `star`, `captures`, `anchors`, `blowup` and `threads`. Each directory holds a `program.lua`, an independent matcher written directly over the pattern tree that prints the same leftmost-longest lines, and `expected.txt` generated from it with `lua5.4 program.lua > expected.txt`. The C engine must agree with the Lua oracle on every line.

The two engines tell the same story as the step counts:

- `star`, `(a?b|c?)*d`: on the 21 byte haystack the Pike VM takes 338 steps, the backtracker 144. On the same haystack without the final `d` the Pike VM takes 323 and the backtracker 1693.
- `blowup`, `(a?){18}a{18}|x*`: on 18 `a`s the Pike VM takes 1392 steps and the backtracker 3932160, about 2800 times as many, and the gap grows by about a factor of four for every two more `a`s.
- `threads`, `((a|b|...|_|~)*)@`: the alternation has 77 single-byte arms, one for each literal byte it can use, so the Pike VM's thread list holds 78 threads with their own capture slots at every position. The 64 byte haystack takes 13374 steps and its first 32 bytes take 7278, which is about 190 steps per byte plus a fixed start-up cost, so the work is linear in the haystack; the backtracker takes 411710 steps on the 64 bytes.

## Checked against grep -E

Every haystack was also fed to GNU `grep -E -o -b` with the same pattern. The first match's start and length agree with the entry on all 21 haystacks, including the eight no-match cases. This works because the entry makes the same leftmost-longest choice as POSIX `grep`: `a|ab` on `ab` is `0 2`, not the `0 1` a Perl-style leftmost-first engine would give.

## Fidelity

See [FIDELITY.md](FIDELITY.md) for the mapping to the real source, the reference commit and the list of what was dropped. The short version: ASCII bytes only, no parser for the full RE2 syntax, no DFA, no one-pass or bit-state engine, and a recursive backtracker that is not one of RE2's search engines (the repository keeps one only for testing).
