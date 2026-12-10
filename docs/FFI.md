# Shared-library C ABI (Bun `bun:ffi`)

The TUI miner loads `libglyph_scorer.so` (Linux) or `libglyph_scorer.dylib` (macOS) directly
over `bun:ffi`. The pool does **not** load the library: it calls the scorer's HTTP service. There
is no subprocess, no stdio sidecar, no framing layer, and no socket on the FFI path. The header is [`include/glyph/scorer/glyph_scorer.h`](../include/glyph/scorer/glyph_scorer.h).

## ABI version

`GLYPH_SCORER_ABI_VERSION` is **2**. Version 2 adds the parent-rating outputs and the
GPU-boundary functions; the original `glyph_score` signature is unchanged. The miner must
accept ABI 2. `glyph_scorer_abi_version()` returns it.

## Init seed semantics

```c
int32_t glyph_scorer_init(const uint8_t* mining_seed, size_t mining_seed_len,
                          char* error, size_t error_len);
```

- `mining_seed` is the provider epoch **`spectrumDigest`**, exactly 32 bytes. It is the
  random-pool seed. This function derives the pool (about 1.8 s release) and installs the
  active process context.
- Do **not** pass the identity public key as the mining seed. The public key is a separate
  32-byte argument to `glyph_score`/`glyph_score_with_parent`, and is the provider
  assignment `publicKey`.
- Call `glyph_scorer_init` once before worker threads start. It is safe to call again
  (for example at an epoch change); in-flight calls keep the old context alive.
- `glyph_scorer_shutdown()` releases the active context at shutdown.

For processes that hold multiple epochs, use the explicit context API:

```c
int32_t glyph_scorer_context_create(const uint8_t* mining_seed, size_t len,
                                    glyph_scorer_context** out, char* error,
                                    size_t error_len);
void    glyph_scorer_context_destroy(glyph_scorer_context* context);
int32_t glyph_score_context(const glyph_scorer_context* context, ...);
```

A context is immutable after creation and may be shared by any number of scoring threads.

## Ownership

- Every input buffer is owned by the caller. The library never retains an input pointer
  after the call returns. The only copied input is the 32-byte seed in
  `glyph_scorer_init`.
- Output buffers are caller-owned. `error` may be NULL when `error_len` is 0; otherwise it
  is NUL-terminated and truncated if needed.
- No exception crosses the ABI. Every function returns a stable negative code on failure.

## Thread safety

- `glyph_score`, `glyph_score_with_parent`, `glyph_score_task`,
  `glyph_score_task_with_parent`, `glyph_score_context`, the validators, and
  `glyph_scorer_derive_root` are reentrant. The active context is immutable and shared
  read-only. Each OS thread keeps its own engine scratch in thread-local storage.
- `glyph_scorer_init` may run concurrently with scoring; a scoring call snapshot the
  active context first, so an epoch swap does not destroy memory in use.
- `glyph_scorer_context_destroy` must not race calls that still use that context. Join
  workers first, or use `std::shared_ptr`-like external lifetime management.
- The selected ISA is process-global and reported by `glyph_scorer_cpu_backend()`.

## CPU dispatch

One binary contains all compiled paths. Runtime dispatch selects:

1. **AVX-512** when the CPU exposes F, CD, BW, VL, DQ, VBMI, GFNI, BMI, BMI2, LZCNT.
2. **AVX2** when the CPU exposes AVX2, BMI, BMI2, LZCNT.
3. **Scalar** otherwise.

`glyph_scorer_cpu_backend()` returns `"avx512"`, `"avx2"`, or `"scalar"`. The AVX2 path
uses a single-replay sliding advance on the gather tick; the AVX-512 path requires
VBMI+GFNI. A CPU with AVX-512BW/DQ/VL but no VBMI/GFNI reports `avx2`.
`glyph_scorer_cpu_feature_mask()` returns bits: `1` scalar, `2` AVX2, `4` AVX-512.
`GLYPH_SCORER_FORCE_BACKEND=scalar|avx2|avx512` is a diagnostic override for validating one
binary on every path. Miners do not choose a build or a backend in production.

