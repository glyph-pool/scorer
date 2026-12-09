#include "glyph/scorer/nonce.hpp"

#include <cstddef>

namespace glyph::scorer {

const char* nonce_error_message(NonceError error) noexcept {
    switch (error) {
        case NonceError::None: return "ok";
        case NonceError::WrongLength: return "nonce must be 32 bytes";
        case NonceError::Algorithm: return "nonce[0] is not the bpp9000 algorithm id (1)";
        case NonceError::ChangesPerStep:
            return "nonce[1] low nibble must be L in 1..10";
        case NonceError::Mode: return "nonce[1] bits 4..5 must be 2 (wiring)";
        case NonceError::ReservedBits: return "nonce[1] bits 6..7 must be zero";
        case NonceError::StandaloneMutationBudget:
            return "standalone nonce[2] must be zero";
        case NonceError::MutationBudgetExceeded:
            return "nonce[2] exceeds the provider mutation budget";
    }
    return "invalid nonce";
}

NonceError validate_nonce(const std::uint8_t* nonce, std::size_t nonce_len,
                          NonceMode mode, std::uint32_t max_mutations,
                          NonceInfo* out) noexcept {
    if (nonce == nullptr || nonce_len != kNonceBytes) return NonceError::WrongLength;
    if (max_mutations > kProviderMaxMutations) {
        // The field is one byte, so a larger provider bound is a configuration
        // error rather than a canonicality rule.
        return NonceError::MutationBudgetExceeded;
    }
    if (nonce[0] != kAlgorithmBpp9000) return NonceError::Algorithm;

    const std::uint32_t changes = nonce[1] & 0x0F;
    if (changes < 1 || changes > kMaxChangesPerStep) return NonceError::ChangesPerStep;
    const std::uint32_t wire_mode = (nonce[1] >> 4) & 0x03;
    if (wire_mode != kModeWiring) return NonceError::Mode;
    if ((nonce[1] & 0xC0) != 0) return NonceError::ReservedBits;

    if (mode == NonceMode::Standalone) {
        if (nonce[2] != 0) return NonceError::StandaloneMutationBudget;
    } else {
        if (nonce[2] > max_mutations) return NonceError::MutationBudgetExceeded;
    }

    if (out != nullptr) {
        out->changes_per_step = changes;
        out->mode = wire_mode;
        out->mutation_budget = nonce[2];
    }
    return NonceError::None;
}

}  // namespace glyph::scorer
