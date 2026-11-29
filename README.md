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
small native N-API module.

## How it is faster

- **The whole pipeline runs in native code.** `diff.node` (C++, N-API,
  AVX2) decodes the cases' JSON, splits the texts into lines and interns
  every distinct line to a small integer, trims the common prefix and
  suffix, runs the banded Myers search, builds the patch, and writes the
  answers JSON — all without per-line JS string work. The JSON string
  decoder bulk-copies 32-byte AVX2 chunks that hold no backslash or quote,
  so the decode is a fast scan, not a byte loop; the patch JSON is escaped
  the same way.
- **The Myers row kernel is vectorised.** Each row of the search processes
  8 diagonals per AVX2 iteration for the max-select step (the two
  predecessor loads are contiguous), then follows each lane's snake
  scalarly — snakes are almost always 0–1 lines on these texts. A scalar
  path handles other CPUs and the row edges.
- **The search is banded to the diagonals that matter.** One greedy walk
  gives an upper bound on the edit distance, and the search only visits
  diagonals within a fixed range around the end diagonal — the true
  shortest script's diagonals stay within a small wander of the straight
  drift from the start to the end (largest wander measured 126 lines on
  the practice set and on generated cases; the band is tried tight at 144
  first, then at 192), so the band skips most of the work. The band does
  not depend on the greedy walk's own diagonal range, because that walk
  can derail. A band that ever proved too tight to reach the end falls
  back to the unbanded search, so the answer never depends on the band
  being wide enough to reach the end.
- **The search keeps only furthest counts, in one flat array.** Myers's
  search stores one furthest old-line count per diagonal in a single flat
  `int32` array — no path objects, no linked lists, no per-step
  allocation — and the script is rebuilt by walking that trace back,
  re-deciding each step exactly as the forward search did. The trace
  buffer is reused across the batch, and the interner table is
  epoch-stamped instead of zeroed per case, so no cold pages are touched
  twice.
- **One batch call for the whole set.** `main.ts` hands all cases to the
  native module in a single call (`runBatchRaw`), so the JSON is decoded
  and the answers are built once, instead of once per case.
- **A pure-JS fallback, never a crash.** If `diff.node` fails to load,
  `solve.js` falls back to the pure-JS engine embedded in the same file —
  exactly as correct, only slower.

Everything is deterministic: no network, no clock, no randomness, no file
access, and nothing is carried from one case to the next — every call
interns and searches fresh.

## Layout

- `solve.js` — the entry: `run(input)` returns makefun-diff's patch for
  one case, `runBatch(cases)` answers a whole batch, `runBatchRaw(bytes)`
  answers a batch from raw cases.json bytes; all use the native module
  when it loads and the pure-JS engine when it does not.
- `diff.node` — the native module: the JSON decoder, line splitter and
  interner, the banded Myers search, and the patch builder.
- `diff.cc` — the native module's source (C++17, N-API, AVX2 with a
  scalar path; build with `g++ -O3 -std=c++17 -fPIC -shared
  -I/usr/include/node diff.cc -o diff.node`).
- `main.ts` — the program the harness runs: reads `/input/cases.json`,
  answers all cases with `runBatchRaw`, writes `/output/answers.json`.

## License

MIT — see [LICENSE](LICENSE).
