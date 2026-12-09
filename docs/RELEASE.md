# Scorer releases

Scorer releases are separate from miner releases. The scorer repository tags
`scorer-v<semver>`; the miner repository tags `v<semver>` and pins a scorer version in
`package.json` (`scorer.version` / `scorer.abi`).

## Tag and version contract

- Tag shape: `scorer-v0.1.0` or a prerelease such as `scorer-v0.2.0-beta.1`.
- The tag must be on `main`, and its base version must equal `project(... VERSION ...)` in
  `CMakeLists.txt`.
- The ABI version is `GLYPH_SCORER_ABI_VERSION` in
  `include/glyph/scorer/glyph_scorer.h` (currently **2**). It is copied into
  `manifest.json`; the miner refuses a library whose exported ABI differs.
- Prerelease tags publish GitHub prereleases. Stable tags become `latest`.

## Artifacts

| Platform | Library | CLI |
| --- | --- | --- |
| `linux-x64` | `libglyph_scorer-linux-x64.so` | `glyph-scorer-linux-x64` |
| `linux-arm64` | `libglyph_scorer-linux-arm64.so` | `glyph-scorer-linux-arm64` |
| `darwin-x64` | `libglyph_scorer-darwin-x64.dylib` | `glyph-scorer-darwin-x64` |
| `darwin-arm64` | `libglyph_scorer-darwin-arm64.dylib` | `glyph-scorer-darwin-arm64` |

Each release also publishes:

- `SHA256SUMS` — checksums for all eight binary assets.
- `manifest.json` — schema 1; product, version, git SHA, ABI, publish time, per-platform
  asset names/URLs/SHA-256/size, `cpuDispatch`, and CPU notes, plus license, third-party,
  and GPU status.
- `LICENSE` — Apache-2.0 for the Glyph Pool repository code.
- `THIRD_PARTY.md` and `QUBIC-CORE-LICENSE.md` — the vendored `qubic/core` notice and
  upstream license text.

## CPU dispatch

One library per target contains every compiled path; runtime dispatch picks the best one:

- `linux-x64` and `darwin-x64`: AVX-512 (F/CD/BW/VL/DQ/VBMI/GFNI), AVX2
  (BMI/BMI2/LZCNT), scalar.
- `linux-arm64` and `darwin-arm64`: scalar only. **No NEON kernel exists in this
  release.** The manifest says `cpuDispatch: ["scalar"]`; do not infer ARM SIMD support
  from the presence of the asset.

`GLYPH_SCORER_FORCE_BACKEND=scalar|avx2|avx512` is a diagnostic override only. Production
callers do not choose a build.

## macOS install name

The release build sets the dylib install name to `@rpath/libglyph_scorer.dylib`.
`scripts/package_release.sh` rewrites the copied asset to that id and fails the workflow if
`otool -D` does not match. The miner loads the library by absolute path beside its
executable, so no `DYLD_LIBRARY_PATH` is needed. A future app bundle that links the
library should embed it under `Contents/Frameworks` and rely on `@rpath`.

## Licensing

The vendored `qubic/core` kernels are **source-available under the Anti-Military License,
not Apache-2.0 and not OSI-approved**. Every release carries
`QUBIC-CORE-LICENSE.md` and `THIRD_PARTY.md`; binary redistribution must keep those notices
and observe the upstream restrictions. AArch64 builds do not link the vendored x86
kernels but still ship the notices.

## GPU

CPU-only release. `glyph_scorer_capabilities()` reports CPU; GPU selection returns
`GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE`. A GPU helper is future work and must be bit-exact
against the CPU paths before it is advertised.

## Local reproduction

```sh
cmake --preset release -DGLYPH_SCORER_GIT_SHA=000000000000
cmake --build --preset release --parallel
sh scripts/package_release.sh linux-x64 build/release dist
GLYPH_SCORER_LIB=dist/libglyph_scorer-linux-x64.so bun examples/ffi/score.mjs
```

The workflow's smoke check loads only `glyph_scorer_version`,
`glyph_scorer_abi_version`, `glyph_scorer_cpu_backend`, and `glyph_scorer_capabilities` so
it stays fast on every runner. Full scoring conformance is covered by the normal CI test
suite and the provider fixture example.
