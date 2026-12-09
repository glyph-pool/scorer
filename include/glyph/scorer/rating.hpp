#pragma once

#include <cstdint>

namespace glyph::scorer {

// Mirrors qubic/core src/mining/rating.h. A rating is valid only when error is
// not the sentinel; the sentinel never crosses the wire.
struct Rating {
    static constexpr std::uint32_t kInvalidError = 0xFFFFFFFFU;

    std::uint32_t error = kInvalidError;  // wrong outputs in the graded frame
    std::uint32_t shift = 0;              // rolling-frame position reached

    [[nodiscard]] constexpr bool valid() const noexcept { return error != kInvalidError; }

    // Higher shift wins; equal shift is settled by fewer errors.
    [[nodiscard]] constexpr bool better_than(const Rating& other) const noexcept {
        return shift != other.shift ? shift > other.shift : error < other.error;
    }

    [[nodiscard]] constexpr bool error_worse_or_equal(const Rating& other) const noexcept {
        return error >= other.error;
    }

    [[nodiscard]] constexpr bool not_worse_than(const Rating& other) const noexcept {
        return !other.better_than(*this);
    }

    [[nodiscard]] constexpr std::uint32_t ranking_key() const noexcept {
        return ((0xFFFFU - (shift & 0xFFFFU)) << 16) | (error & 0xFFFFU);
    }

    [[nodiscard]] static constexpr Rating worst() noexcept {
        return Rating{kInvalidError, 0};
    }
};

static_assert(sizeof(Rating) == 2 * sizeof(std::uint32_t), "Rating must stay padding-free");

}  // namespace glyph::scorer
