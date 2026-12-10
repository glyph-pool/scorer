#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "core/core_bridge.hpp"
#include "glyph/scorer/backend.hpp"
#include "glyph/scorer/context.hpp"
#include "glyph/scorer/detail/bpp9000.hpp"
#include "glyph/scorer/scorer.hpp"
#include "provider_fixture.hpp"

namespace {

std::vector<std::uint8_t> provider_targets() {
    std::vector<std::uint8_t> out;
    for (char c : glyph::scorer::fixtures::kProviderTargets) {
        out.push_back(static_cast<std::uint8_t>(c == '1' ? 1 : 0));
    }
    return out;
}

std::string cpu_model() {
#if defined(__linux__)
    FILE* file = std::fopen("/proc/cpuinfo", "r");
    if (file == nullptr) return "unknown";
    char line[512];
    std::string model = "unknown";
    while (std::fgets(line, sizeof(line), file) != nullptr) {
        if (std::strncmp(line, "model name", 10) == 0) {
            const char* colon = std::strchr(line, ':');
            if (colon != nullptr) {
                model = colon + 1;
                while (!model.empty() && (model.front() == ' ' || model.front() == '\t')) {
                    model.erase(model.begin());
                }
                while (!model.empty() &&
                       (model.back() == '\n' || model.back() == '\r')) {
                    model.pop_back();
                }
                break;
            }
        }
    }
    std::fclose(file);
    return model;
#else
    return "unknown";
#endif
}

}  // namespace

