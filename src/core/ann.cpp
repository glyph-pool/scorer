#include "glyph/scorer/ann.hpp"

#include <cstring>

namespace glyph::scorer {
namespace {

constexpr std::size_t kNeighborBytes = kPopulation * kNeighborsPerNeuron * 2;
constexpr std::size_t kStartOffset = kNeighborBytes;
constexpr std::size_t kLutOffset = kStartOffset + kPopulation;

inline std::uint16_t load_u16_le(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[0]) |
                                      (static_cast<std::uint16_t>(p[1]) << 8));
}

inline void store_u16_le(std::uint8_t* p, std::uint16_t v) noexcept {
    p[0] = static_cast<std::uint8_t>(v);
    p[1] = static_cast<std::uint8_t>(v >> 8);
}

}  // namespace

const char* ann_error_message(AnnError error) noexcept {
    switch (error) {
        case AnnError::None: return "ok";
        case AnnError::WrongLength: return "invalid ANN length";
        case AnnError::NeighborOutOfRange: return "ANN neighbor index out of range";
        case AnnError::StartTritOutOfRange: return "ANN start value is not a trit";
        case AnnError::LutTritOutOfRange: return "ANN LUT entry is not a trit";
    }
    return "invalid ANN";
}

AnnError decode_ann(std::span<const std::uint8_t> data, Ann& out) noexcept {
    if (data.size() != kAnnBytes) return AnnError::WrongLength;

    for (std::size_t i = 0; i < out.neighbor.size(); ++i) {
        const std::uint16_t v = load_u16_le(data.data() + i * 2);
        if (v >= kPopulation) return AnnError::NeighborOutOfRange;
        out.neighbor[i] = v;
    }
    std::memcpy(out.initial.data(), data.data() + kStartOffset, kPopulation);
    for (std::uint8_t v : out.initial) {
        if (v > 2) return AnnError::StartTritOutOfRange;
    }
    std::memcpy(out.lut.data(), data.data() + kLutOffset, kPopulation * kLutSize);
    for (std::uint8_t v : out.lut) {
        if (v > 2) return AnnError::LutTritOutOfRange;
    }
    return AnnError::None;
}

AnnError validate_ann(const Ann& ann) noexcept {
    for (std::uint16_t v : ann.neighbor) {
        if (v >= kPopulation) return AnnError::NeighborOutOfRange;
    }
    for (std::uint8_t v : ann.initial) {
        if (v > 2) return AnnError::StartTritOutOfRange;
    }
    for (std::uint8_t v : ann.lut) {
        if (v > 2) return AnnError::LutTritOutOfRange;
    }
    return AnnError::None;
}

void encode_ann(const Ann& ann, std::span<std::uint8_t> out) noexcept {
    if (out.size() != kAnnBytes) return;
    for (std::size_t i = 0; i < ann.neighbor.size(); ++i) {
        store_u16_le(out.data() + i * 2, ann.neighbor[i]);
    }
    std::memcpy(out.data() + kStartOffset, ann.initial.data(), kPopulation);
    std::memcpy(out.data() + kLutOffset, ann.lut.data(), kPopulation * kLutSize);
}

}  // namespace glyph::scorer
