# Performance

This document records the measured CPU paths and the benchmark method. It is not a
service-level guarantee. Re-measure on the pool host class before capacity planning.

## Measured release build

Host: AMD Ryzen 7 8700G (8 cores / 16 threads, Zen 4), Linux 6.18 WSL2, GCC 13.5,
release preset (`RelWithDebInfo`), epoch-243 provider fixture (8,766 targets, 34,816-byte
root ANN, nonce `L=1, K=0`, `shift_limit=6`, parent shift 0).

| Path | Pool init | Per walk | Walks/s/core |
| --- | --- | --- | --- |
| AVX-512 core bit-sliced | 1.26–1.75 s | 0.38–0.55 s | 1.8–2.6 |
| AVX2 core gather + rolling | 1.1–2.1 s | 8.3–9.0 s | 0.11–0.12 |
| Scalar reference | 2.39 s | 19.8 s | 0.05 |

The AVX-512 range is run-to-run variance on WSL2; the clean 5-walk benchmark measured
0.506 s/walk (1.98 walks/s/core) and the release spot check measured 0.382 s/walk. The
AVX2 range is host-load dependent too (8.3–9.0 s/walk in the runs behind the table, and
slower on a busier host). A
same-process A/B on the provider fixture measured rolling 8.28 s/walk vs the legacy
frame-by-frame path 8.30 s/walk (1.00x): that fixture fails every candidate at frame 0,
so rolling cannot save a replay there. Rolling grades each frame inside the replay that
produces its outputs, so it wins exactly when frames are mastered: the high-acceptance
`shift_limit=168` walk (`score=0 shift=168`) measured 8.72 s/walk on AVX2 rolling and
0.21–0.24 s/walk on AVX-512. The legacy path needs `shift_limit+1` replays per mutation
(calculated ~28 minutes at 168), so the benchmark refuses `--legacy` above `--shift 8`.
Re-run on the pool host before capacity planning.

Pool init is dominated by the 512 MiB derivation and happens once per seed. The AVX-512
walk is the only path intended for production throughput; AVX2/scalar are correctness
fallbacks for hosts without the required AVX-512 feature set.

The result is byte-identical across paths on the fixture:

```text
score=5690 shift=0 ranking_key=0xffff163a parent_error=5884 parent_shift=0
```

## Runtime dispatch

One release library contains all paths. Dispatch selects:

1. AVX-512 when F, CD, BW, VL, DQ, VBMI, GFNI, BMI, BMI2, and LZCNT are available.
   The vendored core bit-sliced kernel uses VBMI/GFNI; a CPU with F/BW/DQ/VL but without
   them safely falls back to AVX2.
2. AVX2 when AVX2, BMI, BMI2, and LZCNT are available.
3. Scalar otherwise.

The selected path is reported by `glyph_scorer_cpu_backend()`, `/healthz`, `/readyz`, and
`scorer_build_info{backend=...}`. `GLYPH_SCORER_FORCE_BACKEND=scalar|avx2|avx512` runs the
same binary on a chosen compiled path for CI and benchmarks. It is not a production
selector and does not change the build.

## Benchmark

```bash
cmake --preset bench
cmake --build --preset bench
./build/bench/glyph-scorer-bench --walks 3
```

The benchmark prints the CPU model, selected backend, available backend mask, fixture
result, pool derive time, root derive time, per-walk latency, and walks/s/core. Run it
separately with each forced backend:

```bash
GLYPH_SCORER_FORCE_BACKEND=avx512 ./build/bench/glyph-scorer-bench --walks 5
GLYPH_SCORER_FORCE_BACKEND=avx2   ./build/bench/glyph-scorer-bench --walks 1 --legacy
GLYPH_SCORER_FORCE_BACKEND=scalar ./build/bench/glyph-scorer-bench --walks 1

# high-acceptance/worst-shift fixture; --legacy adds the frame-by-frame baseline
# (the legacy path is refused above --shift 8 because its cost grows with shift)
./build/bench/glyph-scorer-bench --high-shift --shift 2 --walks 1 --legacy
./build/bench/glyph-scorer-bench --high-shift --shift 168 --walks 2
```

Report for every run: CPU model, compiler/version, full flags, backend, task fixture hash,
engine commit, and cgroup CPU/memory limits. Keep raw results out of the repository unless
they are small and reproducible.

## Target

For the pool's synchronous share gate, target **at least 1.5 walks/s/core on an
AVX-512-capable host**, with pool derivation once per epoch. The measured 1.8–2.6
walks/s meets that target on the host above. A host without AVX-512 should not be used for
production scoring without accepting the much lower AVX2 throughput and sizing workers
accordingly.

ARM64 macOS/Linux currently uses the scalar fallback. A NEON kernel is future work; the
intended design is a 128-bit bit-plane/table kernel validated against the scalar oracle,
with runtime capability reporting and no ARM AVX advertisement. CI cross-builds the
aarch64 library so the non-x86 path does not regress.

## Memory

- One random pool is approximately 512 MiB per seed. The service keeps one active pool;
  an epoch swap may transiently hold the old and new pool while in-flight calls finish.
- Per-thread engine scratch is under 1 MiB for the vendored core engine and under 1 MiB
  for the scalar engine.
- Batch memory is bounded by the 8 MiB body limit and 64 items.
- Set a cgroup memory limit that covers the pool plus scratch; `--memory=2g` is a starting
  point, not a guarantee. An OOM kill is a configuration error, not a transient to retry
  forever.

## Deadlines

The scalar engine interrupts cooperatively at mutation steps and every 1,024 ticks inside
a rolling advance. The AVX2 rolling path does the same and reports the abort through
`deadline_hit`; the AVX-512 path has no mid-walk hook, so the service checks the deadline
before and after the call. A completed walk is never changed by a deadline. On AVX-512 a
walk is sub-second, so the 30 s server ceiling is not the limiting factor; on AVX2 an
in-flight deadline aborts within a few milliseconds of a mutation step or of the next
periodic check inside a replay.

## Not measured

- GPU throughput. There is no GPU implementation.
- Multi-process or multi-host scheduling.
- Provider network latency or submission cost.

No number here is a service-level guarantee. The pool's capacity plan must be based on
measurements on its own host class and share mix.