All paths must return identical `score`, `shift`, `ranking_key`, `parent_error`, and
`parent_shift`. The conformance fixture is the epoch-243 provider task and the pinned core
reference triple.

## Scoring functions

The exact integration ABI requested by the miner is:

```c
const char* glyph_scorer_version(void);

int32_t glyph_score(
    const uint8_t* targets, size_t targets_len, uint32_t shift_limit,
    const uint8_t* parent_ann, size_t parent_ann_len, uint32_t parent_shift,
    const uint8_t* public_key, const uint8_t* nonce, const uint8_t* anchor_digest,
    uint32_t threshold,
    uint32_t* out_score, uint32_t* out_shift, uint32_t* out_ranking_key,
    char* error, size_t error_len);
```

Return 0 on success, a negative code on failure. `threshold` is the provider's **maximum
allowed error count** (4350 live); it must satisfy core's `checkAlgoThreshold`: strictly
greater than 3504 and strictly less than 8760. A candidate is good when
`score <= threshold`; never invert this.

Lengths and ranges:

| Input | Requirement |
| --- | --- |
| `targets` | exactly `8760 + shift_limit` bytes, each 0..2 |
| `shift_limit` | 0..168 |
| `parent_ann` | exactly 34,816 bytes, canonical layout |
| `parent_shift` | 0..168 and <= `shift_limit` |
| `public_key`, `nonce`, `anchor_digest` | exactly 32 bytes each |
| `threshold` | 3504 < threshold < 8760 |

`glyph_score` does not bind a task descriptor. Callers that have a task hash must use
`glyph_score_task`/`glyph_score_task_with_parent`, which recompute the canonical hash and
fail closed. The HTTP service always uses the full path.

### Depth-aware variant

```c
int32_t glyph_score_with_parent(
    const uint8_t* targets, size_t targets_len, uint32_t shift_limit,
    const uint8_t* parent_ann, size_t parent_ann_len, uint32_t parent_shift,
    const uint8_t* public_key, const uint8_t* nonce, const uint8_t* anchor_digest,
    uint32_t threshold,
    uint32_t* out_score, uint32_t* out_shift, uint32_t* out_ranking_key,
    uint32_t* out_parent_error, uint32_t* out_parent_shift,
    char* error, size_t error_len);
```

Same inputs and result plus `parent_error`/`parent_shift`: the parent network's rating on
the **child's task frames**, before any mutation, matching core `getAntParentRating()`.
This is not the recorded parent score from another task. `parent_error = 0xFFFFFFFF` is
core's invalid sentinel and means the parent could not be rated within the tick limit;
reject that candidate. The pool's depth gate uses it:

```c
if (child.shift > shift_limit) reject;
if (!glyph_scorer_clears_floor(child_score, child_shift, threshold)) reject;
if (!glyph_scorer_improves_parent(child_score, child_shift,
                                  parent_error, parent_shift)) reject;
```

`glyph_scorer_improves_parent` implements core `Rating::isBetterThan`: higher shift wins,
then lower error, strictly. It returns 0 for either sentinel. A single timed-out rollout is
rejected and rolled back; it does not abort the whole walk. Only a real deadline aborts.

### Task-hash-bound variants

```c
int32_t glyph_score_task(
    const char* task_id, size_t task_id_len, uint32_t epoch,
    const uint8_t* expected_task_hash, const uint8_t* targets, size_t targets_len,
    uint32_t shift_limit, uint32_t max_mutations,
    const uint8_t* parent_ann, size_t parent_ann_len, uint32_t parent_shift,
    const uint8_t* public_key, const uint8_t* nonce, const uint8_t* anchor_digest,
    uint32_t threshold,
    uint32_t* out_score, uint32_t* out_shift, uint32_t* out_ranking_key,
    char* error, size_t error_len);

int32_t glyph_score_task_with_parent(... same plus parent outputs ...);
```

These use the active context's mining seed (the spectrum digest) as `mining_seed` in the
canonical descriptor. `max_mutations` is the provider `nonceRules.kMax` (255 live).
`glyph_task_hash` computes the same hash for the caller:

