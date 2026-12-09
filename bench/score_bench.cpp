#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "glyph/scorer/backend.hpp"
#include "glyph/scorer/context.hpp"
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
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--walks") == 0 && i + 1 < argc) {
            walks = std::atoi(argv[++i]);
            if (walks < 1) walks = 1;
        }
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
    return 0;
}
