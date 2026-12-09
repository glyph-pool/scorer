# Glyph Pool scorer

Native C++20 re-scoring engine for Glyph Pool's Qubic bpp9000 ant-colony mining. It
replays a miner's proposed child network from its parent ANN and returns the same ranking
inputs the pool needs to accept a share: frame error (`score`), rolling-frame position
(`shift`), and a packed lower-is-better `ranking_key`.

**Scaffold status: no implementation yet.** This repository currently contains the build
system, tooling configuration, container template, and the contracts the pool and miner
will implement against. There is no scoring code, HTTP handler, CLI, or sidecar in `src/`.

## Boundary

The scorer scores only.

- It does not contact a Qubic node or any mining provider.
- It does not submit solutions, manage deposits, hold keys, or move funds.
- It does not decide credit. The provider's verdict is authoritative; the scorer is a
  deterministic re-computation used by the pool before acknowledging a share.
- It has no network dependency in sidecar mode and no outbound network access in service
  mode.
- It never fetches task artifacts. The caller supplies the canonical task descriptor and
  the parent ANN.

Read [docs/SCORING.md](docs/SCORING.md) for the algorithm boundary and pinned upstream
commit, [docs/INTERFACE.md](docs/INTERFACE.md) for the HTTP/MessagePack contract, and
[docs/SIDECAR.md](docs/SIDECAR.md) for the miner's stdio mode.

## Layout

```text
.
├── CMakeLists.txt              top-level targets, options, install rules
├── CMakePresets.json           dev/release/asan/tsan/bench/ci presets
├── cmake/
│   ├── CompilerWarnings.cmake  shared warning set, optional -Werror
│   └── Sanitizers.cmake        ASan/UBSan and TSan switches
├── include/glyph/scorer/       public headers (empty until the engine lands)
├── src/
│   ├── core/                   engine library sources (future)
│   ├── http/                   HTTP decoding/routing/response library (future)
│   └── cli/                    single glyph-scorer entrypoint: serve and score (future)
├── tests/                      unit/conformance tests (future)
├── bench/                      benchmarks (future)
├── docs/                       interface, sidecar, scoring, and performance contracts
├── Dockerfile                  multi-stage Debian bookworm build and runtime
└── THIRD_PARTY.md              upstream pin and license notices
```

`src/core`, `src/http`, and `src/cli` are created by the first implementation change. The
CMake file discovers them with `CONFIGURE_DEPENDS`; until then `glyph::scorer-core` is an
interface target so configure and CI succeed without fake translation units.

## Build

Requirements: CMake 3.25 or newer, Ninja, and a C++20 compiler (GCC 12+ or Clang 16+ on
Linux; the Docker image uses the Debian bookworm toolchain). No package manager or
third-party runtime dependency is used.

```bash
cmake --preset dev
cmake --build --preset dev
ctest --preset dev
```

Other presets:

```bash
cmake --preset release && cmake --build --preset release   # optimized, RelWithDebInfo
cmake --preset asan && cmake --build --preset asan         # ASan + UBSan
cmake --preset tsan && cmake --build --preset tsan         # TSan
cmake --preset ci && cmake --build --preset ci             # CI configuration
```

`compile_commands.json` is written under `build/<preset>/`; point clangd at
`build/dev/compile_commands.json`. Formatting and static analysis use the checked-in
`.clang-format` and `.clang-tidy`.

## Test and benchmark

Once `tests/` and `bench/` contain sources:

```bash
cmake --preset dev && cmake --build --preset dev && ctest --preset dev
cmake --preset bench && cmake --build --preset bench
./build/bench/glyph-scorer-bench
```

The test suite is expected to include upstream conformance vectors for the pinned
bpp9000 version, canonical ANN/nonce checks, and scalar-versus-SIMD equivalence. The
benchmark plan, input requirements, and reporting rules are in
[docs/PERFORMANCE.md](docs/PERFORMANCE.md). No benchmark numbers exist yet.

## Docker

The image is a two-stage Debian bookworm build: CMake/Ninja in the build stage, a non-root
runtime with only the installed binary and CA certificates. The service listens on port
4100 and is checked at `GET /healthz`.

```bash
docker build -t glyph-scorer:dev .
docker run --rm -p 127.0.0.1:4100:4100 --read-only --tmpfs /tmp glyph-scorer:dev
```

The scorer has no authentication and must not be published on a public interface. Publish
it only on the pool host or a private Docker network; never route `/v1/*` through the
public tunnel or WAF.

The `CMD` is `glyph-scorer serve --listen 0.0.0.0:4100`. Until `src/http` lands the image
contains headers but no executable, so this command is the target contract rather than a
working service. Do not bake secrets into the image; the scorer needs none. For production,
set a cgroup memory limit that covers the random pool and worker scratch, and pin CPUs as
described in the performance plan.

## Environment

Service-mode configuration (future implementation; defaults are part of the contract):

| Variable | Default | Meaning |
| --- | --- | --- |
| `GLYPH_SCORER_LISTEN` | `0.0.0.0:4100` | HTTP listen address |
| `GLYPH_SCORER_WORKERS` | available CPUs minus one | Scoring worker threads |
| `GLYPH_SCORER_QUEUE_DEPTH` | `2 * workers` | Bounded admission queue |
| `GLYPH_SCORER_MAX_BODY_BYTES` | `8388608` | Maximum request body (8 MiB) |
| `GLYPH_SCORER_BATCH_MAX` | `64` | Maximum items in a batch |
| `GLYPH_SCORER_POOL_CACHE_ENTRIES` | `1` | Random pools kept resident |
| `GLYPH_SCORER_DEADLINE_MS` | `30000` | Server-side request deadline ceiling |
| `GLYPH_SCORER_LOG_LEVEL` | `info` | Log verbosity on stderr |

Sidecar mode reads no environment variables and requires no secrets. It speaks the framed
MessagePack contract on stdin/stdout and logs only to stderr.

## CI

`.github/workflows/ci.yml` calls the organization's reusable native workflow
`glyph-pool/.github/.github/workflows/ci-native.yml@main`. The reusable workflow owns the
toolchain matrix and artifact upload; this repository owns its presets and test entry
point.

## License

Apache-2.0 for this repository's own contents. The scoring algorithm derives from
`qubic/core` at a pinned commit with different terms; see [THIRD_PARTY.md](THIRD_PARTY.md)
and [docs/SCORING.md](docs/SCORING.md). No upstream code is present yet.
