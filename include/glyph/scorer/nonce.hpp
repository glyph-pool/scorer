#pragma once

#include <cstdint>

#include "glyph/scorer/constants.hpp"

namespace glyph::scorer {

enum class NonceMode {
    Standalone = 0,
    Ant = 1,
};

enum class NonceError {
    None = 0,
    WrongLength,
    Algorithm,
    ChangesPerStep,
    Mode,
    ReservedBits,
    StandaloneMutationBudget,
    MutationBudgetExceeded,
};

struct NonceInfo {
    std::uint32_t changes_per_step = 0;  // L, 1..10
    std::uint32_t mode = 0;              // always kModeWiring when valid
    std::uint32_t mutation_budget = 0;   // K, nonce[2]
};

[[nodiscard]] const char* nonce_error_message(NonceError error) noexcept;

// Canonical bpp9000 nonce predicate, mirroring core's
// isCanonicalStandaloneNonce / isCanonicalAntNonce:
//   nonce[0] == 1
//   nonce[1] low nibble L in 1..10
//   nonce[1] bits 4..5 == 2 (wiring)
//   nonce[1] bits 6..7 == 0
//   nonce[2] == 0 for standalone, <= max_mutations for ant
// max_mutations is the provider context bound (255 for the live provider); it
// must be <= 255 because the nonce field is one byte.
[[nodiscard]] NonceError validate_nonce(const std::uint8_t* nonce, std::size_t nonce_len,
                                        NonceMode mode, std::uint32_t max_mutations,
                                        NonceInfo* out = nullptr) noexcept;

}  // namespace glyph::scorer
