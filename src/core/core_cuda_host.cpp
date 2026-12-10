// Host-side CUDA batch preparation. Kept out of the .cu translation unit so
// the CUDA compiler never sees the C++20 scorer headers.

#include "core_cuda.hpp"

#include <cuda_runtime.h>

#include <cstring>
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
        std::uint8_t combined[96] = {};
        std::memcpy(combined, public_key, 32);
        std::memcpy(combined + 32, nonce, 32);
        if (anchor_tick_digest != nullptr) {
            std::memcpy(combined + 64, anchor_tick_digest, 32);
        }
        std::uint8_t hash[32];
        kangaroo_twelve_32(combined, 96, hash);
        random2(hash, pool,
                reinterpret_cast<std::uint8_t*>(&host_seeds[i * kSeedsPerNonce]),
                kSeedsPerNonce * sizeof(std::uint64_t));
    }
    return launch(parent_ann, targets, targets_len, shift_limit, parent_shift,
                  host_seeds.data(), nonces, nonce_count, control, output, errors,
                  shifts);
}

}  // namespace glyph::scorer::cuda

#endif  // GLYPH_SCORER_ENABLE_CUDA
