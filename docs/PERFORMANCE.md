# Performance

This document records the measured CPU paths and the benchmark method. It is not a
service-level guarantee and not a capacity plan. Re-measure on the pool host class
before sizing workers.

## Measured release build

Host: AMD Ryzen 7 8700G (8 cores / 16 threads, Zen 4), Linux
6.18.58.1-microsoft-standard-WSL2, GCC 15.2.0, Release preset (`-O3 -DNDEBUG`).
cgroup v2 reported `cpu.max` `max 100000` (no CPU quota), `memory.max` `max`, and
CPUs `0-15`; the benchmark is single-threaded and not pinned. Fixture: epoch-243
provider data, 8,766 targets, 34,816-byte root ANN, nonce `L=1, K=0, mode=2`,
`shift_limit=6`, parent shift 0.

Matrix, one correctness evaluation followed by three measured walks per backend
(`--matrix --walks 3 --check`; one representative run of three):

| Backend | min walk (s) | median walk (s) | max walk (s) | walks/s/core (min) |
| --- | --- | --- | --- | --- |
| Scalar reference | 21.52 | 21.81 | 22.49 | 0.046 |
| AVX2 rolling | 6.60 | 6.77 | 6.80 | 0.152 |
| AVX-512 bit-sliced | 0.393 | 0.395 | 0.396 | 2.545 |
| Default dispatch (AVX-512) | 0.395 | 0.402 | 0.415 | 2.529 |

`min` is the capability estimate used by the regression floors. The observed
max/min spread was 1.05 for scalar, 1.03 for AVX2, 1.007 for AVX-512, and 1.05 for
default dispatch. Across the three full runs, the scalar min was 19.83-21.52 s, AVX2
6.60-7.18 s, and AVX-512 0.385-0.398 s; AVX2/scalar was 2.76-3.26x and AVX-512/AVX2
16.8-18.7x. Absolute numbers move with WSL2 host load (a separate default-path smoke
run measured 0.577 s for the same AVX-512 walk); the ratios are the stable signal.

Pool derivation is backend-independent: about 1.0 s per context (0.98-1.13 s across
matrix runs), with root ANN derivation at 0.2-0.44 ms. The pool is derived once per
mining seed.

The scored result is identical across paths on the fixture:

```text
score=5690 shift=0 ranking_key=0xffff163a parent_error=5884 parent_shift=0
```

## Correctness matrix

`--matrix` evaluates every compiled path once and compares it against the golden
fixture, the fully validated public `score_ant` path, and the backend default dispatch
selected by runtime dispatch. A path that does not match is never timed.

| Field | Golden | Observed on scalar / AVX2 / AVX-512 / default |
| --- | --- | --- |
| score | 5690 | 5690 |
| shift | 0 | 0 |
| ranking_key | 0xffff163a | 0xffff163a |
| parent_error | 5884 | 5884 |
| parent_shift | 0 | 0 |
| root ANN SHA-256 | `8405d0112178a3fcbeadbe6ffd770df657dbc6500c5e8d62d0f7322a1bfe1bfc` | match |

The root ANN is derived by the scalar engine from the provider public key and the
epoch-243 mining seed, encoded in the canonical 34,816-byte layout, and hashed with
SHA-256; this check is independent of the walk. The public path check includes the
canonical task hash, ANN validation, nonce validation, and the parent-shift gate, so a
descriptor/hash/validation regression cannot pass the matrix even when the kernels
still produce 5690. All rows scored without a deadline abort and reported
`parent_error=5884, parent_shift=0`.

## Benchmark matrix

```bash
cmake --preset bench
cmake --build --preset bench

# Correctness plus timings; one measured walk is enough to validate a build.
./build/bench/glyph-scorer-bench --matrix --walks 1

# Regression gates; --check requires at least three measured walks.
./build/bench/glyph-scorer-bench --matrix --walks 3 --check
```

On the measured host the full gate took about two minutes; the scalar walk is the
largest term, so a slower CI host scales with it. `--walks 1` is the quick
correctness-only build check.

`--matrix` runs scalar, AVX2, AVX-512, and default dispatch in one process on the
provider fixture. It prints:

