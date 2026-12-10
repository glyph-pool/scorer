# Windows DLL validation

The scorer ships `libglyph_scorer.dll`, a CPU-only x86-64 shared library with the
stable C ABI in [`include/glyph/scorer/glyph_scorer.h`](../include/glyph/scorer/glyph_scorer.h).
The miner loads it by path through `bun:ffi`; there is no import library and no
link-time dependency. [`tests/windows/abi_smoke.c++`](../tests/windows/abi_smoke.c++)
validates that shipped artifact the same way: it loads the DLL by path with the
Win32 loader, resolves every public entry point through `GetProcAddress`, and
exercises the integration path.

The harness contains no scoring code. It pins the public epoch-243 provider
fixture from [`tests/provider_fixture.hpp`](../tests/provider_fixture.hpp) (targets,
seed, anchor, public key, task hash, and the core-reference score/shift/ranking
key) and the parent rating recorded in
[`examples/ffi/fixture.json`](../examples/ffi/fixture.json), then checks the DLL's
results against those constants. A change to scoring logic can only make the
harness fail; the harness cannot silently reimplement it.

## What the harness verifies

1. **Load by path.** `LoadLibraryExW(..., LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
   LOAD_LIBRARY_SEARCH_SYSTEM32)`. Dependencies must come from the DLL's own
   directory or System32; the current directory and `PATH` are excluded on
   purpose. A DLL that needs an undeclared MinGW runtime DLL fails here, as it
   would on a stock miner host, unless that DLL is placed beside the scorer;
   the import listing then reports the extra runtime dependency.
2. **Complete export surface.** Every `GLYPH_SCORER_API` function in the public
   header is resolved by name (24 exports). A missing or renamed export fails.
3. **No POSIX-only dependency.** The harness reads the loaded PE's regular and
   delay-load import directories and rejects `cygwin1.dll`, `msys-*.dll`, and any
   ELF-style `.so` name. Every import must be a `.dll`; the list is printed.
4. **Identity.** `glyph_scorer_abi_version() == GLYPH_SCORER_ABI_VERSION` (2) and
   `glyph_scorer_version()` matches `glyph-scorer <semver>+g<12 hex>`.
5. **Capabilities and dispatch.** `glyph_scorer_capabilities()` is CPU-only;
   `glyph_scorer_cpu_feature_mask()` advertises scalar and the selected path;
   `glyph_scorer_cpu_backend()` agrees with automatic dispatch, or with
   `GLYPH_SCORER_FORCE_BACKEND` when that path is available (otherwise dispatch
   falls back to scalar, as documented in [`FFI.md`](FFI.md)).
6. **Device selection.** CPU selection succeeds. GPU and CPU|GPU requests return
   `GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE` and write no selection; empty masks and
   a null output pointer return `GLYPH_SCORER_ERR_ARGUMENT`.
7. **Fixed vector, explicit context.** Create a context for the provider spectrum
   digest, derive the root ANN, validate it as canonical, score the provider
   targets, and compare against `5690 / 0 / 0xffff163a`.
8. **Fixed vector, active context.** Compute the canonical task hash and compare
   it with the pinned hash; validate the ant nonce (`L = 1`, `K = 0`); score with
   `glyph_score_task_with_parent` and compare `score 5690`, `shift 0`,
   `ranking_key 0xffff163a`, `parent_error 5884`, `parent_shift 0`. A flipped
   expected hash must return `GLYPH_SCORER_ERR_TASK_HASH` with zeroed outputs.
9. **Depth-aware and backend-explicit scoring.** `glyph_score_with_parent(...)`
   returns the pinned triple plus `parent_error`/`parent_shift`.
   `glyph_score_backend(CPU, ...)` returns the same triple.
   `glyph_score_backend(GPU, ...)` returns
   `GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE`, writes no score, and reports an error
   string.
10. **Closed failure paths.** Scoring without `glyph_scorer_init` returns
    `GLYPH_SCORER_ERR_NO_CONTEXT`; the acceptance helpers are checked at their
    boundaries.

