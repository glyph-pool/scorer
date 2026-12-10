# Glyph Pool scorer

Native C++20 bpp9000 re-scoring engine for Glyph Pool's Qubic ant-colony mining. It
replays a miner's proposed child network from its parent ANN and returns the same ranking
inputs the pool needs to accept a share: frame error (`score`, lower is better),
rolling-frame position (`shift`, higher is better), a packed lower-is-better
`ranking_key`, and the parent's rating on the same task frames for the depth gate.

The scorer only scores. It has no provider credentials, no Qubic node or peer access, no
task download, no keys, and no funds. The provider's verdict remains authoritative for
credit.

## Implemented engine

The engine is a real deterministic port of the pinned bpp9000 algorithm, not a
placeholder:

- Canonical task descriptor, ANSI/UTF-8-independent MessagePack canonical hash (SHA-256),
  and fail-closed task-hash verification.
- Canonical 34,816-byte ANN decode/validate/encode.
- Canonical nonce rules from the provider context (`algoByte 1`, wiring mode `2`,
  `L 1..10`, `K 0..kMax`, with `kMax = 255` for the live provider).
- The full mutation walk: 1,000 steps, `L` mutations/step, explore for `K` steps then
  exploit, one-step rollback, rolling frame from the parent shift, `advanceThreshold`
  3504, `shiftLimit = targets_len - 8760`.
- Runtime-dispatched CPU paths:
  - **AVX-512** core bit-sliced kernel (F/CD/BW/VL/DQ + VBMI + GFNI).
  - **AVX2** core gather kernel with the single-replay sliding advance.
  - **Scalar** independent reference port, used when neither SIMD path is safe.
- The same source and params are used for each path; tests compare scalar against the
  accelerated kernel on the pinned fixture.

The AVX2/AVX-512 kernels and `KangarooTwelve`/Keccak code are vendored from `qubic/core`
at commit `c0ee814850bbd6f9ffb183ee4bd443ad77ecf16f` (v1.316.0). See
[THIRD_PARTY.md](THIRD_PARTY.md) and
[third_party/qubic_core/LICENSE.md](third_party/qubic_core/LICENSE.md).

## Provider facts used by the boundary

The live provider context (epoch 243, 2026-12-09) reports:

| Fact | Value |
| --- | --- |
| `spectrumDigest` (random-pool seed / `glyph_scorer_init` seed) | `cd106e5d…2a97` |
| `anchor_tick_digest` (mutation seed input) | `5638a226…f7fb` |
| identity `publicKey` (passed separately to scoring) | provider assignment `publicKey` |
| `threshold` | 4350, a maximum error count |
| `advanceThreshold` | 3504 |
| `populationThreshold` | 1024 |
| `nonceRules` | `algoByte 1`, mode 2, `L 1..10`, `kMin 0`, `kMax 255` |
| task-data `targets` | 8,766 bytes for `shiftLimit 6` (8760 first-frame targets + 6) |
| root ANN | exactly 34,816 canonical bytes |

The `mining_seed`/`glyph_scorer_init` seed is the provider **spectrum digest**, never the
identity public key. The public key is a separate 32-byte input to scoring.

`targets` is not assumed to be 8,928 bytes. The descriptor carries `shift_limit` and
`targets` must be exactly `8760 + shift_limit` bytes. `max_mutations` is the provider
`nonceRules.kMax` (255). Core's compile-time `numberOfMutations` is 1000, but `K` is one
nonce byte, so 255 is the reachable bound; the service enforces the provider value and
documents the discrepancy in [docs/SCORING.md](docs/SCORING.md).

## Interfaces

| Surface | Purpose |
| --- | --- |
| `libglyph_scorer.so` / `libglyph_scorer.dll` | Stable C ABI loaded by Bun (`bun:ffi`) in the TUI miner. The pool calls the HTTP service instead. |
| `glyph-scorer serve` | Internal HTTP/MessagePack service on `:4100`, used by the pool. |
| `glyph-scorer score` | One-shot stdin/file MessagePack request to a MessagePack response. |
| `glyph-scorer task-hash` | Canonical descriptor hash for a task map. |
| `glyph-scorer healthcheck` | Docker/ops probe with no curl dependency. |

There is no stdio sidecar. The miner loads the shared library directly. See
[docs/FFI.md](docs/FFI.md) for the C ABI, ownership, thread-safety, error codes, and Bun
example; [docs/INTERFACE.md](docs/INTERFACE.md) for HTTP.

The C ABI exposes:

