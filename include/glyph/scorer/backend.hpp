#pragma once

#include <cstdint>

namespace glyph::scorer {

// The ISA path selected once per process for the deterministic walk. The
// library always contains scalar, AVX2, and AVX-512 kernels; this reports the
// one runtime dispatch chose.
enum class Backend {
    Scalar = 0,
    Avx2,
    Avx512,
};

[[nodiscard]] Backend active_backend() noexcept;
[[nodiscard]] const char* backend_name(Backend backend) noexcept;

// Bit 0: scalar, bit 1: AVX2, bit 2: AVX-512. This reports compiled/available
// paths, not necessarily the selected one.
inline constexpr std::uint32_t kBackendScalar = 1U << 0;
inline constexpr std::uint32_t kBackendAvx2 = 1U << 1;
inline constexpr std::uint32_t kBackendAvx512 = 1U << 2;
[[nodiscard]] std::uint32_t available_backend_mask() noexcept;

}  // namespace glyph::scorer