Each pool derivation is about 512 MiB. The harness destroys the explicit context
before creating the active one, so only one pool is resident at a time; allow at
least ~1 GiB of free memory and a few seconds for init on a release build.

## Verification boundary

| Check | Linux cross build | Windows host / CI |
| --- | --- | --- |
| Harness and DLL compile and link | yes | yes |
| PE import list inspected with `objdump` | yes | yes (harness parses the loaded image) |
| `LoadLibraryExW` restricted load | **no** | yes |
| Export resolution and version/ABI/capabilities | **no** | yes |
| Backend dispatch and GPU rejection | **no** | yes |
| Fixed-vector scoring and fail-closed hash | **no** | yes |

A Linux cross-compile is a source-level check, not evidence that the DLL loads or
scores. Report the ABI test as passing only after
`glyph-scorer-windows-abi.exe` (or `ctest`) exits 0 on Windows. The pinned values
`5690 / 0 / 0xffff163a / 5884 / 0` are the core reference recorded in the fixture,
not a result produced by the cross build.

## Build the DLL

### Release cross build (Linux, what the release workflow uses)

```bash
sudo apt-get update
sudo apt-get install --yes ninja-build binutils file g++-mingw-w64-x86-64

cmake --preset windows-x64 -DGLYPH_SCORER_GIT_SHA=000000000000
cmake --build --preset windows-x64 --parallel
# build/windows-x64/libglyph_scorer.dll
sh scripts/package_release.sh windows-x64 build/windows-x64 dist
```

The `windows-x64` preset uses [`cmake/mingw-w64-x86_64.cmake`](../cmake/mingw-w64-x86_64.cmake).
All MinGW builds link `-static-libgcc -static-libstdc++` through
`glyph_scorer_mingw_runtime()`, so the DLL imports only system libraries and the
release check in `scripts/package_release.sh` passes. A DLL built without those
flags is not releasable and will fail the harness's restricted load unless the
runtime DLLs are copied beside it (see Troubleshooting).

### Native Windows build (MSYS2 MinGW64)

```bash
# In an "MSYS2 MINGW64" shell:
pacman -S --needed \
  mingw-w64-x86_64-gcc \
  mingw-w64-x86_64-cmake \
  mingw-w64-x86_64-ninja

cmake -S . -B build/windows-native -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DGLYPH_SCORER_BUILD_TESTS=OFF \
  -DGLYPH_SCORER_BUILD_BENCH=OFF
cmake --build build/windows-native --target glyph_scorer --parallel
# build/windows-native/libglyph_scorer.dll
```

Do not use the `windows-x64` preset natively: its toolchain file points at the
Linux MinGW sysroot under `/usr/x86_64-w64-mingw32`.

## Build and run the harness

The harness is a standalone CMake project so it does not change the native test
binary. The scorer's native test glob is recursive over `tests/**/*.cpp`,
`*.cc`, and `*.cxx`; the harness uses the `.c++` extension so it is never
compiled into `glyph-scorer-tests`.

### On Windows, standalone

From an MSYS2 MINGW64 shell, with the DLL built above:

```bash
DLL="$(cygpath -m "$PWD/build/windows-native/libglyph_scorer.dll")"

cmake -S tests/windows -B build/windows-abi -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DGLYPH_SCORER_WINDOWS_ABI_WERROR=ON \
  -DGLYPH_SCORER_DLL="$DLL"
cmake --build build/windows-abi --parallel
ctest --test-dir build/windows-abi --output-on-failure
```

Or run the executable directly, passing the DLL path either as the first
argument or in `GLYPH_SCORER_DLL`:

```bash
./build/windows-abi/glyph-scorer-windows-abi.exe "$DLL"

# cmd.exe
build\windows-abi\glyph-scorer-windows-abi.exe C:\path\to\libglyph_scorer.dll

# PowerShell
$env:GLYPH_SCORER_DLL = "C:\path\to\libglyph_scorer.dll"
.\build\windows-abi\glyph-scorer-windows-abi.exe
```

