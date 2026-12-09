#pragma once

#include <cstddef>
#include <cstdint>

namespace glyph::scorer {

// Keccak-p[1600, 12] on a 25-lane little-endian state, as used by TurboSHAKE128
// and KangarooTwelve. The state bytes are the canonical little-endian encoding
// of the lanes.
void keccak_p1600_12(std::uint64_t state[25]) noexcept;

// One-shot KangarooTwelve with an empty customization string. Matches
// qubic/core src/kangaroo_twelve.h exactly (single-chunk and tree paths).
void kangaroo_twelve(const std::uint8_t* input, std::size_t input_len,
                     std::uint8_t* output, std::size_t output_len) noexcept;

inline void kangaroo_twelve_32(const std::uint8_t* input, std::size_t input_len,
                               std::uint8_t output[32]) noexcept {
    kangaroo_twelve(input, input_len, output, 32);
}

// TurboSHAKE128 with an explicit domain-separation byte. Exposed for tests.
void turbo_shake128(const std::uint8_t* input, std::size_t input_len,
                    std::uint8_t domain, std::uint8_t* output,
                    std::size_t output_len) noexcept;

}  // namespace glyph::scorer
