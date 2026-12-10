#pragma once

#include <cstdint>

#include "glyph/scorer/deadline.hpp"

namespace glyph::scorer::core_bridge {

enum class Backend {
    Unavailable = 0,
    Avx2,
    Avx512,
};

struct Result {
    bool ok = false;
    bool deadline_hit = false;
    std::uint32_t error = 0;
    std::uint32_t shift = 0;
    // The parent network's rating on the child's task frames, before any
    // mutation (core getAntParentRating()). Valid when ok is true.
    std::uint32_t parent_error = 0xFFFFFFFFU;  // core Rating::INVALID_ERROR
    std::uint32_t parent_shift = 0;
};

// Selects the best available core kernel at process start. The scalar port is
// the fallback and is not part of this bridge.
[[nodiscard]] Backend best_backend() noexcept;
[[nodiscard]] const char* backend_name(Backend backend) noexcept;

// Scores a child from a canonical ANN. Returns ok=false when the core engine
// cannot produce a valid rating (for example, a tick-limit timeout).
[[nodiscard]] Result score(const std::uint8_t* pool, std::uint32_t control_index,
                           std::uint32_t output_index, const std::uint8_t* parent_ann,
                           const std::uint8_t* targets, std::uint32_t targets_len,
                           std::uint32_t shift_limit, std::uint32_t parent_shift,
                           const std::uint8_t* public_key, const std::uint8_t* nonce,
                           const std::uint8_t* anchor_tick_digest,
                           const Deadline& deadline) noexcept;

// Explicit-backend dispatch for differential tests and benchmarks. Only
// compiled/available backends are accepted; Unavailable returns Result{}.
[[nodiscard]] bool backend_available(Backend backend) noexcept;
// Legacy frame-by-frame AVX2 path, kept only as a differential oracle and
// benchmark baseline. Production dispatch through score() uses the rolling
// AVX2 advance; the AVX-512 path keeps the vendored rolling implementation.
[[nodiscard]] Result score_legacy_avx2(
    const std::uint8_t* pool, std::uint32_t control_index, std::uint32_t output_index,
    const std::uint8_t* parent_ann, const std::uint8_t* targets,
    std::uint32_t targets_len, std::uint32_t shift_limit, std::uint32_t parent_shift,
    const std::uint8_t* public_key, const std::uint8_t* nonce,
    const std::uint8_t* anchor_tick_digest, const Deadline& deadline) noexcept;

[[nodiscard]] Result score_with_backend(
    Backend backend, const std::uint8_t* pool, std::uint32_t control_index,
    std::uint32_t output_index, const std::uint8_t* parent_ann,
    const std::uint8_t* targets, std::uint32_t targets_len, std::uint32_t shift_limit,
    std::uint32_t parent_shift, const std::uint8_t* public_key,
    const std::uint8_t* nonce, const std::uint8_t* anchor_tick_digest,
    const Deadline& deadline) noexcept;

}  // namespace glyph::scorer::core_bridge
