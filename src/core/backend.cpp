#include "glyph/scorer/backend.hpp"

#include "core_bridge.hpp"

namespace glyph::scorer {

Backend active_backend() noexcept {
    switch (core_bridge::best_backend()) {
        case core_bridge::Backend::Avx512: return Backend::Avx512;
        case core_bridge::Backend::Avx2: return Backend::Avx2;
        case core_bridge::Backend::Unavailable: break;
    }
    return Backend::Scalar;
}

const char* backend_name(Backend backend) noexcept {
    switch (backend) {
        case Backend::Avx512: return "avx512";
        case Backend::Avx2: return "avx2";
        case Backend::Scalar: return "scalar";
    }
    return "scalar";
}

std::uint32_t available_backend_mask() noexcept {
    // Hardware + compiled capability, independent of the diagnostic
    // GLYPH_SCORER_FORCE_BACKEND override: this is the feature report, not the
    // selection (active_backend() is the selection).
    std::uint32_t mask = kBackendScalar;
    if (core_bridge::backend_available(core_bridge::Backend::Avx2)) {
        mask |= kBackendAvx2;
    }
    if (core_bridge::backend_available(core_bridge::Backend::Avx512)) {
        mask |= kBackendAvx512;
    }
    return mask;
}

}  // namespace glyph::scorer
