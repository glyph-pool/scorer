// CUDA bpp9000 scorer.
//
// One block scores one nonce. The 1024-neuron network, the rolling window and
// the one-step undo log live in shared memory; the block's threads split the
// 1024 neuron updates for every tick. Only thread 0 performs mutations,
// accepts/rolls back a step and grades the frame, so the walk order is exactly
// the scalar reference order.

#include <cuda_runtime.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>

#include "glyph/scorer/constants.hpp"
#include "core_cuda.hpp"
#include "core_cuda_cache.hpp"

#if defined(GLYPH_SCORER_ENABLE_CUDA)

namespace glyph::scorer::cuda {

namespace {

constexpr int N_POP = static_cast<int>(::glyph::scorer::kPopulation);
constexpr int kNeighbors = 3;
constexpr int N_LINKS = N_POP * kNeighbors;
constexpr int kLutSize = 27;
constexpr int N_WINDOW = static_cast<int>(::glyph::scorer::kWindowWidth);
constexpr int N_MAX_TICKS = static_cast<int>(::glyph::scorer::kMaxNumberOfTicks);
constexpr int N_MUTATIONS = static_cast<int>(::glyph::scorer::kNumberOfMutations);
constexpr int N_MAX_CHANGES = static_cast<int>(::glyph::scorer::kMaxChangesPerStep);
constexpr int N_ADVANCE = static_cast<int>(::glyph::scorer::kAdvanceThreshold);
constexpr uint32_t kInvalidError = 0xFFFFFFFFu;

struct Rating {
    uint32_t error;
    uint32_t shift;
};

__device__ __forceinline__ bool valid(Rating r) { return r.error != kInvalidError; }

__device__ __forceinline__ bool better(Rating a, Rating b) {
    if (a.shift != b.shift) return a.shift > b.shift;
    return a.error < b.error;
}

__device__ __forceinline__ bool not_worse(Rating a, Rating b) { return !better(b, a); }

__device__ __forceinline__ bool error_worse_or_equal(Rating a, Rating b) {
    return a.error >= b.error;
}

__device__ __forceinline__ uint64_t nonce_changes(const uint8_t* nonce) {
    return static_cast<uint64_t>(nonce[1] & 0x0Fu);
}

__device__ __forceinline__ uint32_t nonce_budget(const uint8_t* nonce) {
    return static_cast<uint32_t>(nonce[2]);
}

// Shared state for one nonce. The 27 KiB LUT is invariant across nonces and
// stays in global/L2 memory; this leaves ~18 KiB per block.
struct Shared {
    uint16_t neighbor[N_LINKS];
    uint8_t initial[N_POP];
    // Double-buffered neuron outputs: one buffer is read while the other is
    // written, removing the per-tick copy and one block barrier.
    uint8_t buf[2][N_POP];
    uint8_t ring[N_WINDOW];
    uint16_t undo_slot[N_MAX_CHANGES];
    uint16_t undo_prev[N_MAX_CHANGES];
    uint32_t shift;
    uint32_t error;
    uint32_t abort;
    uint32_t done;
};
static_assert(sizeof(Shared) <= 48 * 1024, "one nonce state must fit the default shared-memory limit");

__device__ __forceinline__ void tick(Shared& s, const uint64_t lut[4], int& phase,
                                     const uint16_t cached[4][kNeighbors], int tid,
                                     int threads) {
    const int next = phase ^ 1;
    int slot = 0;
    for (int n = tid; n < N_POP; n += threads, ++slot) {
        const uint32_t t0 = s.buf[phase][cached[slot][0]];
        const uint32_t t1 = s.buf[phase][cached[slot][1]];
        const uint32_t t2 = s.buf[phase][cached[slot][2]];
        const uint32_t code = t0 + 3 * t1 + 9 * t2;
        s.buf[next][n] = static_cast<uint8_t>((lut[slot] >> (code * 2)) & 0x3);
    }
    __syncthreads();
    phase = next;
}

// One replay from tick 0, sliding the graded frame while it is mastered.
// Mirrors Bpp9000Engine::advance_impl exactly.
__device__ Rating advance(Shared& s, const uint8_t* lut, const uint8_t* targets,
                          uint32_t control, uint32_t output, uint32_t shift_limit,
                          int tid, int threads) {
    const uint32_t frame0 = s.shift;
    int phase = 0;
    uint16_t cached[4][kNeighbors];
    uint64_t lut_values[4] = {};
    for (int n = tid, slot = 0; n < N_POP; n += threads, ++slot) {
        const int base = n * kNeighbors;
        cached[slot][0] = s.neighbor[base + 0];
        cached[slot][1] = s.neighbor[base + 1];
        cached[slot][2] = s.neighbor[base + 2];
        for (int i = 0; i < kLutSize; ++i) {
            lut_values[slot] |= static_cast<uint64_t>(lut[n * kLutSize + i]) << (i * 2);
        }
        s.buf[0][n] = s.initial[n];
    }
    __syncthreads();
    uint64_t ticks = 0;
    uint64_t emit_count = 0;
    uint32_t window_sum = 0;
    if (tid == 0) s.done = 0;
    __syncthreads();

    for (;;) {
        if (++ticks >= static_cast<uint64_t>(N_MAX_TICKS)) {
            if (tid == 0) {
                s.abort = 1;
                s.error = kInvalidError;
                s.done = 1;
            }
            __syncthreads();
            return Rating{s.error, s.shift};
        }
        tick(s, lut_values, phase, cached, tid, threads);

        if (tid == 0) {
            if (s.buf[phase][control] != 2) {
                const uint64_t abs_index = emit_count++;
                if (abs_index >= frame0) {
                    const uint64_t rel = abs_index - frame0;
                    const int slot = static_cast<int>(rel % N_WINDOW);
                    if (rel >= static_cast<uint64_t>(N_WINDOW)) {
                        window_sum -= s.ring[slot];
                    }
                    const uint8_t wrong =
                        (s.buf[phase][output] != targets[abs_index]) ? uint8_t{1} : uint8_t{0};
                    s.ring[slot] = wrong;
                    window_sum += wrong;
                    if (rel + 1 >= static_cast<uint64_t>(N_WINDOW)) {
                        const uint64_t frame = frame0 + (rel + 1 - N_WINDOW);
                        s.shift = static_cast<uint32_t>(frame);
                        if (!(window_sum <= static_cast<uint32_t>(N_ADVANCE) &&
                              frame < shift_limit)) {
                            s.error = window_sum;
                            s.done = 1;
                        } else {
                            s.shift = static_cast<uint32_t>(frame + 1);
                        }
                    }
                }
            }
        }
        __syncthreads();
        if (s.done) {
            return Rating{s.error, s.shift};
        }
    }
}

__device__ void apply_wiring(Shared& s, uint64_t seed, int index) {
    const uint64_t flat_slot = seed % static_cast<uint64_t>(N_LINKS);
    uint32_t target = static_cast<uint32_t>((seed / static_cast<uint64_t>(N_LINKS)) %
                                            static_cast<uint64_t>(N_POP));
    const uint32_t previous = s.neighbor[flat_slot];
    while (target == previous) {
        target = (target + 1) % static_cast<uint32_t>(N_POP);
    }
    s.undo_slot[index] = static_cast<uint16_t>(flat_slot);
    s.undo_prev[index] = static_cast<uint16_t>(previous);
    s.neighbor[flat_slot] = static_cast<uint16_t>(target);
}

__device__ void rollback(Shared& s, int count) {
    for (int i = count - 1; i >= 0; --i) {
        s.neighbor[s.undo_slot[i]] = s.undo_prev[i];
    }
}

__global__ __launch_bounds__(1024, 2) void score_kernel(const uint8_t* __restrict__ parent_ann,
                             const uint8_t* __restrict__ parent_lut,
                             const uint8_t* __restrict__ targets,
                             const uint64_t* __restrict__ seeds,
                             const uint8_t* __restrict__ nonces,
                             uint32_t nonce_count, uint32_t control, uint32_t output,
                             uint32_t shift_limit, uint32_t parent_shift,
                             uint32_t* __restrict__ errors,
                             uint32_t* __restrict__ shifts) {
    __shared__ Shared s;
    const int tid = threadIdx.x;
    const int threads = blockDim.x;
    const uint32_t nonce_index = blockIdx.x;
    if (nonce_index >= nonce_count) return;

    if (tid == 0) {
        s.shift = parent_shift;
        s.error = 0;
        s.abort = 0;
        s.done = 0;
    }
    for (int i = tid; i < N_LINKS; i += threads) {
        s.neighbor[i] = reinterpret_cast<const uint16_t*>(parent_ann)[i];
    }
    const uint8_t* parent_initial = parent_ann + N_LINKS * 2;
    for (int i = tid; i < N_POP; i += threads) s.initial[i] = parent_initial[i];
    __syncthreads();

    const uint8_t* nonce = nonces + static_cast<size_t>(nonce_index) * 32;
    const uint64_t* mine = seeds + static_cast<size_t>(nonce_index) * N_MUTATIONS * N_MAX_CHANGES;
    const uint32_t L = static_cast<uint32_t>(nonce_changes(nonce));
    const uint32_t K = nonce_budget(nonce);

    Rating cur = advance(s, parent_lut, targets, control, output, shift_limit, tid, threads);
    Rating best = cur;
    if (tid == 0) {
        s.error = cur.error;
        s.shift = cur.shift;
    }
    __syncthreads();

    for (int step = 0; step < N_MUTATIONS; ++step) {
        if (tid == 0) {
            for (uint32_t i = 0; i < L; ++i) {
                apply_wiring(s, mine[step * N_MAX_CHANGES + i], static_cast<int>(i));
            }
            s.shift = static_cast<uint32_t>(cur.shift);
            s.abort = 0;
        }
        __syncthreads();

        const Rating r =
            advance(s, parent_lut, targets, control, output, shift_limit, tid, threads);

        if (tid == 0) {
            const bool accepted = s.abort == 0 && valid(r) &&
                                  (step < static_cast<int>(K) ? error_worse_or_equal(r, cur)
                                                              : not_worse(r, cur));
            if (accepted) {
                cur = r;
            } else {
                rollback(s, static_cast<int>(L));
                s.shift = cur.shift;
            }
            if (step >= static_cast<int>(K) && valid(cur) && not_worse(cur, best)) {
                best = cur;
            }
        }
        __syncthreads();
    }

    if (tid == 0) {
        errors[nonce_index] = best.error;
        shifts[nonce_index] = best.shift;
    }
}

__global__ void parent_kernel(const uint8_t* __restrict__ parent_ann,
                             const uint8_t* __restrict__ parent_lut,
                             const uint8_t* __restrict__ targets,
                             uint32_t control, uint32_t output,
                             uint32_t shift_limit, uint32_t parent_shift,
                             uint32_t* __restrict__ errors,
                             uint32_t* __restrict__ shifts) {
    __shared__ Shared s;
    const int tid = threadIdx.x;
    const int threads = blockDim.x;
    if (tid == 0) {
        s.shift = parent_shift;
        s.error = 0;
        s.abort = 0;
        s.done = 0;
    }
    for (int i = tid; i < N_LINKS; i += threads) {
        s.neighbor[i] = reinterpret_cast<const uint16_t*>(parent_ann)[i];
    }
    const uint8_t* parent_initial = parent_ann + N_LINKS * 2;
    for (int i = tid; i < N_POP; i += threads) s.initial[i] = parent_initial[i];
    __syncthreads();
    const Rating rating =
        advance(s, parent_lut, targets, control, output, shift_limit, tid, threads);
    if (tid == 0) {
        errors[0] = rating.error;
        shifts[0] = rating.shift;
    }
}

}  // namespace

namespace {

// ---------------------------------------------------------------------------
// Process-wide device cache and streams
// ---------------------------------------------------------------------------

std::atomic<std::uint32_t> g_forced_alloc_failures{0};

struct CudaCacheHooks {
    void* allocate(int device, std::size_t bytes) {
        if (g_forced_alloc_failures.load(std::memory_order_relaxed) > 0) {
            g_forced_alloc_failures.fetch_sub(1, std::memory_order_relaxed);
            return nullptr;
        }
        int previous = 0;
        const bool have_previous = cudaGetDevice(&previous) == cudaSuccess;
        if (cudaSetDevice(device) != cudaSuccess) return nullptr;
        void* pointer = nullptr;
        const cudaError_t status = cudaMalloc(&pointer, bytes);
        if (have_previous) (void)cudaSetDevice(previous);
        return status == cudaSuccess ? pointer : nullptr;
    }