- `glyph_scorer_init(spectrumDigest)` / `glyph_scorer_shutdown()`
- `glyph_scorer_version()` and `glyph_scorer_cpu_backend()` (`scalar`, `avx2`, `avx512`)
- `glyph_score` (exact integration ABI), `glyph_score_with_parent`
- `glyph_score_task` / `glyph_score_task_with_parent` (fail-closed task hash)
- `glyph_task_hash`, `glyph_scorer_validate_nonce`, `glyph_scorer_validate_ann`,
  `glyph_scorer_derive_root`
- `glyph_scorer_is_good_score`, `glyph_scorer_clears_floor`,
  `glyph_scorer_improves_parent`
- explicit device selection: `glyph_scorer_capabilities()` and
  `glyph_scorer_select_backend()` (CPU today; GPU returns
  `GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE`, never a fake result)

## Build

Requirements: CMake 3.25+, Ninja, and a C++20 compiler (GCC 12+ or Clang 16+; Docker uses
the Debian bookworm toolchain). No runtime package manager dependency.

```bash
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
```

Release (the library miners load and the service the pool calls):

```bash
cmake --preset release
cmake --build --preset release
# build/release/libglyph_scorer.so, libglyph_scorer.so.2 (SONAME), glyph-scorer
```

The two ISA translation units rename the vendored `score_engine` namespace
(`score_engine_avx2`, `score_engine_avx512`) so their different template layouts never
merge as COMDATs; `scripts/check_odr.sh` verifies the symbols.

Windows x64 builds the release DLL the miner loads. The cross toolchain is MinGW-w64 on
Ubuntu 24.04 (GCC 13; Ubuntu 22.04's MinGW is GCC 10 and cannot compile the vendored K12
header). The `windows-x64` preset statically links libgcc/libstdc++ so the DLL has no
MinGW runtime dependency:

```bash
sudo apt-get install --yes ninja-build g++-mingw-w64-x86-64
cmake --preset windows-x64 -DGLYPH_SCORER_GIT_SHA="$(git rev-parse --short=12 HEAD)"
cmake --build --preset windows-x64 --parallel
# build/windows-x64/libglyph_scorer.dll
sh scripts/package_release.sh windows-x64 build/windows-x64 dist
```

## Test

```bash
ctest --preset dev
```

The suite includes:

- Core-derived KangarooTwelve vectors (0..8193 bytes, including the tree path).
- Provider epoch-243 root ANN SHA-256 vector, which validates pool derivation, K12,
  `random2`, root material, and the canonical ANN layout against core and the provider.
- Independent core reference vector for a tiny parameter set and for the production
  fixture: `score 5690`, `shift 0`, `ranking_key 0xffff163a`, `parent_error 5884`,
  `parent_shift 0`.
- Invalid nonce/ANN/task-hash and truncation tests.
- HTTP/MessagePack contract tests, batch order, status codes, parent fields.
- Scalar-vs-accelerated equivalence, AVX2 rolling-vs-legacy, a small-parameter
  frame-by-frame oracle for the rolling advance, and the high-acceptance/worst-shift
  plus mid-slide-wrap differentials under `GLYPH_SCORER_SLOW_TESTS=1`.
- C ABI version, backend reporting, GPU-boundary refusal, parent comparison.

Force a path for validation with the same binary:

```bash
GLYPH_SCORER_FORCE_BACKEND=scalar ctest --preset ci
GLYPH_SCORER_FORCE_BACKEND=avx2   ctest --preset ci
GLYPH_SCORER_FORCE_BACKEND=avx512 ctest --preset ci
GLYPH_SCORER_SLOW_TESTS=1 ctest --preset ci   # scalar/legacy high-cost differentials
```

`GLYPH_SCORER_FORCE_BACKEND` is diagnostic only. Miners get one binary with runtime
dispatch; they do not choose a build.

## Benchmark

```bash
cmake --preset bench && cmake --build --preset bench
./build/bench/glyph-scorer-bench --walks 3
```

Measured on this repository's host (AMD Ryzen 7 8700G, 8C/16T, Linux 6.18 WSL2, GCC 13,
release). Epoch-243 provider fixture:

| Path | Pool init | Per walk | Walks/s/core |
| --- | --- | --- | --- |
| AVX-512 | 1.26–1.75 s | 0.38–0.55 s | 1.8–2.6 |
| AVX2 | 1.1–2.1 s | 8.3–9.0 s | 0.11–0.12 |
| Scalar | 2.39 s | 19.8 s | 0.05 |

