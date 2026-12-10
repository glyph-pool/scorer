# EGM Lite checklist — AVX2 rolling / multi-ISA completion

Tier: Lite (bug fixes + small refactor + tests/docs, core files < 3 non-test).

## Evidence (before edits)

- `ctest`/`glyph-scorer-tests` on RelWithDebInfo: 151 checks pass on auto, scalar,
  avx2, avx512; 205 checks pass with `GLYPH_SCORER_SLOW_TESTS=1` (auto).
- Provider fixture A/B (AVX2): rolling 8.31 s/walk, legacy 8.30–8.58 s/walk.
- High-acceptance fixture (`shift_limit=168`, `score=0 shift=168`): AVX2 8.56–8.72
  s/walk, AVX-512 0.21–0.27 s/walk.
- `useBitSlicedTick` is false for the production parameter set (`8928 % 256 != 0`),
  so the AVX2 kernel under test is the gather tick, not bit-sliced. Docs claimed
  bit-sliced.

## Findings and planned changes

1. **Hybrid advance is redundant and can double-replay.**
   `rolling_advance` ran `score()` and then `rolling_advance_full()`, which replays
   from tick 0 anyway. When the current frame is mastered (the only case rolling
   helps), the first replay is pure overhead (up to 2x for a mutation that masters
   the frame). On the failing-frame fixture it buys nothing (A/B 1.00x).
   Change: one `rolling_advance()` = entry deadline check + single sliding replay.
   Risk: low; the removed branch only dispatching. Rollback: restore the hybrid.

2. **Ring wraparound with nonzero window error is untested.** High-acceptance wraps
   only zero sums; provider stops at frame 0; parent-shift case grades one window.
   Change: (a) fast small-parameter test comparing the native rolling advance with
   a test-local frame-by-frame reference over shifts/limits and exact/pattern/
   wrap-mismatch/jammed targets, repeated on one engine to catch stale ring state;
   (b) slow full-size fixture: master frames 0–1 with 3504 errors each and fail
   frame 2 with 3505, differential across scalar, AVX2 rolling, AVX2 legacy, AVX-512.

3. **Deadline reporting untested for the core.** AVX2 checks every 1024 ticks and
   per mutation step (`deadline_hit`); AVX-512 has no mid-walk hook and is checked
   post-hoc by `score_walk`. Change: test that an in-flight AVX2 call sets
   `deadline_hit` and that `score_walk` reports `DeadlineExceeded`; document.

4. **Docs.** AVX2 kernel is gather + rolling (not bit-sliced); refresh A/B numbers
   for the pure rolling path; document the 1024-tick deadline check; benchmark
   `--legacy` must refuse high `shift_limit` (legacy cost is `shift+1` replays per
   mutation; shift 168 would take ~28 min).

5. **CI.** The bench is not compiled anywhere. Add a Linux bench build + high-shift
   smoke to the artifacts job so bench/core-bridge drift fails CI. Slow
   differentials already run in the same job.

6. **Multi-ISA verification.** Cross-build aarch64 (CI parity), run
   `scripts/check_odr.sh` on a release library, confirm forced-backend tests.

## Verification

- `cmake --preset ci` build + `glyph-scorer-tests` on auto/scalar/avx2/avx512 and
  with `GLYPH_SCORER_SLOW_TESTS=1`.
- `cmake --preset bench` build + provider and high-shift benchmarks.
- aarch64 cross build (`-DGLYPH_SCORER_BUILD_TESTS=OFF`, plus tests-ON compile).
- `scripts/check_odr.sh <release lib>`.

## Explicit non-goals

- No NEON kernel, no GPU, no tag/version change, no commit/push/deploy.
- No change to the ABI exports or the C header.

## Result (post-execution)

- `core_impl.inc`: single `rolling_advance()` (entry deadline check + sliding replay).
  Hybrid removed. Provider A/B after the change: 8.28 s/walk rolling vs 8.30 s/walk
  legacy (1.00x, same result); high-acceptance `shift_limit=168`: 8.72–8.97 s/walk
  rolling, 0.21–0.24 s/walk AVX-512.
- Tests: `test_rolling_advance_matches_reference` (fast, 2,060+ checks, scalar tick,
  frame-by-frame oracle, repeated advance for stale-ring state, pinned nonzero-wrap
  case), `test_rolling_error_stop_differential` (slow: scalar + AVX2 rolling + AVX2
  legacy + AVX-512 agree; parent 3505/2), `test_core_deadline` (AVX2 `deadline_hit`,
  `score_walk` `DeadlineExceeded`).
- Bench: `--legacy` refused above `--shift 8`; warning-clean under
  `GLYPH_SCORER_WARNINGS_AS_ERRORS=ON`.
- Docs: AVX2 = gather + single-replay rolling; A/B and high-shift numbers; deadline
  behaviour. CI: Linux bench configure/build/smoke step.
- Verified: fast suite 2,244 checks / slow suite 2,317 checks, 0 failures (auto, forced
  scalar, forced avx2); aarch64 cross build with tests+bench and `-Werror`; release
  `check_odr.sh` pass; bench smoke (shift 168 skips legacy, shift 2 runs both).
- `backend.cpp`: `available_backend_mask()` now reports hardware/compiled capability
  via `backend_available()` instead of the forced selection, matching the header and
  FFI contract; guarded by a C ABI test that passes under every forced path.
- Bench exits nonzero when any executed backend refuses the fixture.
- Not changed: C ABI surface, pinned parameters, dispatch rules, vendored core.

Diff review note: worker agents cannot spawn the fresh `egm-*` review agents; this
checklist, the scoped diff review, and the test evidence above are the review record.
