# Third-party notices

This repository's own contents are licensed under Apache-2.0 (see `LICENSE`). The scorer
uses and vendors scoring code from `qubic/core`; that project has separate terms and is
not relicensed by Glyph Pool.

## qubic/core (vendored scoring kernels)

- Upstream: <https://github.com/qubic/core>
- Pinned commit: `c0ee814850bbd6f9ffb183ee4bd443ad77ecf16f`
- Release at pin: v1.316.0 (2026-12-09)
- Vendored files under `third_party/qubic_core/`:
  - `src/mining/score_bpp9000.h`
  - `src/mining/score_common.h`
  - `src/mining/rating.h`
  - `src/mining/task_file.h`
  - `src/mining/trit_pack.h`
  - `src/kangaroo_twelve.h`
  - `lib/platform_common/qintrin.h`
  - `compat/platform/*.h` (Glyph Pool NO_UEFI shims, not upstream code)
  - `LICENSE.md`, `LICENSE-MIT.md` (upstream license texts)
- License at pin:
  - `LICENSE.md` is a source-available license ("Anti-Military License") requiring
    preservation of notices and imposing restrictions on use, including a prohibition on
    military use. It is not an OSI-approved license and is not Apache-2.0.
  - `LICENSE-MIT.md` is MIT for `src/platform/uint128.h` and `test/uint128.cpp`. Those
    files are not vendored by the scorer.
- Upstream license text: <https://github.com/qubic/core/blob/c0ee814850bbd6f9ffb183ee4bd443ad77ecf16f/LICENSE.md>
- Local copy: [third_party/qubic_core/LICENSE.md](third_party/qubic_core/LICENSE.md)

### Modifications

- The vendored headers are unmodified except that they are compiled with `NO_UEFI` and
  `NDEBUG`, using minimal `compat/platform/` shims for `setMem`, `copyMem`, `ASSERT`, and
  empty profiling/concurrency/m256 headers. The scoring algorithm is not changed.
- `src/core/core_avx2.cpp` and `src/core/core_avx512.cpp` are Glyph Pool translation units
  that include the vendored headers under the ISA flags the upstream engine requires
  (`-mavx2` / `-mavx512f -mavx512cd -mavx512bw -mavx512vl -mavx512dq -mavx512vbmi
  -mgfni`, plus BMI/BMI2/LZCNT).
- `src/core/core_platform.cpp` provides the two platform functions.
- `src/core/core_bridge.*` adds runtime CPU dispatch and a C++ wrapper. It does not modify
  the core walk.
- `src/core/bpp9000.cpp`-adjacent code (`include/glyph/scorer/detail/bpp9000.hpp`) is an
  independent scalar port of the same reference algorithm, used as the correctness
  fallback. It was written for this repository from the pinned algorithm definition and
  the upstream reference header; it is not a copy of the upstream AVX code.
- `src/core/keccak.cpp` is a Glyph Pool implementation of Keccak-p[1600,12] and
  KangarooTwelve, validated against the pinned upstream implementation; it is not a copy
  of `kangaroo_twelve.h`. The vendored upstream `kangaroo_twelve.h` is used only by the
  vendored core engine.

The upstream copyright and permission notices remain in force for the vendored code and
for substantial portions of it. Keeping the pin in `docs/SCORING.md`, version metadata, or
this file is not a sublicense.

## Build and runtime dependencies

The scorer does not vendor third-party libraries beyond the qubic/core headers above. It
has no runtime dependency beyond the C++ standard library, libpthread, and Linux/macOS
interfaces used by the service and sidecar-free CLI (sockets, stdio, signals). CMake and
Ninja are build tools, not distributed with the scorer or linked into it.

The MessagePack codec and HTTP server are Glyph Pool code, not third-party frameworks.

## Container base image

The Dockerfile builds from and runs on `debian:bookworm-slim`. That image contains Debian
packages under their own licenses; the runtime stage installs the scorer binary and shared
library only, with the Debian C++ runtime. Image scanning and base-image license review
belong to the release process for `infra`.
