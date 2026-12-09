#include "glyph/scorer/random_pool.hpp"

#include <bit>
#include <cstring>
#include <new>

#include "glyph/scorer/keccak.hpp"

namespace glyph::scorer {
namespace {

static_assert(std::endian::native == std::endian::little,
              "the bpp9000 pool and random2 are defined on a little-endian host");

inline std::uint64_t load_u64(const std::uint8_t* p) noexcept {
    std::uint64_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline void store_u64(std::uint8_t* p, std::uint64_t v) noexcept {
    std::memcpy(p, &v, sizeof(v));
}

}  // namespace

RandomPool::RandomPool(const std::uint8_t seed[32]) {
    std::memcpy(seed_.data(), seed, seed_.size());
    bytes_.reset(new std::uint8_t[kBytes]);

    std::uint64_t state[25] = {};
    std::memcpy(state, seed, 32);
    constexpr std::size_t kBlocks = kBytes / 200;
    static_assert(kBytes % 200 == 0);
    for (std::size_t block = 0; block < kBlocks; ++block) {
        keccak_p1600_12(state);
        std::memcpy(bytes_.get() + block * 200, state, 200);
    }
}

std::shared_ptr<const RandomPool> RandomPool::derive(const std::uint8_t seed[32]) {
    return std::shared_ptr<const RandomPool>(new RandomPool(seed));
}

void random2(const std::uint8_t seed[32], const RandomPool& pool, std::uint8_t* out,
             std::size_t output_size) noexcept {
    // Core's random2 requires a multiple of 64. The root material, mutation
    // seed array, and control material all satisfy this.
    if (output_size % 64 != 0) return;

    std::uint32_t x[8];
    std::memcpy(x, seed, sizeof(x));
    const std::size_t segments = output_size / 64;
    const std::uint8_t* pool_bytes = pool.bytes();
    for (std::size_t j = 0; j < segments; ++j) {
        for (unsigned i = 0; i < 8; ++i) {
            const std::uint32_t base = (x[i] >> 3) >> 3;
            const unsigned m = x[i] & 63;
            const std::uint64_t u0 = load_u64(pool_bytes + static_cast<std::size_t>(base) * 8);
            const std::uint64_t u1 =
                load_u64(pool_bytes + (static_cast<std::size_t>(base) + 1) * 8);
            std::uint64_t value;
            if (m == 0) {
                value = u0;
            } else {
                value = (u0 >> m) | (u1 << (64 - m));
            }
            store_u64(out + j * 64 + i * 8, value);
            x[i] = x[i] * 1664525U + 1013904223U;
        }
    }
}

}  // namespace glyph::scorer