- `build:` compiler/version, `optimized`/`NDEBUG`, and the embedded build identifier.
- `host:` kernel, machine, CPU model, logical cores, virtualization, cpuset, cgroup
  CPU/memory limits, `/proc/cpuinfo` features, backend mask, selected backend, and any
  `GLYPH_SCORER_FORCE_BACKEND` value.
- `matrix: phase` and `matrix: bottleneck`: pool/root derivation, first-walk cost,
  steady-walk cost, and the pool-to-walk ratio.
- `matrix: backend=...`: golden verdict, score fields, min/median/max per walk, and
  walks/s/core for each path.
- `matrix: correctness`, `matrix: threshold`, and `matrix: RESULT`.

Exit status is nonzero on any correctness failure and, with `--check`, on any
evaluated performance floor. Without `--check`, thresholds are printed for information
and correctness alone decides the result. Backends the host does not support are
printed as `available=0 skipped=1`; checks that need them are skipped, not failed.

The scalar and default rows use the public `score_walk` path (validation, plus engine
load on the scalar fallback). The AVX2/AVX-512 rows call the explicit core bridge so
one process can select a compiled ISA path regardless of runtime dispatch. Both paths
are checked against the same golden values; the validation overhead is negligible
relative to a walk. Backends run sequentially (scalar, AVX2, AVX-512, default), so a
slow drift in host load affects later rows more than earlier ones; run `--check`
without competing load and treat the per-backend `min` as the comparable value. The
AVX2 and AVX-512 kernels are separate translation units compiled with `-mavx2` and
`-mavx512f -mavx512cd -mavx512bw -mavx512vl -mavx512dq -mavx512vbmi -mgfni`; the
dispatcher itself is ISA-neutral. Each sample times exactly one walk with
`std::chrono::steady_clock`; pool/root derivation and golden hashing are outside the
per-walk timer.

`GLYPH_SCORER_FORCE_BACKEND=scalar|avx2|avx512` runs the production path on one
compiled path. In `--matrix` mode the explicit rows are unaffected; the `default` row
follows the override, and the `default_over_fastest` floor is skipped because the
override is deliberate. Run each value separately when validating public dispatch:

```bash
GLYPH_SCORER_FORCE_BACKEND=scalar ./build/bench/glyph-scorer-bench --matrix --walks 1
GLYPH_SCORER_FORCE_BACKEND=avx2   ./build/bench/glyph-scorer-bench --matrix --walks 1
GLYPH_SCORER_FORCE_BACKEND=avx512 ./build/bench/glyph-scorer-bench --matrix --walks 1
```

The single-path benchmark and the high-acceptance/legacy comparison remain:

```bash
GLYPH_SCORER_FORCE_BACKEND=avx512 ./build/bench/glyph-scorer-bench --walks 5
GLYPH_SCORER_FORCE_BACKEND=avx2   ./build/bench/glyph-scorer-bench --walks 1 --legacy
GLYPH_SCORER_FORCE_BACKEND=scalar ./build/bench/glyph-scorer-bench --walks 1

# High-acceptance/worst-shift scenario; --legacy adds the frame-by-frame baseline
# (refused above --shift 8 because its cost grows with shift_limit).
./build/bench/glyph-scorer-bench --high-shift --shift 2 --walks 1 --legacy
./build/bench/glyph-scorer-bench --high-shift --shift 168 --walks 2
```

`--matrix` cannot be combined with `--high-shift`, `--shift`, or `--legacy`; it always
uses the provider fixture.

Report for every run: CPU model, compiler/version, full flags, backend, fixture hash,
engine commit, and cgroup CPU/memory limits. Keep raw results out of the repository
unless they are small and reproducible.

## Regression thresholds

`--matrix --check` enforces ratios, never absolute seconds:

| Check | Floor | Measured here | Meaning |
| --- | --- | --- | --- |
| `avx2_over_scalar` | >= 1.25 | 2.76-3.26 | AVX2 must retain a clear lead over scalar |
| `avx512_over_avx2` | >= 1.5 | 16.8-18.7 | AVX-512 must retain its bit-sliced advantage |
| `avx512_over_scalar` | >= 2.0 | 51.5-54.8 | redundant cross-check |
| `default_over_fastest` | <= 1.5 | 0.99-1.01 | dispatch must pick the measured fastest path |

