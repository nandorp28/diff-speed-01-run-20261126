# Faster makefun-diff drop-in

[![make.fun](https://make.fun/badge/diff-speed-01-run-20261126.svg)](https://make.fun/bounty/diff-speed-01-run-20261126?utm_source=github&utm_medium=readme&utm_campaign=diff-speed-01-run-20261126)
[![rank](https://make.fun/badge/diff-speed-01-run-20261126/nandorp28/diff-speed-01-run-20261126/rank.svg)](https://make.fun/bounty/diff-speed-01-run-20261126?utm_source=github&utm_medium=readme&utm_campaign=diff-speed-01-run-20261126)
[![reward](https://make.fun/badge/diff-speed-01-run-20261126/nandorp28/diff-speed-01-run-20261126/reward.svg)](https://make.fun/bounty/diff-speed-01-run-20261126?utm_source=github&utm_medium=readme&utm_campaign=diff-speed-01-run-20261126)

A faster drop-in for make.fun's own `makefun-diff` 1.0.0: same patch, byte
for byte, on every case — Myers's greedy line diff with make.fun's own
tie-break (a deletion wins when deletion and insertion reach the same
point), common prefix/suffix trimmed first, 3 lines of context per hunk.

## How it is fast

- **Native C, compiled at run time.** `main.ts` compiles `diff.c` into a
  scratch directory (the repo ships C source only, no prebuilt binary) and
  talks to it over pipes. Lines are interned to small integer ids, so
  equality is one integer compare; the search keeps one V row per edit
  distance and walks the winning path back from the far end — no per-path
  objects, no history lists.
- **Same algorithm in plain JavaScript** (`solve.js`) as a fallback: if no
  C compiler is present, or the build or the native run fails, `main.ts`
  answers every case with `solve.js` instead, so the entry still answers.

## Layout

- `main.ts` — the program the harness runs (`node /bot/main.ts`): reads
  `/input/cases.json`, answers each case, writes `/output/answers.json`.
- `solve.js` — the exact algorithm in JavaScript (fallback path); exports
  `run(input)`.
- `diff.c` — the exact algorithm in C; reads framed cases on stdin, writes
  framed patches on stdout.
- `package.json`, `README.md`, `LICENSE` (MIT).

## Measured (practice set, 4 cases, 20k–32k lines each)

- House baseline `makefun-diff` 1.0.0: ~1.7–2.2 s end to end.
- This entry: ~1.0–1.2 s end to end on one CPU (compile ~0.3 s + native
  run ~0.35 s + Node driver), ~2× faster; native run alone ~90 ms/case
  vs ~550 ms/case for the baseline's diff.
- Correctness: 4/4 practice cases byte-identical to the reference, plus
  220/220 fuzz cases (empty texts, bare final lines, CRLF, repeats, swaps,
  moves) byte-identical for both the native binary and `solve.js`.
