#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace glyph::scorer {

// SHA-256, used only for the canonical task-descriptor hash.
using Sha256Digest = std::array<std::uint8_t, 32>;

[[nodiscard]] Sha256Digest sha256(std::span<const std::uint8_t> data) noexcept;

}  // namespace glyph::scorer