Exit status 0 means every check passed. A successful run ends with
`PASS: <n> checks, 0 failures` and prints the module path, import list, version,
ABI, capabilities, feature mask, selected backend, and the scored triple. Any
mismatch prints `FAIL <file>:<line>: <label>: got ..., want ...`.

### From the scorer build tree

When the harness is added after the `glyph_scorer` target exists, the DLL path
comes from the target and no cache variable is needed:

```cmake
# CMakeLists.txt, after the glyph_scorer target and enable_testing()/include(CTest).
# Keep it Windows-only so Linux and macOS builds never configure the PE harness.
if(WIN32)
    add_subdirectory(tests/windows)
endif()
```

```bash
cmake --build build/windows-native --parallel
ctest --test-dir build/windows-native --output-on-failure
```

### Cross-compile check on Linux (compile only)

The harness CMake project builds with the same toolchain file. Cross builds skip
`add_test` because the PE cannot execute on Linux, so `ctest` reports no test and
gives no false result:

```bash
cmake -S tests/windows -B build/windows-abi-cross \
  -DCMAKE_TOOLCHAIN_FILE="$PWD/cmake/mingw-w64-x86_64.cmake" \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=OFF
cmake --build build/windows-abi-cross --parallel

x86_64-w64-mingw32-objdump -p build/windows-x64/libglyph_scorer.dll \
  | sed -n 's/^[[:space:]]*DLL Name:[[:space:]]*//p' | sort -u
```

The current release build should print only `KERNEL32.dll` and `msvcrt.dll`.
This checks the source, signatures, export names, and static-runtime packaging;
the load, dispatch, scoring, and GPU-rejection checks still require Windows.

### Each compiled CPU path

`GLYPH_SCORER_FORCE_BACKEND` must be set before the process starts (the library
caches it). Run the harness once per path:

```bash
for backend in scalar avx2 avx512; do
  GLYPH_SCORER_FORCE_BACKEND="$backend" \
    ctest --test-dir build/windows-abi --output-on-failure
done
```

```powershell
foreach ($backend in "scalar", "avx2", "avx512") {
  $env:GLYPH_SCORER_FORCE_BACKEND = $backend
  ctest --test-dir build/windows-abi --output-on-failure
}
Remove-Item Env:GLYPH_SCORER_FORCE_BACKEND
```

If the host CPU does not expose the requested path, the library falls back to
scalar by design and the harness expects scalar when the feature-mask bit is
absent. Hosted CI runners may not expose AVX-512; use a self-hosted AVX-512 host
when that path must be exercised, and check the printed `cpu feature mask`.

## CI wiring

These jobs are self-contained; the release workflow only cross-compiles the DLL
and never executes a Windows binary.

### Native Windows job (runs the ABI test)

```yaml
windows-abi:
  name: windows-abi
  runs-on: windows-latest
  timeout-minutes: 30
  defaults:
    run:
      shell: msys2 {0}
  steps:
    - uses: actions/checkout@v4

    - uses: msys2/setup-msys2@v2
      with:
        msystem: MINGW64
        update: true
        install: >-
          mingw-w64-x86_64-gcc
          mingw-w64-x86_64-cmake
          mingw-w64-x86_64-ninja

    - name: Build DLL and ABI harness
      run: |
        set -euo pipefail
        cmake -S . -B build/windows-native -G Ninja \
          -DCMAKE_BUILD_TYPE=Release \
          -DGLYPH_SCORER_BUILD_TESTS=OFF \
          -DGLYPH_SCORER_BUILD_BENCH=OFF \
          -DGLYPH_SCORER_GIT_SHA="${GITHUB_SHA:0:12}"
        cmake --build build/windows-native --target glyph_scorer --parallel

        cmake -S tests/windows -B build/windows-abi -G Ninja \
          -DCMAKE_BUILD_TYPE=Release \
          -DGLYPH_SCORER_WINDOWS_ABI_WERROR=ON \
          -DGLYPH_SCORER_DLL="$(cygpath -m "$PWD/build/windows-native/libglyph_scorer.dll")"
        cmake --build build/windows-abi --parallel

    - name: Run ABI smoke test
      run: ctest --test-dir build/windows-abi --output-on-failure

    - name: Run each compiled CPU path
      run: |
        set -euo pipefail
        for backend in scalar avx2 avx512; do
          echo "== $backend =="
          GLYPH_SCORER_FORCE_BACKEND="$backend" \
            ctest --test-dir build/windows-abi --output-on-failure
        done
```

