# GPU backend boundary

Status: interface reserved, **no GPU implementation exists in this repository**. A
CPU-only build must return `GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE` for GPU requests. There
is no fallback that pretends to use a GPU.

## What the miner ships

The miner needs three deployment modes:

| Mode | Behavior |
| --- | --- |
| CPU-only | Load the CPU library; `glyph_scorer_capabilities()` reports CPU. |
| GPU-only | Require `GLYPH_SCORER_BACKEND_GPU`; fail startup if it is not advertised. |
| CPU+GPU | Select both; schedule whole walks across CPU and GPU workers. A single walk stays on one device. |

The miner must query capabilities and then select explicitly:

```c
uint32_t caps = glyph_scorer_capabilities();
uint32_t selected = 0;
int32_t rc = glyph_scorer_select_backend(requested_mask, &selected, error, error_len);
if (rc != 0) { /* do not silently downgrade a GPU-only request */ }
```

For a CPU+GPU host, the scheduler belongs to the miner/pool, not to a single scoring call.
Each walk is independent and deterministic, so any worker may take it.

## Required result contract

A GPU backend must be byte-exact with the CPU path for the same inputs:

```text
score, shift, ranking_key, parent_error, parent_shift
```

"Bit-exact" means every integer matches the pinned core reference. It is not a tolerance.
A GPU kernel that is faster but differs by one error is a correctness bug and must not be
advertised. The CPU conformance fixture (epoch-243 task, root ANN, nonce, parent rating
5884/0, child 5690/0) is the minimum gate; the same suite must pass with the GPU backend
selected.

## Inputs and validation

The CPU host validates the envelope before dispatch:

- canonical task descriptor and SHA-256 task hash;
- target length `8760 + shift_limit` and trit range;
- canonical 34,816-byte ANN, neighbour indices, start/LUT trits;
- parent shift bounds;
- nonce canonicality and provider `kMax`;
- threshold range.

A GPU backend receives already-validated buffers and must not relax any check. If a future
backend supports batching, it must preserve request order and per-item status exactly.

## Memory and ownership

- The random pool is approximately 512 MiB per seed. It is immutable and may be uploaded
  once per epoch or regenerated deterministically inside the backend.
- The parent ANN is 34,816 bytes; targets are at most 8,928 bytes; each walk needs the
  mutation-seed material (80,000 bytes) and the working arrays.
- Buffers are caller-owned at the ABI boundary. A GPU backend may copy to device memory,
  but must not retain host pointers after the call returns.
- Device memory allocation failure is a typed error, never a zero score.
- A walk must not be split across devices; results are per-walk.

## Determinism

- No floating point in the scoring path.
- No unordered atomics or nondeterministic reductions. If a parallel reduction is used, it
  must have a fixed order and an integer result.
- No dependence on clock, occupancy, warp scheduling, or device count.
- Kernel launches must be repeatable run to run. Validate with repeated runs and against
  the CPU scalar/AVX2/AVX-512 results.

## Backend layout

A future implementation should live behind the existing ABI, for example:

```text
src/gpu/                 CUDA or OpenCL implementation
  backend.cu/.cpp        exposes the same score() contract
  interface.hpp          host-side dispatch and capability reporting
```

`glyph_scorer_capabilities()` sets `GLYPH_SCORER_BACKEND_GPU` only when the real backend
is linked and initialized successfully. `glyph_score_backend(GLYPH_SCORER_BACKEND_GPU, ...)`
then dispatches to it. The CPU-only code path remains the reference and the fallback for
unsupported devices.

Build options are expected to be explicit:

```text
GLYPH_SCORER_ENABLE_GPU=OFF   # default; no fake GPU
GLYPH_SCORER_ENABLE_GPU=ON    # requires a real CUDA/OpenCL toolchain and tests
```

A build that enables GPU but cannot initialize a device must still answer
`glyph_scorer_capabilities()` without the GPU bit and return
`GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE`; it must not fabricate scores.

## Non-goals

- No GPU emulation or CUDA-on-CPU shim is shipped as a "GPU" backend.
- No CPU+GPU scheduling inside one `glyph_score` call.
- No change to the canonical task hash, nonce, ANN, or parent-rating semantics.
- No tolerance-based acceptance.