```c
int32_t glyph_task_hash(
    const char* task_id, size_t task_id_len, uint32_t epoch,
    const uint8_t* mining_seed, const uint8_t* anchor_digest,
    uint32_t shift_limit, uint32_t max_mutations,
    const uint8_t* targets, size_t targets_len,
    uint8_t* out_hash, char* error, size_t error_len);
```

### Other helpers

```c
int32_t glyph_scorer_validate_nonce(const uint8_t* nonce, size_t nonce_len,
                                    uint32_t mode, uint32_t max_mutations,
                                    uint32_t* out_changes_per_step,
                                    uint32_t* out_mutation_budget,
                                    char* error, size_t error_len);
int32_t glyph_scorer_validate_ann(const uint8_t* ann, size_t ann_len,
                                  char* error, size_t error_len);
int32_t glyph_scorer_derive_root(const glyph_scorer_context* context,
                                 const uint8_t* public_key, uint8_t* out_ann,
                                 size_t out_ann_len, char* error, size_t error_len);
int32_t glyph_scorer_is_good_score(uint32_t score, uint32_t threshold);
int32_t glyph_scorer_clears_floor(uint32_t score, uint32_t shift, uint32_t threshold);
int32_t glyph_scorer_improves_parent(uint32_t child_error, uint32_t child_shift,
                                     uint32_t parent_error, uint32_t parent_shift);
```

`mode`: 0 standalone, 1 ant. `derive_root` writes exactly 34,816 canonical bytes.

## Error codes

| Code | Value | Meaning |
| --- | --- | --- |
| `GLYPH_SCORER_OK` | 0 | Success |
| `GLYPH_SCORER_ERR_ARGUMENT` | -1 | Null/out-of-range argument |
| `GLYPH_SCORER_ERR_NO_CONTEXT` | -2 | `glyph_scorer_init` was not called |
| `GLYPH_SCORER_ERR_TASK` | -3 | Invalid task/targets |
| `GLYPH_SCORER_ERR_TASK_HASH` | -4 | Canonical task hash mismatch |
| `GLYPH_SCORER_ERR_ANN` | -5 | Invalid ANN |
| `GLYPH_SCORER_ERR_NONCE` | -6 | Non-canonical nonce |
| `GLYPH_SCORER_ERR_PARENT_SHIFT` | -7 | Parent shift out of range or above limit |
| `GLYPH_SCORER_ERR_THRESHOLD` | -8 | Threshold outside core's valid range |
| `GLYPH_SCORER_ERR_DEADLINE` | -9 | Deadline exceeded |
| `GLYPH_SCORER_ERR_WALK_TIMEOUT` | -10 | Fixed tick replay limit reached |
| `GLYPH_SCORER_ERR_INTERNAL` | -11 | Internal failure |
| `GLYPH_SCORER_ERR_BUSY` | -12 | Admission/pool busy |
| `GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE` | -13 | Requested device backend is absent |

`glyph_scorer_strerror(code)` returns a static human-readable string.

## Device/GPU boundary

`glyph_scorer_capabilities()` returns `GLYPH_SCORER_BACKEND_CPU` in this release. GPU is
reserved but not advertised. `glyph_scorer_select_backend(requested, out_selected, ...)`
validates a CPU, GPU, or CPU|GPU mask against capabilities and returns
`GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE` for a missing device; it never silently substitutes
GPU. `glyph_score_backend(GLYPH_SCORER_BACKEND_GPU, ...)` also returns that error without
writing a score. A future real GPU backend must keep the same result shape and be
bit-exact; see [GPU.md](GPU.md).

## Bun example

[`examples/ffi/score.mjs`](../examples/ffi/score.mjs) loads the release library, calls
`glyph_scorer_init` with the provider spectrum digest, validates a nonce, computes the
task hash, scores the epoch-243 fixture through `glyph_score_with_parent`, and checks
`score 5690`, `shift 0`, `ranking_key 0xffff163a`, `parent_error 5884`,
`parent_shift 0`, and `improves_parent == 1`.

```bash
cmake --preset release && cmake --build --preset release
bun examples/ffi/score.mjs
```

