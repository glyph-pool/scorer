# Scorer releases

Scorer releases are separate from miner releases. The scorer repository tags
`scorer-v<semver>`; the miner repository tags `v<semver>` and pins a scorer version in
`package.json` (`scorer.version` / `scorer.abi`).

The release supports two targets only: **Linux x86-64** and **Windows x86-64**. There are
no artifacts, runners, checksum entries, or manifest platforms beyond those two.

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
| `windows-x64` | `libglyph_scorer-windows-x64.dll` | not shipped |

`scripts/package_release.sh <platform> [build-dir] [out-dir]` produces these names from
the matching build tree. It rejects a mislabeled architecture, a Linux library without the
expected SONAME, a Windows DLL with a MinGW runtime DLL dependency, or a library that does
not export every `GLYPH_SCORER_API` function declared in the public header.

Each release also publishes:

- `SHA256SUMS` — checksums for the three binary assets; the workflow verifies it with
  `sha256sum --check` before publishing.
- `glyph-scorer-<platform>.spdx.json` — one SPDX SBOM per platform; each build also
  carries a GitHub build-provenance attestation covering its library, CLI if present, and
  SBOM.
- `manifest.json` — schema 1; product, version, 12-hex git SHA, ABI, commit time,
  per-platform asset names/URLs/SHA-256/size/`librarySoname` where applicable,
  `cpuDispatch`, plus license, third-party, and GPU status. The workflow re-hashes every
  manifest entry and checks that the platform map is exactly
  `linux-x64` and `windows-x64`.
- `LICENSE` — Apache-2.0 for the Glyph Pool repository code.
- `THIRD_PARTY.md` and `QUBIC-CORE-LICENSE.md` — the vendored `qubic/core` notice and
  upstream license text.

## Build images

| Platform | Runner | Toolchain | Runtime requirement |
| --- | --- | --- | --- |
| `linux-x64` | `ubuntu-22.04` | `g++-12` | library: glibc >= 2.32, `GLIBCXX_3.4.19` |
| `windows-x64` | `ubuntu-24.04` | `g++-mingw-w64-x86-64` (GCC 13) | Windows x64; system DLLs only |

`linux-x64` installs `g++-12` explicitly: the image default (g++ 11) cannot compile the
vendored K12 header, while `g++-12` still targets the older glibc baseline. The release
workflow runs `scripts/check_glibc_baseline.sh` against the shipped library and fails if it
references a symbol newer than `GLIBC_2.32` or `GLIBCXX_3.4.19`. Re-measure the baseline
when the toolchain or source changes.

The Windows job cross-compiles on `ubuntu-24.04` with MinGW-w64 (GCC 13). Ubuntu 22.04's
MinGW package is GCC 10, which cannot compile the vendored K12 header; 24.04 is the
oldest pinned image with a supported MinGW compiler. No Windows build runner is involved,
so the DLL is built from the same tagged commit and the same containerized toolchain every
time. The DLL statically links libgcc/libstdc++, which keeps its dynamic
dependency set to `KERNEL32.dll` and `msvcrt.dll`; the packaging script enforces that.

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
symlinks on Linux; `scripts/package_release.sh` verifies the ELF SONAME and target
architecture.

## Windows DLL

The `windows-x64` CMake preset uses `cmake/mingw-w64-x86_64.cmake` and builds only the
`glyph_scorer` target. The output is `build/windows-x64/libglyph_scorer.dll`.

- The C ABI is unchanged: the DLL exports the same `GLYPH_SCORER_API` functions as the
  Linux library, all with C linkage. `scripts/package_release.sh` parses the export list
  from `glyph_scorer.h` and checks every symbol with MinGW `nm`.
- libgcc and libstdc++ are linked statically, so a stock Windows machine needs no MinGW
  runtime installation.
- The release workflow verifies the `glyph-scorer <version>+g<sha>` identifier embedded in
  the DLL, then loads the packaged DLL with Bun on a `windows-2022` runner and checks the
  exported version, ABI, CPU backend, and capabilities.
- `-Wl,--no-insert-timestamp` removes the PE link timestamp; source-identical rebuilds
  produce the same DLL bytes.
- The release asset is renamed by the miner to the platform-local `libglyph_scorer.dll`
  and loaded by absolute path.
- No Windows CLI is shipped. The CLI is a Linux service/operations tool in this release.

## CPU dispatch

One library per target contains every compiled path; runtime dispatch picks the best one:

