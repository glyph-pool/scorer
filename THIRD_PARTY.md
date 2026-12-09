# Third-party notices

This repository's own contents are licensed under Apache-2.0 (see `LICENSE`). The scorer
targets the bpp9000 algorithm from `qubic/core`; that project has separate terms and is
not relicensed by Glyph Pool.

## qubic/core (algorithm reference, not yet vendored)

- Upstream: <https://github.com/qubic/core>
- Pinned commit: `c0ee814850bbd6f9ffb183ee4bd443ad77ecf16f`
- Release at pin: v1.316.0 (2026-12-09)
- Relevant files: `src/mining/score_bpp9000.h`, `src/mining/score_common.h`,
  `src/mining/rating.h`, `src/mining/task_file.h`, `src/public_settings.h`
- License at pin:
  - `LICENSE.md`: source-available terms requiring preservation of notices and imposing
    restrictions on use, including a prohibition on military use. It is not an
    OSI-approved license and is not Apache-2.0.
  - `LICENSE-MIT.md`: MIT for `src/platform/uint128.h` and `test/uint128.cpp`.
- Upstream license text: <https://github.com/qubic/core/blob/c0ee814850bbd6f9ffb183ee4bd443ad77ecf16f/LICENSE.md>

No `qubic/core` source is copied into this repository at scaffold time. The pin above is
the version the engine contract targets, not a claim that the code has been incorporated.
If upstream code, test vectors, or a port is added later, the following must accompany it:

1. The exact upstream commit and the files incorporated.
2. A copy of the upstream license text and the MIT notice for `uint128` where applicable.
3. A statement of modifications, if any.
4. Confirmation that the distribution complies with the upstream restrictions, including
   the military-use prohibition.

Keeping the reference pin in `docs/SCORING.md` and in the build/version metadata is not a
sublicense. The upstream copyright and permission notices remain in force for upstream
code and for substantial portions of it.

## Build and runtime dependencies

The scaffold does not vendor third-party libraries and has no runtime dependency beyond
the C++ standard library, libpthread, and the Linux kernel interfaces used by the service
and sidecar (sockets, stdio, signals). CMake and Ninja are build tools, not distributed
with the scorer or linked into it.

If a MessagePack decoder or HTTP library is added later, record its version, license, and
linkage here and in any NOTICE file required by that license. Prefer a small, auditable
dependency over a framework.

## Container base image

The Dockerfile builds from and runs on `debian:bookworm-slim`. That image contains Debian
packages under their own licenses; the runtime stage installs `ca-certificates`, `curl`,
and `libstdc++6` only. Image scanning and base-image license review belong to the release
process for `infra`.