int main(int argc, char** argv) {
    int walks = 3;
    bool high_shift = false;
    bool include_legacy = false;
    int shift_limit = 168;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--walks") == 0 && i + 1 < argc) {
            walks = std::atoi(argv[++i]);
            if (walks < 1) walks = 1;
        } else if (std::strcmp(argv[i], "--high-shift") == 0) {
            high_shift = true;
        } else if (std::strcmp(argv[i], "--legacy") == 0) {
            include_legacy = true;
        } else if (std::strcmp(argv[i], "--shift") == 0 && i + 1 < argc) {
            shift_limit = std::atoi(argv[++i]);
            if (shift_limit < 0) shift_limit = 0;
            if (shift_limit > 168) shift_limit = 168;
        }
    }

    if (high_shift) {
        const auto context = glyph::scorer::Context::create(
            glyph::scorer::fixtures::kProviderSpectrumDigest.data());
        const auto root = glyph::scorer::derive_root_ann(
            *context, glyph::scorer::fixtures::kProviderPublicKey);
        glyph::scorer::detail::ProductionBasicAnn basic;
        basic.neighbor = root.neighbor;
        basic.initial = root.initial;
        basic.lut = root.lut;
        glyph::scorer::detail::ProductionEngine collector;
        collector.configure(&context->pool(), context->control_index(),
                            context->output_index());
        collector.expand(basic);
        const std::size_t target_count =
            static_cast<std::size_t>(8760 + shift_limit);
        const auto outputs = collector.collect_outputs_for_test(target_count);
        if (outputs.size() != target_count) {
            std::fprintf(stderr, "could not collect %zu outputs\n", target_count);
            return 1;
        }
        std::vector<std::uint8_t> targets(outputs.begin(), outputs.end());
        std::array<std::uint8_t, glyph::scorer::kAnnBytes> ann_bytes{};
        glyph::scorer::encode_ann(root, ann_bytes);
        std::array<std::uint8_t, 32> nonce{};
        nonce[0] = 1;
        nonce[1] = 0x21;

        auto run = [&](auto&& fn) {
            const auto start = std::chrono::steady_clock::now();
            glyph::scorer::core_bridge::Result last;
            for (int i = 0; i < walks; ++i) last = fn();
            const auto end = std::chrono::steady_clock::now();
            const double seconds =
                std::chrono::duration<double>(end - start).count();
            return std::pair{last, seconds / static_cast<double>(walks)};
        };

        std::printf("cpu: %s\n", cpu_model().c_str());
        std::printf("scenario: high-shift shift_limit=%d targets=%zu\n", shift_limit,
                    targets.size());
        bool failed = false;
        if (glyph::scorer::core_bridge::backend_available(
                glyph::scorer::core_bridge::Backend::Avx2)) {
            const auto [r, per_walk] = run([&] {
                return glyph::scorer::core_bridge::score_with_backend(
                    glyph::scorer::core_bridge::Backend::Avx2,
                    context->pool().bytes(), context->control_index(),
                    context->output_index(), ann_bytes.data(), targets.data(),
                    static_cast<std::uint32_t>(targets.size()), static_cast<std::uint32_t>(shift_limit), 0,
                    glyph::scorer::fixtures::kProviderPublicKey.data(), nonce.data(),
                    glyph::scorer::fixtures::kProviderAnchorDigest.data(),
                    glyph::scorer::Deadline::none());
            });
            std::printf("avx2_rolling: ok=%d score=%u shift=%u parent=%u/%u "
                        "per_walk=%.3f walks_per_s=%.3f\n",
                        static_cast<int>(r.ok), r.error, r.shift, r.parent_error, r.parent_shift,
                        per_walk, 1.0 / per_walk);
            if (!r.ok) failed = true;
            if (include_legacy) {
                // The legacy path replays the network once per frame per
                // mutation, so its cost grows with shift_limit; a shift of 168
                // would take most of an hour. Refuse it instead of hanging.
                if (shift_limit > 8) {
                    std::printf("avx2_legacy:  skipped (--legacy needs --shift <= 8; "
                                "legacy cost grows with shift_limit)\n");
                } else {
                    const auto [l, legacy_walk] = run([&] {
                        return glyph::scorer::core_bridge::score_legacy_avx2(
                            context->pool().bytes(), context->control_index(),
                            context->output_index(), ann_bytes.data(), targets.data(),
                            static_cast<std::uint32_t>(targets.size()), static_cast<std::uint32_t>(shift_limit), 0,
                            glyph::scorer::fixtures::kProviderPublicKey.data(),
                            nonce.data(),
                            glyph::scorer::fixtures::kProviderAnchorDigest.data(),
                            glyph::scorer::Deadline::none());
                    });
                    std::printf("avx2_legacy:  ok=%d score=%u shift=%u parent=%u/%u "
                                "per_walk=%.3f walks_per_s=%.3f speedup=%.2fx\n",
                                static_cast<int>(l.ok), l.error, l.shift, l.parent_error,
                                l.parent_shift, legacy_walk, 1.0 / legacy_walk,
                                legacy_walk / per_walk);
                    if (!l.ok) failed = true;
                }
            }
        }
        if (glyph::scorer::core_bridge::backend_available(
                glyph::scorer::core_bridge::Backend::Avx512)) {
            const auto [r, per_walk] = run([&] {
                return glyph::scorer::core_bridge::score_with_backend(
                    glyph::scorer::core_bridge::Backend::Avx512,
                    context->pool().bytes(), context->control_index(),
                    context->output_index(), ann_bytes.data(), targets.data(),
                    static_cast<std::uint32_t>(targets.size()), static_cast<std::uint32_t>(shift_limit), 0,
                    glyph::scorer::fixtures::kProviderPublicKey.data(), nonce.data(),
                    glyph::scorer::fixtures::kProviderAnchorDigest.data(),
                    glyph::scorer::Deadline::none());
            });
            std::printf("avx512:       ok=%d score=%u shift=%u parent=%u/%u "
                        "per_walk=%.3f walks_per_s=%.3f\n",
                        static_cast<int>(r.ok), r.error, r.shift, r.parent_error, r.parent_shift,
                        per_walk, 1.0 / per_walk);
            if (!r.ok) failed = true;
        }
        return failed ? 1 : 0;
    }

    const auto targets = provider_targets();
    const auto started = std::chrono::steady_clock::now();
    const auto context = glyph::scorer::Context::create(
        glyph::scorer::fixtures::kProviderSpectrumDigest.data());
    const auto pool_done = std::chrono::steady_clock::now();
    const auto root = glyph::scorer::derive_root_ann(
        *context, glyph::scorer::fixtures::kProviderPublicKey);
    const auto root_done = std::chrono::steady_clock::now();

    glyph::scorer::TaskDescriptor task;
    task.task_id = "epoch-243";
    task.mining_seed = glyph::scorer::fixtures::kProviderSpectrumDigest;
    task.anchor_tick_digest = glyph::scorer::fixtures::kProviderAnchorDigest;
    task.epoch = 243;
    task.shift_limit = 6;
    task.max_mutations = 255;
    task.targets = targets;

    glyph::scorer::ScoreRequest request;
    request.task = task;
    request.parent = root;
    request.public_key = glyph::scorer::fixtures::kProviderPublicKey;
    request.nonce = {};
    request.nonce[0] = 1;
    request.nonce[1] = 0x21;
    request.nonce[2] = 0;
    request.anchor_tick_digest = glyph::scorer::fixtures::kProviderAnchorDigest;
    request.expected_task_hash = glyph::scorer::fixtures::kProviderTaskHash;
    request.parent_shift = 0;

    // Warmup (also verifies the fixture before timing).
    const auto warm = glyph::scorer::score_ant(*context, request);
    if (warm.status != glyph::scorer::ScoreStatus::Scored) {
        std::fprintf(stderr, "warmup failed: %s\n", warm.message.c_str());
        return 1;
    }
    const auto measure_start = std::chrono::steady_clock::now();
    glyph::scorer::ScoreResult last = warm;
    for (int i = 0; i < walks; ++i) {
        last = glyph::scorer::score_ant(*context, request);
        if (last.status != glyph::scorer::ScoreStatus::Scored) {
            std::fprintf(stderr, "walk failed: %s\n", last.message.c_str());
            return 1;
        }
    }
    const auto measure_end = std::chrono::steady_clock::now();

    const double pool_seconds =
        std::chrono::duration<double>(pool_done - started).count();
    const double root_seconds =
        std::chrono::duration<double>(root_done - pool_done).count();
    const double total_seconds =
        std::chrono::duration<double>(measure_end - measure_start).count();
    const double per_walk = total_seconds / static_cast<double>(walks);

    std::printf("cpu: %s\n", cpu_model().c_str());
    std::printf("backend: %s (mask 0x%x)\n",
                glyph::scorer::backend_name(glyph::scorer::active_backend()),
                glyph::scorer::available_backend_mask());
    std::printf("fixture: score=%u shift=%u ranking_key=%u\n", last.score, last.shift,
                last.ranking_key);
    std::printf("pool_derive_seconds: %.3f\n", pool_seconds);
    std::printf("root_derive_seconds: %.3f\n", root_seconds);
    std::printf("walks: %d total_seconds: %.3f per_walk_seconds: %.3f "
                "walks_per_second_per_core: %.2f\n",
                walks, total_seconds, per_walk, 1.0 / per_walk);

    if (include_legacy && glyph::scorer::core_bridge::backend_available(
                              glyph::scorer::core_bridge::Backend::Avx2)) {
        std::array<std::uint8_t, glyph::scorer::kAnnBytes> ann_bytes{};
        glyph::scorer::encode_ann(root, ann_bytes);
        const auto legacy_start = std::chrono::steady_clock::now();
        glyph::scorer::core_bridge::Result legacy_last;
        for (int i = 0; i < walks; ++i) {
            legacy_last = glyph::scorer::core_bridge::score_legacy_avx2(
                context->pool().bytes(), context->control_index(),
                context->output_index(), ann_bytes.data(), targets.data(),
                static_cast<std::uint32_t>(targets.size()), task.shift_limit, 0,
                glyph::scorer::fixtures::kProviderPublicKey.data(), request.nonce.data(),
                glyph::scorer::fixtures::kProviderAnchorDigest.data(),
                glyph::scorer::Deadline::none());
        }
        const auto legacy_end = std::chrono::steady_clock::now();
        const double legacy_per_walk =
            std::chrono::duration<double>(legacy_end - legacy_start).count() /
            static_cast<double>(walks);
        std::printf("avx2_legacy: ok=%d score=%u shift=%u parent=%u/%u "
                    "per_walk=%.3f walks_per_s=%.3f speedup=%.2fx\n",
                    static_cast<int>(legacy_last.ok), legacy_last.error, legacy_last.shift,
                    legacy_last.parent_error, legacy_last.parent_shift,
                    legacy_per_walk, 1.0 / legacy_per_walk,
                    legacy_per_walk / per_walk);
        if (!legacy_last.ok) {
            std::fprintf(stderr, "legacy frame-by-frame baseline failed\n");
            return 1;
        }
    }
    return 0;
}
