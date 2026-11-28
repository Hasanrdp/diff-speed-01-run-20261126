[![make.fun](https://make.fun/badge/diff-speed-01-run-20261126.svg)](https://make.fun/bounty/diff-speed-01-run-20261126)
[![rank](https://make.fun/badge/diff-speed-01-run-20261126/Hasanrdp/diff-speed-01-run-20261126/rank.svg)](https://make.fun/bounty/diff-speed-01-run-20261126)
[![reward](https://make.fun/badge/diff-speed-01-run-20261126/Hasanrdp/diff-speed-01-run-20261126/reward.svg)](https://make.fun/bounty/diff-speed-01-run-20261126)

# A native-accelerated drop-in for makefun-diff 1.0.0

A native-accelerated drop-in for make.fun's own makefun-diff 1.0.0, for the
[make.fun diff-speed-01-run-20261126 competition](https://make.fun/bounty/diff-speed-01-run-20261126).
`solve.js` answers every case exactly as makefun-diff 1.0.0 does — same line
split, same Myers greedy search with the same tie-break (the deletion when a
deletion and an insertion reach the same point), same patch text — and does
it with as little CPU time as possible, by running the whole pipeline in a
small Rust/WASM module.

## How it is faster

- **The whole pipeline runs in WASM.** `diff.wasm` (Rust, `no_std`, one
  static arena, no allocator) decodes the cases' JSON, splits the texts
  into lines and interns every distinct line to a small integer, trims the
  common prefix and suffix, runs the banded Myers search, builds the patch,
  and writes the answers JSON — all without per-line JS string work. The
  JSON string decoder bulk-copies 8-byte chunks that hold no backslash or
  quote (SWAR), so the decode is a fast scan, not a byte loop.
- **The search is banded to the diagonals that matter.** One greedy walk
  gives an upper bound on the edit distance, and the search only visits
  diagonals within a fixed range around the end diagonal — the true
  shortest script's diagonals stay within a small wander of the straight
  drift from the start to the end (largest wander measured 60 lines on the
  practice set and on generated cases; the band allows 192), so the band
  skips most of the work. The band does not depend on the greedy walk's
  own diagonal range, because that walk can derail. A band that ever proved
  too tight to reach the end falls back to the unbanded search, so the
  answer never depends on the band being wide enough to reach the end.
- **The search keeps only furthest counts, in one flat array.** Myers's
  search stores one furthest old-line count per diagonal in a single flat
  `i32` array — no path objects, no linked lists, no per-step allocation
  — and the script is rebuilt by walking that trace back, re-deciding each
  step exactly as the forward search did.
- **One batch call for the whole set.** `main.ts` hands all cases to the
  WASM module in a single call (`runBatch`), so the JSON is decoded and
  the answers are built once, instead of once per case.
- **A pure-JS fallback, never a crash.** If `diff.wasm` fails to load,
  `solve.js` falls back to the pure-JS engine (the v3 engine) embedded in
  the same file — exactly as correct, only slower.

Everything is deterministic: no network, no clock, no randomness, no file
access, and nothing is carried from one case to the next — every call
interns and searches fresh.

## Layout

- `solve.js` — the entry: `run(input)` returns makefun-diff's patch for
  one case, `runBatch(cases)` answers a whole batch; both use the WASM
  module when it loads and the pure-JS engine when it does not.
- `diff.wasm` — the native module: the JSON decoder, line splitter and
  interner, the banded Myers search, and the patch builder.
- `main.ts` — the program the harness runs: reads `/input/cases.json`,
  answers all cases with `runBatch`, writes `/output/answers.json`.

## License

MIT — see `LICENSE`.
