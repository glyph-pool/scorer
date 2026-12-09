#pragma once

// AVX2 neuron-parallel tick. The scalar tick remains the reference; this path
// must be bit-identical and is only called after a runtime CPUID check.
//
// Layout: slot0/1/2 are the three neighbour indices per neuron (structure of
// arrays), lut32 holds each LUT trit in a 32-bit cell so a gather can read it.
// `prev` must have at least four readable bytes past the population.

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>

#include <cstdint>

namespace glyph::scorer::detail {

inline bool avx2_available() noexcept {
    static const bool available = [] {
        __builtin_cpu_init();
        return __builtin_cpu_supports("avx2");
    }();
    return available;
}

__attribute__((target("avx2"))) inline void tick_avx2(
    const std::uint8_t* prev, std::uint8_t* out, const std::uint32_t* slot0,
    const std::uint32_t* slot1, const std::uint32_t* slot2,
    const std::uint32_t* lut32, std::uint32_t population) noexcept {
    const __m256i byte_mask = _mm256_set1_epi32(0xFF);
    const __m256i three = _mm256_set1_epi32(3);
    const __m256i nine = _mm256_set1_epi32(9);
    const __m256i lut_size = _mm256_set1_epi32(27);
    const __m256i lanes = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7);
    const __m256i pick = _mm256_setr_epi8(
        0, 4, 8, 12, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
        0, 4, 8, 12, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);

    for (std::uint32_t n = 0; n < population; n += 8) {
        const __m256i i0 =
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(slot0 + n));
        const __m256i i1 =
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(slot1 + n));
        const __m256i i2 =
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(slot2 + n));

        const __m256i t0 = _mm256_and_si256(
            _mm256_i32gather_epi32(reinterpret_cast<const int*>(prev), i0, 1),
            byte_mask);
        const __m256i t1 = _mm256_and_si256(
            _mm256_i32gather_epi32(reinterpret_cast<const int*>(prev), i1, 1),
            byte_mask);
        const __m256i t2 = _mm256_and_si256(
            _mm256_i32gather_epi32(reinterpret_cast<const int*>(prev), i2, 1),
            byte_mask);

        const __m256i index = _mm256_add_epi32(
            t0, _mm256_add_epi32(_mm256_mullo_epi32(t1, three),
                                 _mm256_mullo_epi32(t2, nine)));
        const __m256i base = _mm256_mullo_epi32(
            _mm256_add_epi32(_mm256_set1_epi32(static_cast<int>(n)), lanes),
            lut_size);
        const __m256i lut_index = _mm256_add_epi32(base, index);
        const __m256i value = _mm256_i32gather_epi32(
            reinterpret_cast<const int*>(lut32), lut_index, 4);

        const __m256i packed = _mm256_shuffle_epi8(value, pick);
        const __m128i low = _mm256_castsi256_si128(packed);
        const __m128i high = _mm256_extracti128_si256(packed, 1);
        const __m128i merged = _mm_or_si128(low, _mm_slli_si128(high, 4));
        _mm_storel_epi64(reinterpret_cast<__m128i*>(out + n), merged);
    }
}

}  // namespace glyph::scorer::detail

#else

#include <cstdint>

namespace glyph::scorer::detail {
inline bool avx2_available() noexcept { return false; }
}  // namespace glyph::scorer::detail

#endif