These are measurements, not guarantees. The production target is an AVX-512 host; AVX2
and scalar are correctness fallbacks. The AVX2 path grades the frame while it replays it
(core's AVX-512 `advanceShift` ring algorithm on the AVX2 gather tick): one replay per
mutation instead of one replay per frame. On the provider fixture, where candidates fail
at frame 0, rolling and the retained frame-by-frame path measure the same (8.3 s/walk);
on the high-acceptance fixture (`shift_limit=168`) rolling is ~8.7 s/walk, while the
frame-by-frame path would need `shift_limit+1` replays per mutation (about 28 minutes at
168), so the benchmark refuses `--legacy` above `--shift 8`. A mutation-parallel/
cone-folding AVX2 kernel is future work and is not shipped until it is proven bit-exact.
AVX-512BW-only CPUs (no VBMI/GFNI) fall back to AVX2; CPUs without AVX2 use the scalar
path. Benchmark reporting rules are in
[docs/PERFORMANCE.md](docs/PERFORMANCE.md).

## FFI smoke test

```bash
cmake --preset release && cmake --build --preset release
bun examples/ffi/score.mjs
```

It loads `build/release/libglyph_scorer.so`, initializes with the provider spectrum
digest, validates a nonce, computes the task hash, scores the epoch-243 fixture, and
checks `score`, `shift`, `ranking_key`, `parent_error`, `parent_shift`, and
`improves_parent`.

## Docker

```bash
docker build --build-arg GIT_SHA="$(git rev-parse --short=12 HEAD)" -t glyph-scorer:dev .
docker run --rm -p 127.0.0.1:4100:4100 --read-only --tmpfs /tmp \
  --memory=2g glyph-scorer:dev
```

The image is a two-stage Debian bookworm build. The runtime installs the CLI and the
shared library under `/opt/glyph-scorer`, runs as a non-root user, and exposes port 4100.
The scorer has no authentication and must not be published on a public interface. Publish
it only on the pool host or a private Docker network; never route `/v1/*` through the
public tunnel or WAF.

The random pool is approximately 512 MiB. Set a cgroup memory limit that covers the pool,
worker scratch, and decoded requests; `--memory=2g` is a starting point, not a guarantee.

## Environment (service mode)

| Variable | Default | Meaning |
| --- | --- | --- |
| `GLYPH_SCORER_LISTEN` | `0.0.0.0:4100` | HTTP listen address |
| `GLYPH_SCORER_WORKERS` | CPUs minus one | Scoring worker threads |
| `GLYPH_SCORER_QUEUE_DEPTH` | `2 * workers` | Bounded admission queue |
| `GLYPH_SCORER_MAX_BODY_BYTES` | `8388608` | Maximum request body |
| `GLYPH_SCORER_BATCH_MAX` | `64` | Maximum items in a batch |
| `GLYPH_SCORER_DEADLINE_MS` | `30000` | Server deadline ceiling |
| `GLYPH_SCORER_LOG_LEVEL` | `info` | `error`, `warn`, `info`, `debug` |
| `GLYPH_SCORER_FORCE_BACKEND` | unset | Diagnostic path override; not for production |

The FFI path reads no environment variables except the diagnostic backend override.
`glyph_scorer_init` returns before scoring starts and derives the pool deterministically.

## Layout

```text
include/glyph/scorer/       public C++ and C ABI headers
src/core/                   deterministic engine, task/ANN/nonce, SIMD dispatch
src/abi/                    stable C ABI implementation for bun:ffi
src/http/                   MessagePack codec, service, HTTP server
src/cli/                    glyph-scorer serve/score/task-hash/healthcheck
third_party/qubic_core/     pinned core scoring kernels + licenses + NO_UEFI shims
tests/                      conformance, contract, ABI tests
bench/                      release benchmark
examples/ffi/               Bun FFI example and epoch-243 fixture
docs/                       scoring, HTTP, FFI, performance, GPU boundary
```

## GPU boundary

The CPU binary is complete. The ABI reserves a `GLYPH_SCORER_BACKEND_GPU` bit and a
backend-explicit entry point, but a CPU-only build returns
`GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE`; there is no fake GPU path. A future CUDA/OpenCL
backend must produce a byte-identical `(score, shift, ranking_key, parent_error,
parent_shift)` for the same inputs and must pass the same fixture before
`glyph_scorer_capabilities()` advertises GPU. See [docs/GPU.md](docs/GPU.md).

## License

Apache-2.0 for this repository's own contents. The vendored `qubic/core` scoring code and
its derived port retain the upstream source-available license, including its restrictions
and the separate MIT notice for `uint128`; see [THIRD_PARTY.md](THIRD_PARTY.md) and
[third_party/qubic_core/LICENSE.md](third_party/qubic_core/LICENSE.md). That license does
not relicense Glyph Pool code, and the Apache-2.0 license does not relicense core code.