- `linux-x64`: AVX-512 (F/CD/BW/VL/DQ/VBMI/GFNI), AVX2 (BMI/BMI2/LZCNT), scalar.
- `windows-x64`: AVX-512 (F/CD/BW/VL/DQ/VBMI/GFNI), AVX2 (BMI/BMI2/LZCNT), scalar.

`GLYPH_SCORER_FORCE_BACKEND=scalar|avx2|avx512` is a diagnostic override only. Production
callers do not choose a build.

## Release workflow

`.github/workflows/release.yml` runs on a `scorer-v*` tag:

1. `verify` rejects a tag that is not semver-shaped, not on `main`, or not equal to the
   CMake project version.
2. `build-linux` and `build-windows` build, package, verify, attest, and upload one
   artifact set each.
3. `smoke-windows` downloads the Windows DLL and loads it through Bun FFI on a native
   Windows runner, exercising the C ABI instead of only inspecting exports.
4. `release` downloads both sets, generates `SHA256SUMS` and `manifest.json`, verifies
   them, and publishes the GitHub release.

Publishing is idempotent: if a release for the tag already exists, the workflow uploads
every asset with `--clobber` and re-applies the title, notes, and prerelease/latest flag
instead of failing on an existing release. Re-running a failed tag workflow is safe and
does not require deleting the release first.

`manifest.json` uses the tagged commit's timestamp (UTC) as `publishedAt`, not the wall
clock, so a rerun with identical binaries produces an identical manifest. SBOMs are
regenerated per run and are not byte-stable.

## Reproducibility

Release packaging is deterministic given the same source, toolchain, and runner image:

- The build identifier pins the commit (`-DGLYPH_SCORER_GIT_SHA`), not the wall clock.
- The `release` and `windows-x64` presets enable `GLYPH_SCORER_REPRODUCIBLE`, which adds
  `-ffile-prefix-map=<source>=.` and `-ffile-prefix-map=<build>=.`, so debug info,
  `DW_AT_comp_dir`, and `__FILE__` do not embed absolute paths.
- Windows also passes `-Wl,--no-insert-timestamp`, so the PE header carries no build
  timestamp.
- Assets are raw library/CLI files, so there is no archive metadata to normalize;
  `SHA256SUMS` is the published identity.
- The workflow pins the runner images above. A different compiler, libc, or MinGW package
  produces different bytes even with identical sources, so byte-for-byte reproduction
  requires the same image.

## Licensing

The vendored `qubic/core` kernels are **source-available under the Anti-Military License,
not Apache-2.0 and not OSI-approved**. Both release targets are x86-64 and link those
kernels, so every release carries `QUBIC-CORE-LICENSE.md` and `THIRD_PARTY.md`; binary
redistribution must keep those notices and observe the upstream restrictions.

## GPU

CPU-only release. `glyph_scorer_capabilities()` reports CPU; GPU selection returns
`GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE`. A GPU helper is future work and must be bit-exact
against the CPU paths before it is advertised.

## Local reproduction

Linux:

```sh
cmake --preset release -DGLYPH_SCORER_GIT_SHA="$(git rev-parse --short=12 HEAD)"
cmake --build --preset release --parallel
sh scripts/package_release.sh linux-x64 build/release dist
sh scripts/check_glibc_baseline.sh build/release/libglyph_scorer.so
GLYPH_SCORER_LIB=dist/libglyph_scorer-linux-x64.so bun examples/ffi/score.mjs
```

The baseline check is meaningful on the release image. A build on a newer distribution can
reference newer symbols and legitimately fail the `2.32` check.

The installed tree can be checked locally too:

```sh
cmake --install build/release --prefix /tmp/scorer-install
ls -l /tmp/scorer-install/lib/libglyph_scorer.so*
```

Windows x64 (cross-compiled on Ubuntu 24.04; Jammy's MinGW GCC 10 is too old for the
vendored K12 header):

```sh
sudo apt-get install --yes ninja-build binutils file g++-mingw-w64-x86-64
cmake --preset windows-x64 -DGLYPH_SCORER_GIT_SHA="$(git rev-parse --short=12 HEAD)"
cmake --build --preset windows-x64 --parallel
sh scripts/package_release.sh windows-x64 build/windows-x64 dist
```

The workflow's Linux smoke check loads only `glyph_scorer_version`,
`glyph_scorer_abi_version`, `glyph_scorer_cpu_backend`, and `glyph_scorer_capabilities` so
it stays fast on every runner. It compares the reported version and ABI with the tag/header
instead of hardcoding them. Full scoring conformance is covered by the normal CI test
suite and the provider fixture example.
