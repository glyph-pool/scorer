#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "glyph/scorer/constants.hpp"

namespace glyph::scorer {

// Canonical, wire-format ANN. This is intentionally not the engine's internal
// compact representation. Layout:
//   [0, 6144)       neighbor[1024][3] as uint16 little-endian, row-major
//   [6144, 7168)    initialNeuronValues[1024], each 0..2
//   [7168, 34816)   lut[1024][27], each 0..2
struct Ann {
    std::array<std::uint16_t, kPopulation * kNeighborsPerNeuron> neighbor{};
    std::array<std::uint8_t, kPopulation> initial{};
    std::array<std::uint8_t, kPopulation * kLutSize> lut{};
};

static_assert(sizeof(Ann) == kAnnBytes, "Ann must be the canonical 34816-byte layout");

enum class AnnError {
    None = 0,
    WrongLength,
    NeighborOutOfRange,
    StartTritOutOfRange,
    LutTritOutOfRange,
};

[[nodiscard]] const char* ann_error_message(AnnError error) noexcept;

// Decodes the canonical layout. Rejects any length other than kAnnBytes and any
// range violation. Never reads past data.size().
[[nodiscard]] AnnError decode_ann(std::span<const std::uint8_t> data, Ann& out) noexcept;

// Validates an in-memory Ann (range checks only).
[[nodiscard]] AnnError validate_ann(const Ann& ann) noexcept;

// Encodes an Ann in the canonical little-endian layout. out must be kAnnBytes.
void encode_ann(const Ann& ann, std::span<std::uint8_t> out) noexcept;

}  // namespace glyph::scorer
