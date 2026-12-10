#include "core_bridge.hpp"

#include <cstdlib>
#include <cstring>

#if defined(__x86_64__) && defined(__GNUC__) && __GNUC__ < 11
#include <cpuid.h>
#endif

namespace glyph::scorer::core_bridge {

#if defined(__x86_64__) || defined(_M_X64)
namespace avx2 {
Result score(const std::uint8_t* pool, std::uint32_t control_index,
             std::uint32_t output_index, const std::uint8_t* parent_ann,
             const std::uint8_t* targets, std::uint32_t targets_len,
             std::uint32_t shift_limit, std::uint32_t parent_shift,
             const std::uint8_t* public_key, const std::uint8_t* nonce,
             const std::uint8_t* anchor_tick_digest, const Deadline& deadline) noexcept;
Result score_legacy(const std::uint8_t* pool, std::uint32_t control_index,
                    std::uint32_t output_index, const std::uint8_t* parent_ann,
                    const std::uint8_t* targets, std::uint32_t targets_len,
                    std::uint32_t shift_limit, std::uint32_t parent_shift,
                    const std::uint8_t* public_key, const std::uint8_t* nonce,
                    const std::uint8_t* anchor_tick_digest,
                    const Deadline& deadline) noexcept;
}  // namespace avx2

namespace avx512 {
Result score(const std::uint8_t* pool, std::uint32_t control_index,
             std::uint32_t output_index, const std::uint8_t* parent_ann,
             const std::uint8_t* targets, std::uint32_t targets_len,
             std::uint32_t shift_limit, std::uint32_t parent_shift,
             const std::uint8_t* public_key, const std::uint8_t* nonce,
             const std::uint8_t* anchor_tick_digest, const Deadline& deadline) noexcept;
}  // namespace avx512
#endif

namespace {

// Diagnostic override for CI and benchmarks. Production dispatch is automatic;
// this lets one binary be validated on every compiled path.
int forced_backend() noexcept {
    static const int forced = [] {
        const char* value = std::getenv("GLYPH_SCORER_FORCE_BACKEND");
        if (value == nullptr) return 0;
        if (std::strcmp(value, "scalar") == 0) return 1;
        if (std::strcmp(value, "avx2") == 0) return 2;
        if (std::strcmp(value, "avx512") == 0) return 3;
        return 0;
    }();
    return forced;
}

}  // namespace

#if defined(__x86_64__) || defined(_M_X64)
namespace {

bool cpu_has_lzcnt() noexcept {
#if defined(__GNUC__) && __GNUC__ >= 11
    return __builtin_cpu_supports("lzcnt");
#elif defined(__x86_64__)
    unsigned int eax = 0;
    unsigned int ebx = 0;
    unsigned int ecx = 0;
    unsigned int edx = 0;
    if (__get_cpuid_max(0x80000000u, nullptr) < 0x80000001u) return false;
    __cpuid(0x80000001u, eax, ebx, ecx, edx);
    return (ecx & (1u << 5)) != 0;  // LZCNT is the ABM bit.
#else
    return false;
#endif
}

bool cpu_has_avx2() noexcept {
    static const bool available = [] {
        __builtin_cpu_init();
        return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("bmi") &&
               __builtin_cpu_supports("bmi2") && cpu_has_lzcnt();
    }();
    return available;
}

bool cpu_has_avx512() noexcept {
    static const bool available = [] {
        __builtin_cpu_init();
        return __builtin_cpu_supports("avx512f") &&
               __builtin_cpu_supports("avx512cd") &&
               __builtin_cpu_supports("avx512bw") &&
               __builtin_cpu_supports("avx512vl") &&
               __builtin_cpu_supports("avx512dq") &&
               __builtin_cpu_supports("avx512vbmi") &&
               __builtin_cpu_supports("gfni") && __builtin_cpu_supports("bmi") &&
               __builtin_cpu_supports("bmi2") && cpu_has_lzcnt();
    }();
    return available;
}

}  // namespace
#endif

Backend best_backend() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    const int forced = forced_backend();
    if (forced == 1) return Backend::Unavailable;
    if (forced == 2) return cpu_has_avx2() ? Backend::Avx2 : Backend::Unavailable;
    if (forced == 3) return cpu_has_avx512() ? Backend::Avx512 : Backend::Unavailable;
    if (cpu_has_avx512()) return Backend::Avx512;
    if (cpu_has_avx2()) return Backend::Avx2;
#else
    (void)forced_backend();
#endif
    return Backend::Unavailable;
}