Each speed ratio is `slower min / faster min`; the dispatch ratio is
`default min / fastest min`. All ratios use at least three measured walks in one
process on the same data. A CI machine that is uniformly slower scales both sides, so
the floors do not depend on its absolute speed. The three speed floors sit 2-26x below
the measured margins, and the dispatch check leaves 49% slack, which absorbs frequency
scaling, noisy neighbours, VM steal time, and WSL2 scheduling without hiding a real
kernel regression. A backend absent from the host skips its checks (an AVX2-only
runner still gates AVX2/scalar); a `GLYPH_SCORER_FORCE_BACKEND` override skips the
dispatch check. Correctness is never ratio-based: exact golden and cross-backend
equality always fail the run.

These thresholds gate regressions, not capacity. A pass means the compiled paths still
have their expected relative behavior on that host; it does not mean 1.5 walks/s/core
or any other absolute target. If a floor fails, rerun without competing load first,
then treat it as a kernel or dispatch regression. Do not lower a floor to fit one
noisy machine.

## Bottlenecks

Measured on the host above (a further `--walks 1` run):

- Pool derivation: 1.09 s; root derivation: 0.43 ms.
- Fastest path (AVX-512): 0.401 s/walk. The first walk after an epoch swap costs
  1.49 s, so `pool/steady_walk = 2.72`; the first share on a fresh seed is dominated
  by pool derivation and every later share by the walk.
- AVX2: 7.0 s/walk. Pool derivation is about 13% of even the first walk; the walk
  dominates.
- Scalar: 21.0 s/walk. Pool derivation is about 5% of the first walk.
- Across the measured runs, AVX2 is 2.8-3.3x scalar and AVX-512 is 16.8-18.7x AVX2
  (51.5-54.8x scalar). On this fixture AVX-512 is the only path with production
  throughput; AVX2 and scalar are correctness fallbacks.

The provider fixture fails every candidate at frame 0 (`score=5690 shift=0`), so it
does not exercise the rolling-frame saving: a same-process A/B measured rolling
8.28 s/walk against 8.30 s/walk for legacy AVX2 (1.00x). The high-acceptance scenario
does. Across runs with
`--high-shift --shift 168`, AVX2 rolling measured 7.2-8.7 s/walk and AVX-512 measured
0.21-0.27 s/walk; at `--shift 2`, AVX2 rolling measured 8.6 s/walk against 8.0 s/walk
for legacy (0.93x), because a low shift limit leaves little mastered frame to save.
The legacy path needs `shift_limit+1` replays per mutation, so its cost grows with
`shift_limit`; the benchmark refuses it above `--shift 8`.

The phase split and backend ratios are measured. No instruction-level profile (PMU
counters or `perf`) was collected. Attributing the AVX2/AVX-512 gap to AVX2 per-tick
gathers versus the AVX-512 bit-sliced VBMI/GFNI kernel is an inference from the kernel
structure, not a measured profile.

## Runtime dispatch

One release library contains all paths. Dispatch selects:

1. AVX-512 when F, CD, BW, VL, DQ, VBMI, GFNI, BMI, BMI2, and LZCNT are available.
   The vendored core bit-sliced kernel uses VBMI/GFNI; a CPU with F/BW/DQ/VL but without
   them safely falls back to AVX2.
2. AVX2 when AVX2, BMI, BMI2, and LZCNT are available.
3. Scalar otherwise.

The selected path is reported by `glyph_scorer_cpu_backend()`, `/healthz`, `/readyz`,
and `scorer_build_info{backend=...}`. `GLYPH_SCORER_FORCE_BACKEND=scalar|avx2|avx512`
runs the same binary on a chosen compiled path for CI and benchmarks. It is not a
production selector and does not change the build. The matrix `default` row verifies
that real dispatch chooses the fastest measured path.

## Target

For the pool's synchronous share gate, target **at least 1.5 walks/s/core on an
AVX-512-capable host**, with pool derivation once per epoch. The measured 2.5
walks/s/core meets that target on the host above. A host without AVX-512 should not be
used for production scoring without accepting the much lower AVX2 throughput
(0.15 walks/s/core here) and sizing workers accordingly.

