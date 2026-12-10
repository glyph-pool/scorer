// Host-side CUDA batch preparation. Kept out of the .cu translation unit so
// the CUDA compiler never sees the C++20 scorer headers.

#include "core_cuda.hpp"

#include <cuda_runtime.h>

#include <algorithm>
#include <cstring>
#include <thread>
#include <vector>

#include "glyph/scorer/keccak.hpp"
#include "glyph/scorer/random_pool.hpp"

#if defined(GLYPH_SCORER_ENABLE_CUDA)

namespace glyph::scorer::cuda {

bool available() {
    int count = 0;
    return cudaGetDeviceCount(&count) == cudaSuccess && count > 0;
}

bool score_batch(const std::uint8_t* parent_ann, const std::uint8_t* targets,
                 std::size_t targets_len, std::uint32_t shift_limit,
                 std::uint32_t parent_shift, const std::uint8_t* public_key,
                 const std::uint8_t* nonces, std::size_t nonce_count,
                 const std::uint8_t* anchor_tick_digest, const RandomPool& pool,
                 std::uint32_t control, std::uint32_t output,
                 std::uint32_t* errors, std::uint32_t* shifts) {
    if (nonce_count == 0) return true;
    if (targets_len != static_cast<std::size_t>(kWindowWidth) + shift_limit) return false;
    constexpr std::size_t kSeedsPerNonce =
        static_cast<std::size_t>(kNumberOfMutations) * kMaxChangesPerStep;
    std::vector<std::uint64_t> host_seeds(nonce_count * kSeedsPerNonce, 0);
    for (std::size_t i = 0; i < nonce_count; ++i) {
        const std::uint8_t* nonce = nonces + i * 32;
        // Match the CPU/reference derivation exactly: the first three nonce
        // bytes are the algorithm/mode/K header and are excluded from the
        // mutation-seed hash. The anchor is appended only when present.
        std::uint8_t combined[96] = {};
        std::memcpy(combined, public_key, 32);
        std::memcpy(combined + 32, nonce, 32);
        combined[32] = 0;
        combined[33] = 0;
        combined[34] = 0;
        std::size_t combined_size = 64;
        if (anchor_tick_digest != nullptr) {
            std::memcpy(combined + 64, anchor_tick_digest, 32);
            combined_size = 96;
        }
        std::uint8_t hash[32];
        kangaroo_twelve_32(combined, combined_size, hash);
        random2(hash, pool,
                reinterpret_cast<std::uint8_t*>(&host_seeds[i * kSeedsPerNonce]),
                kSeedsPerNonce * sizeof(std::uint64_t));
    }
    int devices = 0;
    if (cudaGetDeviceCount(&devices) != cudaSuccess || devices <= 0) return false;
    if (devices == 1) {
        return launch(parent_ann, targets, targets_len, shift_limit, parent_shift,
                      host_seeds.data(), nonces, nonce_count, control, output, errors,
                      shifts, 0);
    }
    const std::size_t per_device = (nonce_count + static_cast<std::size_t>(devices) - 1) /
                                   static_cast<std::size_t>(devices);
    std::vector<std::thread> workers;
    std::vector<std::uint8_t> results(static_cast<std::size_t>(devices), 1);
    for (int device = 0; device < devices; ++device) {
        const std::size_t begin = static_cast<std::size_t>(device) * per_device;
        if (begin >= nonce_count) break;
        const std::size_t count = std::min(per_device, nonce_count - begin);
        workers.emplace_back([&, device, begin, count] {
            results[static_cast<std::size_t>(device)] = launch(
                parent_ann, targets, targets_len, shift_limit, parent_shift,
                host_seeds.data() + begin * kSeedsPerNonce, nonces + begin * 32, count,
                control, output, errors + begin, shifts + begin, device);
        });
    }
    for (auto& worker : workers) worker.join();
    for (std::uint8_t result : results) {
        if (!result) return false;
    }
    return true;
}

}  // namespace glyph::scorer::cuda

#endif  // GLYPH_SCORER_ENABLE_CUDA
