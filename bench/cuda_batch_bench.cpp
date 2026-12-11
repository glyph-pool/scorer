#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#include "glyph/scorer/glyph_scorer.h"
#include "provider_fixture.hpp"

int main(int argc, char** argv) {
    const std::size_t count = argc > 1 ? std::stoul(argv[1]) : 256;
    std::vector<std::uint8_t> targets;
    targets.reserve(glyph::scorer::fixtures::kProviderTargets.size());
    for (char c : glyph::scorer::fixtures::kProviderTargets) targets.push_back(c == '1' ? 1 : 0);
    char error[256] = {};
    glyph_scorer_context* context = nullptr;
    if (glyph_scorer_context_create(glyph::scorer::fixtures::kProviderSpectrumDigest.data(), 32,
                                    &context, error, sizeof(error)) != 0) {
        std::fprintf(stderr, "context: %s\n", error);
        return 1;
    }
    std::array<std::uint8_t, GLYPH_SCORER_ANN_BYTES> root{};
    if (glyph_scorer_derive_root(context, glyph::scorer::fixtures::kProviderPublicKey.data(),
                                 root.data(), root.size(), error, sizeof(error)) != 0) {
        std::fprintf(stderr, "root: %s\n", error);
        return 1;
    }
    std::vector<std::uint8_t> nonces(count * 32);
    std::mt19937_64 rng(0x123456789abcdefULL);
    for (std::size_t i = 0; i < count; ++i) {
        auto* nonce = nonces.data() + i * 32;
        for (int b = 0; b < 32; ++b) nonce[b] = static_cast<std::uint8_t>(rng());
        nonce[0] = 1;
        nonce[1] = 0x21;  // L=1, wiring mode
        nonce[2] = 0;  // K=0
    }
    std::vector<std::uint32_t> errors(count), shifts(count);
    const auto start = std::chrono::steady_clock::now();
    const int32_t rc = glyph_scorer_score_batch(
        context, targets.data(), targets.size(), 6, root.data(), root.size(), 0,
        glyph::scorer::fixtures::kProviderPublicKey.data(), nonces.data(), count,
        glyph::scorer::fixtures::kProviderAnchorDigest.data(), errors.data(), shifts.data(),
        error, sizeof(error));
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    if (rc != 0) {
        std::fprintf(stderr, "batch: %s (%d)\n", error, rc);
        return 1;
    }
    std::size_t best = SIZE_MAX;
    for (std::size_t i = 0; i < count; ++i) best = std::min<std::size_t>(best, errors[i]);
    std::printf("count=%zu seconds=%.6f hashes_per_second=%.3f best_error=%u first=%u/%u\n",
                count, seconds, static_cast<double>(count) / seconds,
                static_cast<unsigned>(best), errors[0], shifts[0]);
    std::uint32_t cpu_error = 0, cpu_shift = 0, ranking = 0;
    const int32_t cpu_rc = glyph_score_context(
        context, targets.data(), targets.size(), 6, root.data(), root.size(), 0,
        glyph::scorer::fixtures::kProviderPublicKey.data(), nonces.data(),
        glyph::scorer::fixtures::kProviderAnchorDigest.data(), 4350, &cpu_error, &cpu_shift,
        &ranking, error, sizeof(error));
    std::printf("cpu_rc=%d cpu=%u/%u gpu=%u/%u\n", cpu_rc, cpu_error, cpu_shift,
                errors[0], shifts[0]);
    glyph_scorer_context_destroy(context);
    return 0;
}