The release targets x86-64 only. Each artifact contains AVX-512, AVX2, and scalar
paths, and runtime dispatch selects the best path the host supports; a host without
AVX2 falls back to scalar.

## Hardware limits and confidence

Exact measured environment:

- CPU: AMD Ryzen 7 8700G, 8 cores / 16 threads (Zen 4).
- Features confirmed through `/proc/cpuinfo` and the runtime mask: AVX2; AVX-512 F,
  CD, BW, VL, DQ, VBMI; GFNI; BMI1; BMI2; LZCNT (reported as AMD `abm`). Backend mask
  `0x7`, active backend AVX-512.
- OS/kernel: Linux 6.18.58.1-microsoft-standard-WSL2, x86_64.
- Limits: cgroup v2 `cpu.max` `max 100000` (no quota), `memory.max` `max`; process
  `Cpus_allowed_list` `0-15`; no CPU pinning, single-threaded benchmark, no NUMA or
  frequency control. WSL2 is a shared virtualized environment.
- Memory: one 512 MiB random pool per seed plus under 1 MiB of engine scratch per
  thread. The benchmark holds one context.

Confidence:

- Correctness: exact and host-independent. The root ANN hash and all score fields are
  deterministic and are also asserted by the test suite. High confidence.
- Relative performance: high confidence on this host. Within-run three-sample spreads
  were 0.7-5%. Across the three full runs, minima ranged 19.8-21.5 s (scalar),
  6.6-7.2 s (AVX2), and 0.385-0.398 s (AVX-512); the AVX2/scalar ratio ranged
  2.76-3.26x. The regression floors are far below those ratios.
- Absolute latency: medium-low confidence and not portable. WSL2 host load moved the
  same AVX-512 walk from 0.39 s to 0.58 s between runs; a busy shared CI runner can be
  worse. Do not size a pool from this table.
- CPU coverage: one Zen 4 desktop part. No measurements on EPYC/Xeon, bare-metal
  Linux, other kernels, or other compilers. The relative ordering of the compiled
  paths is expected to hold, but the absolute numbers and exact ratios are not
  portable.
- GPU: CUDA is implemented and measured separately in `docs/GPU.md`; the CPU benchmark does not include it.
- Multi-process or multi-host scheduling, NUMA placement, memory bandwidth, thermal
  behavior, and provider network latency are not measured.

Re-measure on the pool host class before capacity planning, and run
`--matrix --walks 3 --check` there to confirm the relative behavior before trusting
absolute throughput.

## Memory

- One random pool is approximately 512 MiB per seed. The service keeps one active
  pool; an epoch swap may transiently hold the old and new pool while in-flight calls
  finish.
- Per-thread engine scratch is under 1 MiB for the vendored core engine and under 1 MiB
  for the scalar engine.
- Batch memory is bounded by the 8 MiB body limit and 64 items.
- The CUDA backend retains a process-wide device buffer cache capped at 512 MiB by
  default (`GLYPH_SCORER_CUDA_CACHE_MB`); see `docs/GPU.md`.
- Set a cgroup memory limit that covers the pool plus scratch; `--memory=2g` is a
  starting point, not a guarantee. An OOM kill is a configuration error, not a
  transient to retry forever.

## Deadlines

The scalar engine interrupts cooperatively at mutation steps and every 1,024 ticks
inside a rolling advance. The AVX2 rolling path does the same and reports the abort
through `deadline_hit`; the AVX-512 path has no mid-walk hook, so the service checks
the deadline before and after the call. A completed walk is never changed by a
deadline. On AVX-512 a walk is sub-second, so the 30 s server ceiling is not the
limiting factor; on AVX2 an in-flight deadline aborts within a few milliseconds of a
mutation step or of the next periodic check inside a replay.

## Not measured

- GPU throughput. See `docs/GPU.md` for the CUDA batch benchmark and validation.
- Multi-process or multi-host scheduling.
- NUMA placement, memory bandwidth, or thermal throttling.
- Other CPU models, compilers, kernels, or bare-metal Linux.
- Provider network latency or submission cost.

No number here is a service-level guarantee. The pool's capacity plan must be based on
measurements on its own host class and share mix.