### Linux cross-compile job (compiles and inspects imports only)

```yaml
windows-abi-cross:
  name: windows-abi-cross
  runs-on: ubuntu-latest
  timeout-minutes: 30
  steps:
    - uses: actions/checkout@v4

    - name: Install MinGW toolchain
      run: |
        sudo apt-get update
        sudo apt-get install --yes ninja-build binutils file g++-mingw-w64-x86-64

    - name: Build DLL
      run: |
        cmake --preset windows-x64 -DGLYPH_SCORER_GIT_SHA="${GITHUB_SHA:0:12}"
        cmake --build --preset windows-x64 --parallel

    - name: Cross-compile the ABI harness
      run: |
        cmake -S tests/windows -B build/windows-abi-cross \
          -DCMAKE_TOOLCHAIN_FILE="$PWD/cmake/mingw-w64-x86_64.cmake" \
          -DCMAKE_BUILD_TYPE=Release \
          -DBUILD_TESTING=OFF
        cmake --build build/windows-abi-cross --parallel

    - name: Reject non-Windows dependencies in the DLL
      run: |
        set -euo pipefail
        deps="$(x86_64-w64-mingw32-objdump -p build/windows-x64/libglyph_scorer.dll \
          | sed -n 's/^[[:space:]]*DLL Name:[[:space:]]*//p' | sort -u)"
        printf '%s\n' "$deps"
        if printf '%s\n' "$deps" | grep -Eiq 'cygwin|msys-|\.so$'; then
          echo "POSIX-only dependency in the Windows DLL" >&2
          exit 1
        fi
        if printf '%s\n' "$deps" | grep -Eiq 'libstdc\+\+|libgcc_s|libwinpthread'; then
          echo "MinGW runtime dependency; build with -static-libgcc -static-libstdc++" >&2
          exit 1
        fi
```

## Troubleshooting

- **`LoadLibraryExW failed (Win32 error 126)` / `ERROR_MOD_NOT_FOUND`.** A
  dependency is not in the DLL directory or System32. Inspect the DLL's imports
  with `x86_64-w64-mingw32-objdump -p <dll> | grep 'DLL Name'` (cross build) or
  `dumpbin /dependents <dll>`. A DLL built without the project's static-runtime
  flags imports `libstdc++-6.dll` and `libgcc_s_seh-1.dll`; copy them beside
  `libglyph_scorer.dll` for local runs, or rebuild with the project flags:

  ```bash
  cp "$(x86_64-w64-mingw32-g++ -print-file-name=libstdc++-6.dll)" build/windows-x64/
  cp "$(x86_64-w64-mingw32-g++ -print-file-name=libgcc_s_seh-1.dll)" build/windows-x64/
  ```

- **`LoadLibraryExW failed (Win32 error 87)` / `ERROR_INVALID_PARAMETER`.** The
  restricted-search flags need Windows 8 or later with KB2533623 (present on all
  supported Windows 10/11 hosts). Do not run the test on an older loader.
- **`ERROR_BAD_EXE_FORMAT` (193).** The DLL is not x86-64, or a 32-bit host is
  running a 64-bit DLL. The harness project requires `CMAKE_SYSTEM_PROCESSOR` to
  be `x86_64`/`AMD64`.
- **Out of memory during init.** One epoch pool is about 512 MiB. The harness
  holds one at a time; free memory or run it on a host with ~1 GiB available.
- **Timeouts.** `glyph_scorer_init` takes about 1.8 s in a release build and can
  be much slower in a debug build. The registered test timeout is 600 s.
