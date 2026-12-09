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
    std::uint32_t mask = kBackendScalar;
    const core_bridge::Backend best = core_bridge::best_backend();
    if (best == core_bridge::Backend::Avx2 || best == core_bridge::Backend::Avx512) {
        mask |= kBackendAvx2;
    }
    if (best == core_bridge::Backend::Avx512) mask |= kBackendAvx512;
    return mask;
}

}  // namespace glyph::scorer