    void free(int device, void* pointer) {
        if (pointer == nullptr) return;
        int previous = 0;
        const bool have_previous = cudaGetDevice(&previous) == cudaSuccess;
        if (cudaSetDevice(device) == cudaSuccess) (void)cudaFree(pointer);
        if (have_previous) (void)cudaSetDevice(previous);
    }
};

using BlockCache = detail::CachedBlocks<CudaCacheHooks>;

BlockCache& block_cache() {
    static BlockCache cache{CudaCacheHooks{}};
    return cache;
}

std::mutex g_cache_config_mutex;
bool g_cache_configured = false;

void ensure_cache_configured() {
    const std::lock_guard<std::mutex> lock(g_cache_config_mutex);
    if (!g_cache_configured) {
        block_cache().set_limit(cache_budget_bytes());
        g_cache_configured = true;
    }
}

struct DeviceRuntime {
    cudaStream_t stream = nullptr;
    bool poisoned = false;
};

std::mutex g_runtime_mutex;
std::map<int, DeviceRuntime> g_runtime;
std::atomic<std::uint64_t> g_fatal_count{0};

// Faults that destroy the CUDA context. A call that observes one fails without
// re-scoring; the context is rebuilt only when the next worker invocation
// starts. Everything else (allocation pressure, launch configuration) is
// recoverable by clearing the cache and, when no kernel was launched, falling
// back to the allocate-per-call path once.
bool is_sticky_error(cudaError_t error) noexcept {
    switch (error) {
        case cudaErrorIllegalAddress:
        case cudaErrorInvalidAddressSpace:
        case cudaErrorInvalidPc:
        case cudaErrorLaunchFailure:
        case cudaErrorMisalignedAddress:
        case cudaErrorHardwareStackError:
        case cudaErrorIllegalInstruction:
            return true;
        default:
            return false;
    }
}

void record_fatal(int device, cudaError_t error) {
    g_fatal_count.fetch_add(1, std::memory_order_relaxed);
    std::fprintf(stderr,
                 "[glyph-scorer] fatal: scorer.cuda_fatal device=%d code=%d error=%s\n",
                 device, static_cast<int>(error), cudaGetErrorString(error));
    std::fflush(stderr);
}

void poison_device(int device, cudaError_t error) {
    {
        const std::lock_guard<std::mutex> lock(g_runtime_mutex);
        DeviceRuntime& runtime = g_runtime[device];
        runtime.poisoned = true;
        runtime.stream = nullptr;
    }
    block_cache().clear_device(device);
    block_cache().bump_generation(device);
    record_fatal(device, error);
}

void handle_cuda_error(int device, cudaError_t error) {
    if (is_sticky_error(error)) poison_device(device, error);
}

// Establish the per-device non-blocking stream. A device poisoned by a sticky
// fault is reset here, on the next worker start; the failed batch is not
// retried, only later work sees the fresh context.
bool ensure_stream(int device, cudaError_t& error) {
    const std::lock_guard<std::mutex> lock(g_runtime_mutex);
    DeviceRuntime& runtime = g_runtime[device];
    if (runtime.poisoned) {
        (void)cudaSetDevice(device);
        block_cache().clear_device(device);
        block_cache().bump_generation(device);
        (void)cudaDeviceReset();
        runtime.stream = nullptr;
        runtime.poisoned = false;
    }
    if (runtime.stream == nullptr) {
        error = cudaStreamCreateWithFlags(&runtime.stream, cudaStreamNonBlocking);
        if (error != cudaSuccess) {
            runtime.stream = nullptr;
            return false;
        }
    }
    error = cudaSuccess;
    return true;
}

cudaStream_t device_stream(int device) {
    const std::lock_guard<std::mutex> lock(g_runtime_mutex);
    const auto it = g_runtime.find(device);
    return it == g_runtime.end() ? nullptr : it->second.stream;
}

struct Leases {
    BlockCache::Lease parent;
    BlockCache::Lease targets;
    BlockCache::Lease seeds;
    BlockCache::Lease nonces;
    BlockCache::Lease errors;
    BlockCache::Lease shifts;
};

bool acquire_leases(BlockCache& cache, int device, std::uint64_t generation,
                    std::size_t ann_bytes, std::size_t targets_bytes,
                    std::size_t seeds_bytes, std::size_t nonces_bytes,
                    std::size_t output_bytes, Leases& leases) {
    leases = Leases{};
    leases.parent = cache.acquire(device, ann_bytes, generation);
    if (!leases.parent) return false;
    leases.targets = cache.acquire(device, targets_bytes, generation);
    if (!leases.targets) return false;
    if (seeds_bytes != 0) {
        leases.seeds = cache.acquire(device, seeds_bytes, generation);
        if (!leases.seeds) return false;
    }
    if (nonces_bytes != 0) {
        leases.nonces = cache.acquire(device, nonces_bytes, generation);
        if (!leases.nonces) return false;
    }
    leases.errors = cache.acquire(device, output_bytes, generation);
    if (!leases.errors) return false;
    leases.shifts = cache.acquire(device, output_bytes, generation);
    return static_cast<bool>(leases.shifts);
}

void release_leases(BlockCache& cache, Leases& leases, bool retain) {
    cache.release(leases.parent, retain);
    cache.release(leases.targets, retain);
    cache.release(leases.seeds, retain);
    cache.release(leases.nonces, retain);
    cache.release(leases.errors, retain);
    cache.release(leases.shifts, retain);
    leases = Leases{};
}

bool launch_cached(const std::uint8_t* parent_ann, const std::uint8_t* targets,
                   std::size_t targets_len, std::uint32_t shift_limit,
                   std::uint32_t parent_shift, const std::uint64_t* seeds,
                   const std::uint8_t* nonces, std::size_t nonce_count,
                   std::uint32_t control, std::uint32_t output,
                   std::uint32_t* errors, std::uint32_t* shifts, int device);

bool parent_rating_uncached(const std::uint8_t* parent_ann, const std::uint8_t* targets,
                            std::size_t targets_len, std::uint32_t shift_limit,
                            std::uint32_t parent_shift, std::uint32_t control,
                            std::uint32_t output, std::uint32_t* errors,
                            std::uint32_t* shifts, int device) {
    if (targets_len != static_cast<std::size_t>(kWindowWidth) + shift_limit) return false;
    if (cudaSetDevice(device) != cudaSuccess) return false;
    (void)cudaGetLastError();
    const size_t ann_bytes = static_cast<size_t>(N_LINKS) * 2 + N_POP + N_POP * kLutSize;
    uint8_t* d_parent = nullptr;
    uint8_t* d_targets = nullptr;
    uint32_t* d_errors = nullptr;
    uint32_t* d_shifts = nullptr;
    bool ok = cudaMalloc(&d_parent, ann_bytes) == cudaSuccess &&
              cudaMalloc(&d_targets, targets_len) == cudaSuccess &&
              cudaMalloc(&d_errors, sizeof(uint32_t)) == cudaSuccess &&
              cudaMalloc(&d_shifts, sizeof(uint32_t)) == cudaSuccess;
    if (ok) {
        ok = cudaMemcpy(d_parent, parent_ann, ann_bytes, cudaMemcpyHostToDevice) == cudaSuccess &&
             cudaMemcpy(d_targets, targets, targets_len, cudaMemcpyHostToDevice) == cudaSuccess;
    }
    cudaError_t failure = cudaSuccess;
    if (ok) {
        parent_kernel<<<1, 256>>>(d_parent, d_parent + N_LINKS * 2 + N_POP, d_targets,
                                  control, output, shift_limit, parent_shift, d_errors,
                                  d_shifts);
        failure = cudaGetLastError();
        if (failure == cudaSuccess) failure = cudaDeviceSynchronize();
        ok = failure == cudaSuccess;
    }
    if (ok) {
        ok = cudaMemcpy(errors, d_errors, sizeof(uint32_t), cudaMemcpyDeviceToHost) == cudaSuccess &&
             cudaMemcpy(shifts, d_shifts, sizeof(uint32_t), cudaMemcpyDeviceToHost) == cudaSuccess;
    }
    cudaFree(d_parent);
    cudaFree(d_targets);
    cudaFree(d_errors);
    cudaFree(d_shifts);
    if (!ok) {
        if (failure == cudaSuccess) failure = cudaGetLastError();
        if (failure != cudaSuccess) handle_cuda_error(device, failure);
    }
    return ok;
}

}  // namespace

bool parent_rating(const std::uint8_t* parent_ann, const std::uint8_t* targets,
                   std::size_t targets_len, std::uint32_t shift_limit,
                   std::uint32_t parent_shift, std::uint32_t control,
                   std::uint32_t output, std::uint32_t* errors,
                   std::uint32_t* shifts, int device) {
    if (targets_len != static_cast<std::size_t>(kWindowWidth) + shift_limit) return false;
    ensure_cache_configured();
    cudaError_t status = cudaSetDevice(device);
    if (status != cudaSuccess) return false;
    if (!ensure_stream(device, status)) {
        if (is_sticky_error(status)) {
            poison_device(device, status);
            return false;
        }
        return parent_rating_uncached(parent_ann, targets, targets_len, shift_limit,
                                      parent_shift, control, output, errors, shifts,
                                      device);
    }
    const cudaStream_t stream = device_stream(device);
    if (stream == nullptr) return false;

    const std::size_t ann_bytes =
        static_cast<std::size_t>(N_LINKS) * 2 + N_POP + N_POP * kLutSize;
    BlockCache& cache = block_cache();
    const std::uint64_t generation = cache.generation(device);
    Leases leases;
    if (!acquire_leases(cache, device, generation, ann_bytes, targets_len, 0, 0,
                        sizeof(std::uint32_t), leases)) {
        release_leases(cache, leases, true);
        cache.clear();
        if (!acquire_leases(cache, device, generation, ann_bytes, targets_len, 0, 0,
                            sizeof(std::uint32_t), leases)) {
            release_leases(cache, leases, true);
            return parent_rating_uncached(parent_ann, targets, targets_len, shift_limit,
                                          parent_shift, control, output, errors, shifts,
                                          device);
        }
    }

    (void)cudaGetLastError();
    status = cudaMemcpyAsync(leases.parent.pointer, parent_ann, ann_bytes,
                             cudaMemcpyHostToDevice, stream);
    if (status == cudaSuccess) {
        status = cudaMemcpyAsync(leases.targets.pointer, targets, targets_len,
                                 cudaMemcpyHostToDevice, stream);
    }
    if (status == cudaSuccess) {
        auto* d_errors = static_cast<std::uint32_t*>(leases.errors.pointer);
        auto* d_shifts = static_cast<std::uint32_t*>(leases.shifts.pointer);
        parent_kernel<<<1, 256, 0, stream>>>(
            static_cast<const std::uint8_t*>(leases.parent.pointer),
            static_cast<const std::uint8_t*>(leases.parent.pointer) + N_LINKS * 2 + N_POP,
            static_cast<const std::uint8_t*>(leases.targets.pointer), control, output,
            shift_limit, parent_shift, d_errors, d_shifts);
        status = cudaGetLastError();
    }
    if (status == cudaSuccess) {
        status = cudaMemcpyAsync(errors, leases.errors.pointer, sizeof(std::uint32_t),
                                 cudaMemcpyDeviceToHost, stream);
    }
    if (status == cudaSuccess) {
        status = cudaMemcpyAsync(shifts, leases.shifts.pointer, sizeof(std::uint32_t),
                                 cudaMemcpyDeviceToHost, stream);
    }
    // Always drain the stream: a failed copy or launch may still have host
    // buffers referenced by queued work, and callers reuse them on return.
    const cudaError_t sync_status = cudaStreamSynchronize(stream);
    if (status == cudaSuccess ||
        (sync_status != cudaSuccess && is_sticky_error(sync_status))) {
        status = sync_status;
    }

    if (status != cudaSuccess) handle_cuda_error(device, status);
    release_leases(cache, leases, true);
    return status == cudaSuccess;
}

bool launch(const std::uint8_t* parent_ann, const std::uint8_t* targets,
            std::size_t targets_len, std::uint32_t shift_limit,
            std::uint32_t parent_shift, const std::uint64_t* seeds,
            const std::uint8_t* nonces, std::size_t nonce_count,
            std::uint32_t control, std::uint32_t output, std::uint32_t* errors,
            std::uint32_t* shifts, int device) {
    return launch_cached(parent_ann, targets, targets_len, shift_limit, parent_shift,
                         seeds, nonces, nonce_count, control, output, errors, shifts,
                         device);
}

bool launch_uncached(const std::uint8_t* parent_ann, const std::uint8_t* targets,
                     std::size_t targets_len, std::uint32_t shift_limit,
                     std::uint32_t parent_shift, const std::uint64_t* seeds,
                     const std::uint8_t* nonces, std::size_t nonce_count,
                     std::uint32_t control, std::uint32_t output,
                     std::uint32_t* errors, std::uint32_t* shifts, int device) {
    if (nonce_count == 0) return true;
    if (cudaSetDevice(device) != cudaSuccess) return false;
    (void)cudaGetLastError();
    const size_t ann_bytes = static_cast<size_t>(N_LINKS) * 2 + N_POP + N_POP * kLutSize;
    const size_t seed_bytes = nonce_count * N_MUTATIONS * N_MAX_CHANGES * sizeof(std::uint64_t);
    const size_t nonce_bytes = nonce_count * 32;
    uint8_t* d_parent = nullptr;
    uint8_t* d_targets = nullptr;
    uint64_t* d_seeds = nullptr;
    uint8_t* d_nonces = nullptr;
    uint32_t* d_errors = nullptr;
    uint32_t* d_shifts = nullptr;
    bool ok = cudaMalloc(&d_parent, ann_bytes) == cudaSuccess &&
              cudaMalloc(&d_targets, targets_len) == cudaSuccess &&
              cudaMalloc(&d_seeds, seed_bytes) == cudaSuccess &&
              cudaMalloc(&d_nonces, nonce_bytes) == cudaSuccess &&
              cudaMalloc(&d_errors, nonce_count * sizeof(uint32_t)) == cudaSuccess &&
              cudaMalloc(&d_shifts, nonce_count * sizeof(uint32_t)) == cudaSuccess;
    if (ok) {
        ok = cudaMemcpy(d_parent, parent_ann, ann_bytes, cudaMemcpyHostToDevice) == cudaSuccess &&
             cudaMemcpy(d_targets, targets, targets_len, cudaMemcpyHostToDevice) == cudaSuccess &&
             cudaMemcpy(d_seeds, seeds, seed_bytes, cudaMemcpyHostToDevice) == cudaSuccess &&
             cudaMemcpy(d_nonces, nonces, nonce_bytes, cudaMemcpyHostToDevice) == cudaSuccess;
    }
    cudaError_t failure = cudaSuccess;
    if (ok) {
        // The 27 KiB LUT stays in global/L1; shared state is ~18 KiB. One
        // block uses all 1024 neuron lanes so every tick needs no per-thread
        // neuron loop; two blocks remain resident per SM (2048 threads).
        score_kernel<<<static_cast<unsigned>(nonce_count), 1024>>>(
            d_parent, d_parent + N_LINKS * 2 + N_POP, d_targets, d_seeds, d_nonces,
            static_cast<uint32_t>(nonce_count), control, output, shift_limit,
            parent_shift, d_errors, d_shifts);
        failure = cudaGetLastError();
        if (failure == cudaSuccess) failure = cudaDeviceSynchronize();
        ok = failure == cudaSuccess;
    }
    if (ok) {
        ok = cudaMemcpy(errors, d_errors, nonce_count * sizeof(uint32_t), cudaMemcpyDeviceToHost) == cudaSuccess &&
             cudaMemcpy(shifts, d_shifts, nonce_count * sizeof(uint32_t), cudaMemcpyDeviceToHost) == cudaSuccess;
    }
    cudaFree(d_parent);
    cudaFree(d_targets);
    cudaFree(d_seeds);
    cudaFree(d_nonces);
    cudaFree(d_errors);
    cudaFree(d_shifts);
    if (!ok) {
        if (failure == cudaSuccess) failure = cudaGetLastError();
        if (failure != cudaSuccess) handle_cuda_error(device, failure);
    }
    return ok;
}

namespace {

bool launch_cached(const std::uint8_t* parent_ann, const std::uint8_t* targets,
                   std::size_t targets_len, std::uint32_t shift_limit,
                   std::uint32_t parent_shift, const std::uint64_t* seeds,
                   const std::uint8_t* nonces, std::size_t nonce_count,
                   std::uint32_t control, std::uint32_t output,
                   std::uint32_t* errors, std::uint32_t* shifts, int device) {
    if (nonce_count == 0) return true;
    ensure_cache_configured();
    cudaError_t status = cudaSetDevice(device);
    if (status != cudaSuccess) return false;
    if (!ensure_stream(device, status)) {
        if (is_sticky_error(status)) {
            poison_device(device, status);
            return false;
        }
        return launch_uncached(parent_ann, targets, targets_len, shift_limit,
                               parent_shift, seeds, nonces, nonce_count, control,
                               output, errors, shifts, device);
    }
    const cudaStream_t stream = device_stream(device);
    if (stream == nullptr) return false;

    const std::size_t ann_bytes =
        static_cast<std::size_t>(N_LINKS) * 2 + N_POP + N_POP * kLutSize;
    const std::size_t seed_bytes =
        nonce_count * static_cast<std::size_t>(N_MUTATIONS) * N_MAX_CHANGES *
        sizeof(std::uint64_t);
    const std::size_t nonce_bytes = nonce_count * 32;
    const std::size_t output_bytes = nonce_count * sizeof(std::uint32_t);

    BlockCache& cache = block_cache();
    const std::uint64_t generation = cache.generation(device);
    Leases leases;
    if (!acquire_leases(cache, device, generation, ann_bytes, targets_len, seed_bytes,
                        nonce_bytes, output_bytes, leases)) {
        // Recoverable allocation pressure: drop every retained block and retry
        // once. If it still cannot allocate, use the allocate-per-call path.
        release_leases(cache, leases, true);
        cache.clear();
        if (!acquire_leases(cache, device, generation, ann_bytes, targets_len,
                            seed_bytes, nonce_bytes, output_bytes, leases)) {
            release_leases(cache, leases, true);
            return launch_uncached(parent_ann, targets, targets_len, shift_limit,
                                   parent_shift, seeds, nonces, nonce_count, control,
                                   output, errors, shifts, device);
        }
    }

    (void)cudaGetLastError();
    status = cudaMemcpyAsync(leases.parent.pointer, parent_ann, ann_bytes,
                             cudaMemcpyHostToDevice, stream);
    if (status == cudaSuccess) {
        status = cudaMemcpyAsync(leases.targets.pointer, targets, targets_len,
                                 cudaMemcpyHostToDevice, stream);
    }
    if (status == cudaSuccess) {
        status = cudaMemcpyAsync(leases.seeds.pointer, seeds, seed_bytes,
                                 cudaMemcpyHostToDevice, stream);
    }
    if (status == cudaSuccess) {
        status = cudaMemcpyAsync(leases.nonces.pointer, nonces, nonce_bytes,
                                 cudaMemcpyHostToDevice, stream);
    }
    if (status == cudaSuccess) {
        score_kernel<<<static_cast<unsigned>(nonce_count), 1024, 0, stream>>>(
            static_cast<const std::uint8_t*>(leases.parent.pointer),
            static_cast<const std::uint8_t*>(leases.parent.pointer) + N_LINKS * 2 + N_POP,
            static_cast<const std::uint8_t*>(leases.targets.pointer),
            static_cast<const std::uint64_t*>(leases.seeds.pointer),
            static_cast<const std::uint8_t*>(leases.nonces.pointer),
            static_cast<std::uint32_t>(nonce_count), control, output, shift_limit,
            parent_shift, static_cast<std::uint32_t*>(leases.errors.pointer),
            static_cast<std::uint32_t*>(leases.shifts.pointer));
        status = cudaGetLastError();
    }
    // Tail masking: copy back only the requested nonce_count elements. Bucket
    // capacity beyond that is never read, so stale tail bytes cannot leak into
    // the result and a later smaller batch reuses the larger block safely.
    if (status == cudaSuccess) {
        status = cudaMemcpyAsync(errors, leases.errors.pointer, output_bytes,
                                 cudaMemcpyDeviceToHost, stream);
    }
    if (status == cudaSuccess) {
        status = cudaMemcpyAsync(shifts, leases.shifts.pointer, output_bytes,
                                 cudaMemcpyDeviceToHost, stream);
    }
    // Always drain the stream: a failed copy or launch may still have host
    // buffers referenced by queued work, and callers reuse them on return.
    const cudaError_t sync_status = cudaStreamSynchronize(stream);
    if (status == cudaSuccess ||
        (sync_status != cudaSuccess && is_sticky_error(sync_status))) {
        status = sync_status;
    }

    if (status != cudaSuccess) handle_cuda_error(device, status);
    release_leases(cache, leases, true);
    return status == cudaSuccess;
}

}  // namespace

void set_cache_limit(std::size_t bytes) {
    const std::lock_guard<std::mutex> lock(g_cache_config_mutex);
    block_cache().set_limit(bytes);
    g_cache_configured = true;
}

std::size_t cache_limit() { return block_cache().limit(); }

void set_cache_allocation_failures(std::uint32_t failures) {
    g_forced_alloc_failures.store(failures, std::memory_order_relaxed);
}

std::uint64_t fatal_count() { return g_fatal_count.load(std::memory_order_relaxed); }

}  // namespace glyph::scorer::cuda

#endif  // GLYPH_SCORER_ENABLE_CUDA
