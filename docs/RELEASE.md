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
- The compiled identifier is `<project version>+g<12-hex SHA>`, for example
  `glyph-scorer 0.1.0+g9f2c1a0b7d4e`. CMake cannot hold a prerelease suffix, so a tag such
  as `scorer-v0.2.0-beta.1` still reports `0.2.0+g<sha>`; only the tag and `manifest.json`
  carry `0.2.0-beta.1`.
- The header ABI is also the Linux SONAME major (**`libglyph_scorer.so.2`**). CMake reads
  the macro and sets `SOVERSION` from it, so bumping the header also bumps the SONAME.
- Prerelease tags publish GitHub prereleases. Stable tags become `latest`.

## Artifacts

| Platform | Library | CLI |
| --- | --- | --- |
| `linux-x64` | `libglyph_scorer-linux-x64.so` | `glyph-scorer-linux-x64` |
| `linux-arm64` | `libglyph_scorer-linux-arm64.so` | `glyph-scorer-linux-arm64` |
| `darwin-x64` | `libglyph_scorer-darwin-x64.dylib` | `glyph-scorer-darwin-x64` |
| `darwin-arm64` | `libglyph_scorer-darwin-arm64.dylib` | `glyph-scorer-darwin-arm64` |

Each release also publishes:

- `SHA256SUMS` — checksums for all eight binary assets; the workflow verifies it with
  `sha256sum --check` before publishing.
- `glyph-scorer-<platform>.spdx.json` — an SPDX SBOM per platform; each build also carries
  a GitHub build-provenance attestation covering the library, CLI, and SBOM.
- `manifest.json` — schema 1; product, version, 12-hex git SHA, ABI, publish time,
  per-platform asset names/URLs/SHA-256/size/`librarySoname`, `cpuDispatch`, and CPU
  notes, plus license, third-party, and GPU status. The workflow re-hashes every manifest
  entry and checks the Linux SONAME against the ELF before publishing.
- `LICENSE` — Apache-2.0 for the Glyph Pool repository code.
- `THIRD_PARTY.md` and `QUBIC-CORE-LICENSE.md` — the vendored `qubic/core` notice and
  upstream license text.

## Build images

| Platform | Runner | Runtime requirement |
| --- | --- | --- |
| `linux-x64` | `ubuntu-22.04`, `g++-12` | glibc >= 2.32, `GLIBCXX_3.4.19` |
| `linux-arm64` | `ubuntu-24.04-arm` | glibc >= 2.32, `GLIBCXX_3.4.19` |
| `darwin-x64` | `macos-15-intel` | macOS 13.0 |
| `darwin-arm64` | `macos-15` | macOS 13.0 |

`linux-x64` installs `g++-12` explicitly: the image default (g++ 11) cannot compile the
vendored K12 header, while `g++-12` still targets the older glibc baseline. The runtime
requirement follows the symbols the code actually uses, not the build compiler: the
shipped Linux libraries currently reference at most `GLIBC_2.32` and `GLIBCXX_3.4.19`
(far below the GCC 12 build compiler's runtime), measured with `objdump -T`. Re-measure
when the code or toolchain changes. Each Linux build baseline is no newer than the image
the corresponding miner binary is built on, so the scorer library does not raise the glibc
requirement.

## Linux SONAME and install tree

The shared library keeps a versioned Linux identity:

- SONAME: `libglyph_scorer.so.<ABI>` (currently `libglyph_scorer.so.2`).
- File version: `libglyph_scorer.so.<project version>` (currently `.0.1.0`).
- Install/build tree: `libglyph_scorer.so` -> `libglyph_scorer.so.<ABI>` ->
  `libglyph_scorer.so.<project version>`.

The release asset itself is named `libglyph_scorer-<platform>.so`, because GitHub release
assets are flat files. The miner does not link the library; it renames the asset to
`libglyph_scorer.so` and `dlopen`s it by absolute path, which needs no SONAME symlink.
Anything that *links* against a downloaded Linux asset must create the SONAME symlink
(or install the CMake install tree), otherwise the runtime loader will not find
`libglyph_scorer.so.<ABI>`. The release workflow runs `cmake --install` and verifies those
symlinks on Linux; `scripts/package_release.sh` verifies the ELF SONAME and the target
architecture of every asset it packages.

## CPU dispatch

One library per target contains every compiled path; runtime dispatch picks the best one:

- `linux-x64` and `darwin-x64`: AVX-512 (F/CD/BW/VL/DQ/VBMI/GFNI), AVX2
  (BMI/BMI2/LZCNT), scalar.
- `linux-arm64` and `darwin-arm64`: scalar only. **No NEON kernel exists in this
  release.** The manifest says `cpuDispatch: ["scalar"]`; do not infer ARM SIMD support
  from the presence of the asset.

`GLYPH_SCORER_FORCE_BACKEND=scalar|avx2|avx512` is a diagnostic override only. Production
callers do not choose a build.

## macOS install name and deployment target

The release build sets the dylib install name to `@rpath/libglyph_scorer.dylib`.
`scripts/package_release.sh` rewrites the copied asset to that id and fails the workflow if
`otool -D` does not match. The miner loads the library by absolute path beside its
executable, so no `DYLD_LIBRARY_PATH` is needed. A future app bundle that links the
library should embed it under `Contents/Frameworks` and rely on `@rpath`.

Both macOS libraries are built with `CMAKE_OSX_DEPLOYMENT_TARGET=13.0`, the minimum macOS
for the Bun runtime the miner ships, instead of inheriting the runner image's newer
baseline. The runner images are `macos-15-intel` (x64) and `macos-15` (arm64); `macos-13`
and `macos-14` were retired by GitHub Actions.

## Reproducibility

Release packaging is deterministic given the same source, toolchain, and runner image:

- The build identifier pins the commit (`-DGLYPH_SCORER_GIT_SHA`), not the wall clock.
- The `release` preset enables `GLYPH_SCORER_REPRODUCIBLE`, which adds
  `-ffile-prefix-map=<source>=.` and `-ffile-prefix-map=<build>=.`, so debug info,
  `DW_AT_comp_dir`, and `__FILE__` do not embed absolute paths and two build trees produce
  the same bytes. Dev presets keep absolute paths for source-level debugging.
- Assets are raw library/CLI files, so there is no archive metadata to normalize;
  `SHA256SUMS` is the published identity.
- The workflow pins the runner images above. A different compiler or libc produces
  different bytes even with identical sources, so byte-for-byte reproduction requires the
  same image.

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

The installed tree can be checked locally too:

```sh
cmake --install build/release --prefix /tmp/scorer-install
ls -l /tmp/scorer-install/lib/libglyph_scorer.so*
```

The workflow's smoke check loads only `glyph_scorer_version`,
`glyph_scorer_abi_version`, `glyph_scorer_cpu_backend`, and `glyph_scorer_capabilities` so
it stays fast on every runner. It compares the reported version and ABI with the tag/header
instead of hardcoding them. Full scoring conformance is covered by the normal CI test
suite and the provider fixture example.