The library path is `build/release/libglyph_scorer.so` on Linux and
`build/release/libglyph_scorer.dylib` on macOS; override with `GLYPH_SCORER_LIB`.

## Artifacts

A scorer release is tagged `scorer-v<semver>` and publishes one library per target.
Every library contains all compiled CPU paths and performs runtime dispatch; there is no
user-selected AVX2/AVX-512 build. See [RELEASE.md](RELEASE.md) for the tag/version contract,
workflow, manifest fields, and macOS install name.

| Platform | Library asset | CLI asset | CPU paths |
| --- | --- | --- | --- |
| Linux x86_64 | `libglyph_scorer-linux-x64.so` | `glyph-scorer-linux-x64` | AVX-512, AVX2, scalar |
| Linux aarch64 | `libglyph_scorer-linux-arm64.so` | `glyph-scorer-linux-arm64` | scalar only |
| macOS x86_64 | `libglyph_scorer-darwin-x64.dylib` | `glyph-scorer-darwin-x64` | AVX-512, AVX2, scalar |
| macOS arm64 | `libglyph_scorer-darwin-arm64.dylib` | `glyph-scorer-darwin-arm64` | scalar only |

The release also contains `SHA256SUMS`, `manifest.json`, `LICENSE`, `THIRD_PARTY.md`, and
`QUBIC-CORE-LICENSE.md`. `manifest.json` records the version, 12-hex git SHA, ABI version,
per-platform library/CLI names, SHA-256 values and `librarySoname`, the runtime CPU
dispatch set, and the license/third-party notices. On Linux the SONAME is
`libglyph_scorer.so.<ABI>`; the macOS install name is `@rpath/libglyph_scorer.dylib`.
AArch64 is scalar-only in this release; there is no NEON kernel and the manifest does not
claim one.

The library file name inside a Bun install is the platform-local name
(`libglyph_scorer.so` or `libglyph_scorer.dylib`). The macOS dylib install name is
`@rpath/libglyph_scorer.dylib`; the miner loads it by absolute path beside its executable,
so no `DYLD_LIBRARY_PATH` or rpath setup is required.

### Licensing

The Glyph Pool repository code is Apache-2.0, but the x86 scorer compiles vendored
`qubic/core` scoring kernels. That upstream code is source-available under the
**Anti-Military License**, not Apache-2.0 and not OSI-approved. Redistributing an x86
library requires the upstream license text (`QUBIC-CORE-LICENSE.md`), the modification
notice (`THIRD_PARTY.md`), and compliance with its restrictions. AArch64 and the
independent scalar fallback do not link the vendored x86 kernels, but the release still
ships the notices with every asset. See [THIRD_PARTY.md](../THIRD_PARTY.md).

### GPU

This release is CPU-only. `glyph_scorer_capabilities()` returns
`GLYPH_SCORER_BACKEND_CPU`; GPU selection returns
`GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE`. A GPU helper is future work and must be bit-exact
against the CPU paths before it is advertised; see [GPU.md](GPU.md).

### Packaging into a Bun executable

The miner release pipeline downloads the matching scorer asset and installs the library
beside the Bun binary:

1. Ship one library per target (`linux-x64`, `linux-arm64`, `darwin-arm64`; `darwin-x64`
   is available for future miner targets).
2. Place the platform-local library next to `glyph-miner`
   (`libglyph_scorer.so` / `libglyph_scorer.dylib`).
3. The miner resolves `GLYPH_SCORER_LIB`, then the executable directory, then
   `$XDG_CACHE_HOME/glyph-pool/scorer/libglyph_scorer.{so,dylib}`. It verifies the ABI
   before use and reports `scorer.unavailable` when none loads; it never fabricates a
   score.
4. Select CPU-only, GPU-only, or CPU+GPU with `glyph_scorer_capabilities()` and
   `glyph_scorer_select_backend()`; do not silently downgrade a GPU-only request.
5. On macOS, the extracted/bundled library inherits the enclosing app or binary signing
   policy; sign/notarize it with the app bundle. On Linux, install it mode `0755` beside
   the binary and keep any writable cache copy outside the working directory.

ARM64 currently has the scalar fallback only; a NEON kernel is future work.