const char* backend_name(Backend backend) noexcept {
    switch (backend) {
        case Backend::Avx512: return "avx512";
        case Backend::Avx2: return "avx2";
        case Backend::Unavailable: return "scalar";
    }
    return "scalar";
}

Result score(const std::uint8_t* pool, std::uint32_t control_index,
             std::uint32_t output_index, const std::uint8_t* parent_ann,
             const std::uint8_t* targets, std::uint32_t targets_len,
             std::uint32_t shift_limit, std::uint32_t parent_shift,
             const std::uint8_t* public_key, const std::uint8_t* nonce,
             const std::uint8_t* anchor_tick_digest, const Deadline& deadline) noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    switch (best_backend()) {
        case Backend::Avx512:
            return avx512::score(pool, control_index, output_index, parent_ann, targets,
                                 targets_len, shift_limit, parent_shift, public_key,
                                 nonce, anchor_tick_digest, deadline);
        case Backend::Avx2:
            return avx2::score(pool, control_index, output_index, parent_ann, targets,
                               targets_len, shift_limit, parent_shift, public_key,
                               nonce, anchor_tick_digest, deadline);
        case Backend::Unavailable:
            break;
    }
#else
    (void)deadline;
    (void)pool;
    (void)control_index;
    (void)output_index;
    (void)parent_ann;
    (void)targets;
    (void)targets_len;
    (void)shift_limit;
    (void)parent_shift;
    (void)public_key;
    (void)nonce;
    (void)anchor_tick_digest;
#endif
    return Result{};
}

Result score_legacy_avx2(const std::uint8_t* pool, std::uint32_t control_index,
                          std::uint32_t output_index, const std::uint8_t* parent_ann,
                          const std::uint8_t* targets, std::uint32_t targets_len,
                          std::uint32_t shift_limit, std::uint32_t parent_shift,
                          const std::uint8_t* public_key, const std::uint8_t* nonce,
                          const std::uint8_t* anchor_tick_digest,
                          const Deadline& deadline) noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    if (!cpu_has_avx2()) return Result{};
    return avx2::score_legacy(pool, control_index, output_index, parent_ann, targets,
                              targets_len, shift_limit, parent_shift, public_key, nonce,
                              anchor_tick_digest, deadline);
#else
    (void)pool; (void)control_index; (void)output_index; (void)parent_ann;
    (void)targets; (void)targets_len; (void)shift_limit; (void)parent_shift;
    (void)public_key; (void)nonce; (void)anchor_tick_digest; (void)deadline;
    return Result{};
#endif
}

bool backend_available(Backend backend) noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    switch (backend) {
        case Backend::Avx512: return cpu_has_avx512();
        case Backend::Avx2: return cpu_has_avx2();
        case Backend::Unavailable: return false;
    }
#endif
    (void)backend;
    return false;
}

Result score_with_backend(Backend backend, const std::uint8_t* pool,
                          std::uint32_t control_index, std::uint32_t output_index,
                          const std::uint8_t* parent_ann,
                          const std::uint8_t* targets, std::uint32_t targets_len,
                          std::uint32_t shift_limit, std::uint32_t parent_shift,
                          const std::uint8_t* public_key, const std::uint8_t* nonce,
                          const std::uint8_t* anchor_tick_digest,
                          const Deadline& deadline) noexcept {
#if defined(__x86_64__) || defined(_M_X64)
    switch (backend) {
        case Backend::Avx512:
            if (!cpu_has_avx512()) return Result{};
            return avx512::score(pool, control_index, output_index, parent_ann, targets,
                                 targets_len, shift_limit, parent_shift, public_key,
                                 nonce, anchor_tick_digest, deadline);
        case Backend::Avx2:
            if (!cpu_has_avx2()) return Result{};
            return avx2::score(pool, control_index, output_index, parent_ann, targets,
                               targets_len, shift_limit, parent_shift, public_key,
                               nonce, anchor_tick_digest, deadline);
        case Backend::Unavailable:
            return Result{};
    }
#else
    (void)backend;
    (void)pool;
    (void)control_index;
    (void)output_index;
    (void)parent_ann;
    (void)targets;
    (void)targets_len;
    (void)shift_limit;
    (void)parent_shift;
    (void)public_key;
    (void)nonce;
    (void)anchor_tick_digest;
    (void)deadline;
#endif
    return Result{};
}

}  // namespace glyph::scorer::core_bridge
