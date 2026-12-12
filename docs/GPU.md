# GPU backend

Status: implemented behind `-DGLYPH_SCORER_ENABLE_CUDA=ON`. A CPU-only build still
returns `GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE` for GPU requests; there is no fake
fallback.

## Device buffer cache

Each process keeps one cache of device blocks per device and one non-blocking
stream per device (`cudaStreamCreateWithFlags(..., cudaStreamNonBlocking)`).
Parent ANN, targets, mutation seeds, nonces, errors and shifts are requested
from the cache; a miss allocates a power-of-two bucket (256-byte floor) and a
hit takes the smallest free block that still holds the request, so a bucket
that grew keeps serving smaller batches. Tail masking is explicit: the kernel
is launched with the exact nonce count and only the requested error/shift
elements are copied back, so capacity beyond the live tail is never read.

The cache is enabled by default with a process-wide 512 MiB retention cap:

```text
GLYPH_SCORER_CUDA_CACHE_MB=512   # default; total across all devices
GLYPH_SCORER_CUDA_CACHE_MB=0     # disable retention; allocate per call
```

Free blocks are evicted least recently used across all devices to stay under
the retention cap. A request that cannot fit is still served (uncached) for that call and
the block is freed on return instead of retained. All copies and the kernel run
on the device stream and are synchronized before the host results are read.

Failure handling separates recoverable pressure from a poisoned context:

- A device allocation failure frees the retained cache, retries the acquisition
  once, and otherwise runs the allocate-per-call path for that batch. The batch
  is not re-scored after a kernel has started.
- A sticky fault (`illegal address`, `launch failure`, `illegal instruction`,
  `misaligned address`, `hardware stack`, `invalid PC`/`address space`) frees
  that device's cache, emits one `scorer.cuda_fatal` record on stderr, and fails
  the call. The failed batch is never retried; the primary context is reset on
  the next call for that device, which is the scorer-library equivalent of the
  pool restarting a worker.

Unit tests cover bucket growth, shrink/odd sizes, the cap, LRU order, pressure
bypass, allocation failure and generation invalidation with a fake allocator.
The bit-for-bit equivalence tests compare the cached path with the retained
allocate-per-call path and skip when no CUDA device is visible. Re-run
`bench/cuda_batch_bench.cpp` on the target GPU class for throughput.

The bpp9000 kernel uses one 1024-thread block per nonce. Tick state is double-buffered
(no per-tick neuron copy), neighbor indices are cached in registers for the whole replay,
and the 27 KiB LUT stays in global/L1. The parent walk still replays 1000 mutation steps,
so the kernel preserves the reference accept/rollback and sliding-frame semantics exactly.

Measured on one RTX 3090 with the epoch-243 fixture, 16 nonces, after GPU-idle
stabilization:

| Variant | Seconds | Nonces/s | Speedup |
|---|---:|---:|---:|
| original 256-thread / copy-buffer | 23.09 | 0.693 | 1.00x |
| double buffer, 1024 threads | 11.47 | 1.395 | 2.01x |
| + register neighbor cache | 10.82 | 1.479 | 2.13x |
| + packed LUT rows in registers | 10.11 | 1.582 | 2.28x |
| 512 threads + register neighbor cache | 12.47 | 1.284 | 1.85x |

The first fixture nonce matches the CPU path exactly: `5645/0`. A standalone batch
benchmark is in `bench/cuda_batch_bench.cpp`; it compares the first GPU result to the CPU
context and reports batch throughput. Run it with a single visible device:

```sh
CUDA_VISIBLE_DEVICES=0 LD_LIBRARY_PATH=<build> ./glyph-scorer-bench 256
```

The kernel does not implement the CPU mutation-parallel speculation lanes; on a 3090 the
memory wavefront is already saturated, so the measured gains come from removing the
per-tick copy/barrier and shared-neighbor reads rather than from adding ALU speculation.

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
