// Scorer benchmark. Two modes:
//   default    - production fixture through the public walk API, plus the
//                optional high-shift / legacy comparison paths.
//   --matrix   - scalar / AVX2 / AVX-512 / default-dispatch matrix on the
//                provider fixture. Every available path is checked against the
//                golden fixture and against default dispatch before it is
//                timed. --check adds relative performance floors (see
//                docs/PERFORMANCE.md); the floors are ratios measured in one
//                process, so they do not depend on the absolute speed of the
//                CI host.
//
// The matrix is Linux x86-64 only because it runs all compiled ISA paths in
// one process and reports host limits from /proc and /sys.

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "core/core_bridge.hpp"
#include "glyph/scorer/backend.hpp"
#include "glyph/scorer/context.hpp"
#include "glyph/scorer/detail/bpp9000.hpp"
#include "glyph/scorer/rating.hpp"
#include "glyph/scorer/scorer.hpp"
#include "glyph/scorer/sha256.hpp"
#include "provider_fixture.hpp"

#if defined(__linux__)
#include <sys/utsname.h>
#endif

namespace {

std::vector<std::uint8_t> provider_targets() {
    std::vector<std::uint8_t> out;
    for (char c : glyph::scorer::fixtures::kProviderTargets) {
        out.push_back(static_cast<std::uint8_t>(c == '1' ? 1 : 0));
    }
    return out;
}

[[maybe_unused]] std::string trim(std::string value) {
    while (!value.empty() && (value.back() == '\n' || value.back() == '\r' ||
                              value.back() == ' ' || value.back() == '\t')) {
        value.pop_back();
    }
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
        value.erase(value.begin());
    }
    return value;
}

#if defined(__linux__) && (defined(__x86_64__) || defined(_M_X64))
std::string read_first_line(const char* path) {
    FILE* file = std::fopen(path, "r");
    if (file == nullptr) return "unknown";
    char line[512];
    std::string value = "unknown";
    if (std::fgets(line, sizeof(line), file) != nullptr) value = trim(line);
    std::fclose(file);
    return value;
}

std::string proc_status_value(const char* key) {
    FILE* file = std::fopen("/proc/self/status", "r");
    if (file == nullptr) return "unknown";
    char line[512];
    const std::size_t key_len = std::strlen(key);
    std::string value = "unknown";
    while (std::fgets(line, sizeof(line), file) != nullptr) {
        if (std::strncmp(line, key, key_len) == 0 && line[key_len] == ':') {
            value = trim(line + key_len + 1);
            break;
        }
    }
    std::fclose(file);
    return value;
}
#endif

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
                model = trim(colon + 1);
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

#if defined(__linux__) && (defined(__x86_64__) || defined(_M_X64))
std::string cpu_flags() {
    FILE* file = std::fopen("/proc/cpuinfo", "r");
    if (file == nullptr) return {};
    char line[4096];
    std::string flags;
    while (std::fgets(line, sizeof(line), file) != nullptr) {
        if (std::strncmp(line, "flags", 5) == 0) {
            const char* colon = std::strchr(line, ':');
            if (colon != nullptr) {
                flags = trim(colon + 1);
                break;
            }
        }
    }
    std::fclose(file);
    return flags;
}

bool has_word(std::string_view haystack, std::string_view word) {
    std::size_t pos = 0;
    while ((pos = haystack.find(word, pos)) != std::string_view::npos) {
        const bool left_ok = pos == 0 || haystack[pos - 1] == ' ';
        const std::size_t end = pos + word.size();
        const bool right_ok =
            end == haystack.size() || haystack[end] == ' ';
        if (left_ok && right_ok) return true;
        pos = end;
    }
    return false;
}

std::string cpu_virt() {
    const std::string version = read_first_line("/proc/version");
    std::string lower = version;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (lower.find("microsoft") != std::string::npos ||
        lower.find("wsl") != std::string::npos) {
        return "wsl2";
    }
    const std::string flags = cpu_flags();
    if (has_word(flags, "hypervisor")) return "vm";
    return "bare-metal";
}
#endif

[[maybe_unused]] std::string compiler_id() {
#if defined(__clang__)
    return std::string("clang ") + __clang_version__;
#elif defined(__GNUC__)
    return std::string("gcc ") + __VERSION__;
#elif defined(_MSC_VER)
    return std::string("msvc ") + std::to_string(_MSC_VER);
#else
    return "unknown";
#endif
}

// ---------------------------------------------------------------------------
// Golden fixture.
//
// The provider fixture is a fixed read-only epoch-243 probe. These values are
// the contract every backend must reproduce; they are not performance data.
#if defined(__linux__) && (defined(__x86_64__) || defined(_M_X64))

constexpr std::uint32_t kGoldenParentError = 5884;

// Relative performance floors, not wall-clock limits. Each ratio is measured
// in this process on the same fixture, so an unknown CI host's absolute speed
// cancels; the floors sit far below the measured values (see
// docs/PERFORMANCE.md). They gate relative kernel/dispatch regressions.
constexpr double kMinAvx2SpeedupVsScalar = 1.25;
constexpr double kMinAvx512SpeedupVsAvx2 = 1.5;
constexpr double kMinAvx512SpeedupVsScalar = 2.0;
constexpr double kMaxDefaultOverFastest = 1.5;

enum class MatrixKind : std::size_t { Scalar = 0, Avx2 = 1, Avx512 = 2, Default = 3 };
constexpr std::size_t kMatrixKindCount = 4;

const char* matrix_kind_name(MatrixKind kind) {
    switch (kind) {
        case MatrixKind::Scalar: return "scalar";
        case MatrixKind::Avx2: return "avx2";
        case MatrixKind::Avx512: return "avx512";
        case MatrixKind::Default: return "default";
    }
    return "unknown";
}

struct Outcome {
    bool ok = false;
    bool deadline_hit = false;
    std::uint32_t score = 0;
    std::uint32_t shift = 0;
    std::uint32_t ranking_key = 0;
    std::uint32_t parent_error = glyph::scorer::Rating::kInvalidError;
    std::uint32_t parent_shift = 0;
    std::string error;
};

struct Stats {
    double min_s = 0.0;
    double median_s = 0.0;
    double max_s = 0.0;
};

struct MatrixCase {
    std::shared_ptr<const glyph::scorer::Context> context;
    glyph::scorer::Ann root;
    std::vector<std::uint8_t> targets;
    std::array<std::uint8_t, glyph::scorer::kAnnBytes> ann_bytes{};
    glyph::scorer::WalkRequest walk;
};

bool kind_available(MatrixKind kind) {
    const std::uint32_t mask = glyph::scorer::available_backend_mask();
    switch (kind) {
        case MatrixKind::Scalar:
            return (mask & glyph::scorer::kBackendScalar) != 0;
        case MatrixKind::Avx2:
            return (mask & glyph::scorer::kBackendAvx2) != 0;
        case MatrixKind::Avx512:
            return (mask & glyph::scorer::kBackendAvx512) != 0;
        case MatrixKind::Default:
            return true;
    }
    return false;
}

bool matches_golden(const Outcome& outcome) {
    return outcome.ok && !outcome.deadline_hit &&
           outcome.score == glyph::scorer::fixtures::kProviderScore &&
           outcome.shift == glyph::scorer::fixtures::kProviderShift &&
           outcome.ranking_key == glyph::scorer::fixtures::kProviderRankingKey &&
           outcome.parent_error == kGoldenParentError && outcome.parent_shift == 0;
}

bool same_rating(const Outcome& a, const Outcome& b) {
    return a.ok == b.ok && a.score == b.score && a.shift == b.shift &&
           a.ranking_key == b.ranking_key && a.parent_error == b.parent_error &&
           a.parent_shift == b.parent_shift;
}

std::string failure_text(const glyph::scorer::ScoreResult& result) {
    return std::string(glyph::scorer::score_status_name(result.status)) + ": " +
           result.message;
}

Outcome outcome_from(const glyph::scorer::ScoreResult& result) {
    Outcome out;
    out.ok = result.status == glyph::scorer::ScoreStatus::Scored;
    out.score = result.score;
    out.shift = result.shift;
    out.ranking_key = result.ranking_key;
    out.parent_error = result.parent_error;
    out.parent_shift = result.parent_shift;
    if (!out.ok) out.error = failure_text(result);
    return out;
}

Outcome outcome_from(const glyph::scorer::core_bridge::Result& result) {
    Outcome out;
    out.ok = result.ok;
    out.deadline_hit = result.deadline_hit;
    out.score = result.error;
    out.shift = result.shift;
    out.parent_error = result.parent_error;
    out.parent_shift = result.parent_shift;
    if (out.ok) {
        out.ranking_key = glyph::scorer::Rating{result.error, result.shift}.ranking_key();
    } else if (result.deadline_hit) {
        out.error = "deadline exceeded";
    } else {
        out.error = "core backend produced no rating";
    }
    return out;
}

Outcome run_once(const MatrixCase& fixture, MatrixKind kind) {
    if (kind == MatrixKind::Scalar || kind == MatrixKind::Default) {
        glyph::scorer::WalkRequest request = fixture.walk;
        request.backend = kind == MatrixKind::Scalar ? glyph::scorer::WalkBackend::Scalar
                                                     : glyph::scorer::WalkBackend::Auto;
        return outcome_from(glyph::scorer::score_walk(*fixture.context, request));
    }

    glyph::scorer::core_bridge::Backend backend =
        kind == MatrixKind::Avx2 ? glyph::scorer::core_bridge::Backend::Avx2
                                 : glyph::scorer::core_bridge::Backend::Avx512;
    const auto result = glyph::scorer::core_bridge::score_with_backend(
        backend, fixture.context->pool().bytes(), fixture.context->control_index(),
        fixture.context->output_index(), fixture.ann_bytes.data(), fixture.targets.data(),
        static_cast<std::uint32_t>(fixture.targets.size()), fixture.walk.shift_limit,
        fixture.walk.parent_shift, fixture.walk.public_key.data(),
        fixture.walk.nonce.data(), fixture.walk.anchor_tick_digest.data(),
        glyph::scorer::Deadline::none());
    return outcome_from(result);
}

Stats compute_stats(std::vector<double> samples) {
    Stats stats;
    if (samples.empty()) return stats;
    std::sort(samples.begin(), samples.end());
    stats.min_s = samples.front();
    stats.max_s = samples.back();
    stats.median_s = samples[samples.size() / 2];
    if (samples.size() % 2 == 0) {
        stats.median_s =
            (samples[samples.size() / 2 - 1] + samples[samples.size() / 2]) / 2.0;
    }
    return stats;
}

struct Measurement {
    bool ok = true;
    Stats stats;
};

// The caller runs one correctness evaluation before this, so the first sample
// is not a cold-start outlier.
Measurement measure(const MatrixCase& fixture, MatrixKind kind, int walks) {
    Measurement measurement;
    std::vector<double> samples;
    samples.reserve(static_cast<std::size_t>(walks));
    for (int i = 0; i < walks; ++i) {
        const auto start = std::chrono::steady_clock::now();
        const Outcome outcome = run_once(fixture, kind);
        const auto end = std::chrono::steady_clock::now();
        if (!matches_golden(outcome)) {
            measurement.ok = false;
            std::fprintf(stderr, "matrix: %s timed run diverged at sample %d: %s\n",
                         matrix_kind_name(kind), i + 1,
                         outcome.ok ? "wrong score/shift" : outcome.error.c_str());
            break;
        }
        samples.push_back(std::chrono::duration<double>(end - start).count());
    }
    measurement.stats = compute_stats(std::move(samples));
    return measurement;
}

bool selected_kind(glyph::scorer::Backend backend, MatrixKind& kind) {
    switch (backend) {
        case glyph::scorer::Backend::Scalar: kind = MatrixKind::Scalar; return true;
        case glyph::scorer::Backend::Avx2: kind = MatrixKind::Avx2; return true;
        case glyph::scorer::Backend::Avx512: kind = MatrixKind::Avx512; return true;
    }
    return false;
}

double ratio_or_skip(const std::optional<Stats>& slower,
                     const std::optional<Stats>& faster, bool& evaluated) {
    evaluated = slower.has_value() && faster.has_value() &&
                faster->min_s > 0.0;
    if (!evaluated) return 0.0;
    return slower->min_s / faster->min_s;
}

void print_ratio_check(const char* name, double value, bool evaluated, bool passed,
                       const char* op, double threshold) {
    if (!evaluated) {
        std::printf("matrix: threshold %s skipped (not evaluated)\n", name);
        return;
    }
    std::printf("matrix: threshold %s=%.3f %s %.2f %s\n", name, value, op, threshold,
                passed ? "PASS" : "FAIL");
}

int run_matrix(int walks, bool check) {
    if (check && walks < 3) {
        std::fprintf(stderr,
                     "matrix: --check needs at least --walks 3 for stable ratios "
                     "(got %d)\n",
                     walks);
        return 2;
    }

    const char* forced_raw = std::getenv("GLYPH_SCORER_FORCE_BACKEND");
    const std::string forced =
        forced_raw != nullptr && forced_raw[0] != '\0' ? forced_raw : "none";

    std::printf("build: compiler=\"%s\" optimized=%d ndebug=%d version=\"%s\"\n",
                compiler_id().c_str(),
#if defined(__OPTIMIZE__)
                1,
#else
                0,
#endif
#if defined(NDEBUG)
                1,
#else
                0,
#endif
#if defined(GLYPH_SCORER_VERSION_STRING)
                GLYPH_SCORER_VERSION_STRING
#else
                "unknown"
#endif
    );

#if defined(__linux__)
    struct utsname uts {};
    if (uname(&uts) == 0) {
        std::printf("host: os=%s release=%s machine=%s\n", uts.sysname, uts.release,
                    uts.machine);
    }
#endif
    const std::string flags = cpu_flags();
    std::printf("host: cpu=\"%s\" cores=%u virt=%s\n", cpu_model().c_str(),
                std::thread::hardware_concurrency(), cpu_virt().c_str());
    std::printf("host: cpus_allowed=\"%s\" cpu_max=\"%s\" memory_max=\"%s\"\n",
                proc_status_value("Cpus_allowed_list").c_str(),
                read_first_line("/sys/fs/cgroup/cpu.max").c_str(),
                read_first_line("/sys/fs/cgroup/memory.max").c_str());
    std::printf(
        "host: features avx2=%d avx512f=%d avx512cd=%d avx512bw=%d avx512vl=%d "
        "avx512dq=%d avx512vbmi=%d gfni=%d bmi1=%d bmi2=%d lzcnt=%d\n",
        static_cast<int>(has_word(flags, "avx2")),
        static_cast<int>(has_word(flags, "avx512f")),
        static_cast<int>(has_word(flags, "avx512cd")),
        static_cast<int>(has_word(flags, "avx512bw")),
        static_cast<int>(has_word(flags, "avx512vl")),
        static_cast<int>(has_word(flags, "avx512dq")),
        static_cast<int>(has_word(flags, "avx512vbmi")),
        static_cast<int>(has_word(flags, "gfni")),
        static_cast<int>(has_word(flags, "bmi1")),
        static_cast<int>(has_word(flags, "bmi2")),
        static_cast<int>(has_word(flags, "lzcnt") || has_word(flags, "abm")));
    std::printf("host: backend_mask=0x%x active=%s forced=%s\n",
                glyph::scorer::available_backend_mask(),
                glyph::scorer::backend_name(glyph::scorer::active_backend()),
                forced.c_str());

    // Context derivation is the one-time 512 MiB pool cost per mining seed; the
    // root ANN is the identity vector the walk starts from.
    MatrixCase fixture;
    const auto context_start = std::chrono::steady_clock::now();
    fixture.context = glyph::scorer::Context::create(
        glyph::scorer::fixtures::kProviderSpectrumDigest.data());
    const auto context_end = std::chrono::steady_clock::now();
    fixture.root = glyph::scorer::derive_root_ann(
        *fixture.context, glyph::scorer::fixtures::kProviderPublicKey);
    const auto root_end = std::chrono::steady_clock::now();
    const double pool_seconds =
        std::chrono::duration<double>(context_end - context_start).count();
    const double root_seconds =
        std::chrono::duration<double>(root_end - context_end).count();

    fixture.targets = provider_targets();
    glyph::scorer::encode_ann(fixture.root, fixture.ann_bytes);

    fixture.walk.targets = fixture.targets;
    fixture.walk.shift_limit = 6;
    fixture.walk.max_mutations = glyph::scorer::kProviderMaxMutations;
    fixture.walk.parent = fixture.root;
    fixture.walk.parent_shift = 0;
    fixture.walk.public_key = glyph::scorer::fixtures::kProviderPublicKey;
    fixture.walk.nonce = {};
    fixture.walk.nonce[0] = 1;
    fixture.walk.nonce[1] = 0x21;  // L = 1, wiring mode
    fixture.walk.nonce[2] = 0;
    fixture.walk.anchor_tick_digest = glyph::scorer::fixtures::kProviderAnchorDigest;

    std::printf("matrix: scenario=provider shift_limit=%u targets=%zu max_mutations=%u "
                "walks=%d\n",
                fixture.walk.shift_limit, fixture.targets.size(),
                fixture.walk.max_mutations, walks);
    std::printf("matrix: phase pool_derive_s=%.6f root_derive_s=%.6f\n", pool_seconds,
                root_seconds);

    // Root ANN golden check: the identity vector must match the fixture on any
    // ISA path (root derivation is scalar and backend-independent).
    const auto root_hash = glyph::scorer::sha256(fixture.ann_bytes);
    const bool root_hash_ok =
        std::memcmp(root_hash.data(),
                    glyph::scorer::fixtures::kProviderRootAnnSha256.data(),
                    root_hash.size()) == 0;
    std::printf("matrix: root_ann_sha256=");
    for (std::uint8_t byte : root_hash) std::printf("%02x", byte);
    std::printf(" golden=%d\n", static_cast<int>(root_hash_ok));

    // Fully validated public path: descriptor hash, ANN decode, nonce, walk.
    glyph::scorer::TaskDescriptor task;
    task.task_id = "epoch-243";
    task.mining_seed = glyph::scorer::fixtures::kProviderSpectrumDigest;
    task.anchor_tick_digest = glyph::scorer::fixtures::kProviderAnchorDigest;
    task.epoch = 243;
    task.shift_limit = 6;
    task.max_mutations = glyph::scorer::kProviderMaxMutations;
    task.targets = fixture.targets;

    glyph::scorer::ScoreRequest request;
    request.task = task;
    request.parent = fixture.root;
    request.public_key = glyph::scorer::fixtures::kProviderPublicKey;
    request.nonce = fixture.walk.nonce;
    request.anchor_tick_digest = glyph::scorer::fixtures::kProviderAnchorDigest;
    request.expected_task_hash = glyph::scorer::fixtures::kProviderTaskHash;
    request.parent_shift = 0;

    const auto production = glyph::scorer::score_ant(*fixture.context, request);
    const bool production_ok = matches_golden(outcome_from(production));
    std::printf("matrix: production_path ok=%d score=%u shift=%u ranking_key=0x%08x "
                "parent=%u/%u status=\"%s\"\n",
                static_cast<int>(production_ok), production.score, production.shift,
                production.ranking_key, production.parent_error,
                production.parent_shift,
                glyph::scorer::score_status_name(production.status));

    std::array<std::optional<Outcome>, kMatrixKindCount> outcomes;
    std::array<std::optional<Stats>, kMatrixKindCount> stats;
    bool all_correct = root_hash_ok && production_ok;
    bool all_measured = true;

    for (std::size_t index = 0; index < kMatrixKindCount; ++index) {
        const auto kind = static_cast<MatrixKind>(index);
        if (!kind_available(kind)) {
            std::printf("matrix: backend=%s available=0 skipped=1\n",
                        matrix_kind_name(kind));
            continue;
        }

        const Outcome outcome = run_once(fixture, kind);
        outcomes[index] = outcome;
        const bool golden = matches_golden(outcome);
        if (!golden) all_correct = false;

        Measurement measurement;
        if (outcome.ok) {
            measurement = measure(fixture, kind, walks);
            if (!measurement.ok) {
                all_correct = false;
                all_measured = false;
            }
            stats[index] = measurement.stats;
        }

        std::printf(
            "matrix: backend=%s available=1 ok=%d golden=%d score=%u shift=%u "
            "ranking_key=0x%08x parent=%u/%u per_walk_min_s=%.6f "
            "per_walk_median_s=%.6f per_walk_max_s=%.6f walks_per_s_core=%.3f\n",
            matrix_kind_name(kind), static_cast<int>(outcome.ok),
            static_cast<int>(golden), outcome.score, outcome.shift,
            outcome.ranking_key, outcome.parent_error, outcome.parent_shift,
            measurement.stats.min_s, measurement.stats.median_s,
            measurement.stats.max_s,
            measurement.stats.min_s > 0.0 ? 1.0 / measurement.stats.min_s : 0.0);
        if (!outcome.ok) {
            std::printf("matrix: backend=%s error=\"%s\"\n", matrix_kind_name(kind),
                        outcome.error.c_str());
        }
    }

    // First-walk cost vs steady-state walk cost. Pool derivation happens once
    // per mining seed, so it dominates the first walk on a fast backend and is
    // amortized on every later share.
    double fastest_explicit = 0.0;
    for (const MatrixKind kind :
         {MatrixKind::Scalar, MatrixKind::Avx2, MatrixKind::Avx512}) {
        const std::optional<Stats>& candidate = stats[static_cast<std::size_t>(kind)];
        if (candidate.has_value() &&
            (fastest_explicit == 0.0 || candidate->min_s < fastest_explicit)) {
            fastest_explicit = candidate->min_s;
        }
    }
    if (fastest_explicit > 0.0) {
        std::printf(
            "matrix: bottleneck pool_derive_s=%.6f root_derive_s=%.6f "
            "first_walk_s=%.6f steady_walk_s=%.6f pool_over_steady_walk=%.3f\n",
            pool_seconds, root_seconds, pool_seconds + root_seconds + fastest_explicit,
            fastest_explicit, pool_seconds / fastest_explicit);
    }

    // The default-dispatch row must equal the backend dispatch actually chose.
    MatrixKind active_kind = MatrixKind::Scalar;
    const bool have_active =
        selected_kind(glyph::scorer::active_backend(), active_kind);
    const bool default_present =
        outcomes[static_cast<std::size_t>(MatrixKind::Default)].has_value();
    const bool active_present = have_active &&
                                outcomes[static_cast<std::size_t>(active_kind)]
                                    .has_value();
    const bool default_matches_active =
        default_present && active_present &&
        same_rating(*outcomes[static_cast<std::size_t>(MatrixKind::Default)],
                    *outcomes[static_cast<std::size_t>(active_kind)]);
    if (!default_matches_active) all_correct = false;

    // With no diagnostic override, every compiled path must agree with the
    // default path. With GLYPH_SCORER_FORCE_BACKEND the default is deliberately
    // the selected path, so only that path has to agree (all paths still have
    // to match the golden fixture above).
    bool cross_backend = true;
    if (default_present && forced == "none") {
        for (std::size_t index = 0; index < kMatrixKindCount; ++index) {
            if (index == static_cast<std::size_t>(MatrixKind::Default)) continue;
            if (!outcomes[index].has_value()) continue;
            cross_backend = cross_backend &&
                            same_rating(*outcomes[index],
                                        *outcomes[static_cast<std::size_t>(
                                            MatrixKind::Default)]);
        }
    } else {
        cross_backend = default_matches_active;
    }
    if (!cross_backend) all_correct = false;

    std::printf("matrix: correctness root_ann=%d production_path=%d default_matches_%s=%d "
                "cross_backend=%d result=%s\n",
                static_cast<int>(root_hash_ok), static_cast<int>(production_ok),
                glyph::scorer::backend_name(glyph::scorer::active_backend()),
                static_cast<int>(default_matches_active),
                static_cast<int>(cross_backend), all_correct ? "PASS" : "FAIL");

    const std::optional<Stats>& scalar_stats =
        stats[static_cast<std::size_t>(MatrixKind::Scalar)];
    const std::optional<Stats>& avx2_stats =
        stats[static_cast<std::size_t>(MatrixKind::Avx2)];
    const std::optional<Stats>& avx512_stats =
        stats[static_cast<std::size_t>(MatrixKind::Avx512)];
    const std::optional<Stats>& default_stats =
        stats[static_cast<std::size_t>(MatrixKind::Default)];

    bool avx2_evaluated = false;
    const double avx2_over_scalar =
        ratio_or_skip(scalar_stats, avx2_stats, avx2_evaluated);
    const bool avx2_over_scalar_ok =
        avx2_evaluated && avx2_over_scalar >= kMinAvx2SpeedupVsScalar;
    print_ratio_check("avx2_over_scalar", avx2_over_scalar, avx2_evaluated,
                      avx2_over_scalar_ok, ">=", kMinAvx2SpeedupVsScalar);

    bool avx512_over_avx2_evaluated = false;
    const double avx512_over_avx2 =
        ratio_or_skip(avx2_stats, avx512_stats, avx512_over_avx2_evaluated);
    const bool avx512_over_avx2_ok =
        avx512_over_avx2_evaluated &&
        avx512_over_avx2 >= kMinAvx512SpeedupVsAvx2;
    print_ratio_check("avx512_over_avx2", avx512_over_avx2,
                      avx512_over_avx2_evaluated, avx512_over_avx2_ok, ">=",
                      kMinAvx512SpeedupVsAvx2);

    bool avx512_over_scalar_evaluated = false;
    const double avx512_over_scalar =
        ratio_or_skip(scalar_stats, avx512_stats, avx512_over_scalar_evaluated);
    const bool avx512_over_scalar_ok =
        avx512_over_scalar_evaluated &&
        avx512_over_scalar >= kMinAvx512SpeedupVsScalar;
    print_ratio_check("avx512_over_scalar", avx512_over_scalar,
                      avx512_over_scalar_evaluated, avx512_over_scalar_ok, ">=",
                      kMinAvx512SpeedupVsScalar);

    // Default dispatch should not be materially slower than the fastest
    // explicit path. Skip when the env override is in use on purpose.
    bool default_evaluated = false;
    double default_over_fastest = 0.0;
    bool default_over_fastest_ok = false;
    if (forced == "none" && default_stats.has_value() && default_stats->min_s > 0.0) {
        double fastest_min = 0.0;
        for (const std::optional<Stats>& candidate : {scalar_stats, avx2_stats, avx512_stats}) {
            if (candidate.has_value() &&
                (fastest_min == 0.0 || candidate->min_s < fastest_min)) {
                fastest_min = candidate->min_s;
            }
        }
        if (fastest_min > 0.0) {
            default_evaluated = true;
            default_over_fastest = default_stats->min_s / fastest_min;
            default_over_fastest_ok =
                default_over_fastest <= kMaxDefaultOverFastest;
        }
    }
    print_ratio_check("default_over_fastest", default_over_fastest, default_evaluated,
                      default_over_fastest_ok, "<=", kMaxDefaultOverFastest);

    // Checks that have no contrasting backend available (for example AVX2 on a
    // scalar-only host, or the dispatch check under a deliberate override) are
    // skipped rather than failed. A walk that produced no timing at all is a
    // hard error even without --check.
    const bool performance_ok =
        !check ? true
               : (all_measured &&
                  (!avx2_evaluated || avx2_over_scalar_ok) &&
                  (!avx512_over_avx2_evaluated || avx512_over_avx2_ok) &&
                  (!avx512_over_scalar_evaluated || avx512_over_scalar_ok) &&
                  (!default_evaluated || default_over_fastest_ok));

    if (check) {
        std::printf(
            "matrix: performance result=%s floors=\"avx2/scalar>=%.2f "
            "avx512/avx2>=%.2f avx512/scalar>=%.2f default/fastest<=%.2f\"\n",
            performance_ok ? "PASS" : "FAIL", kMinAvx2SpeedupVsScalar,
            kMinAvx512SpeedupVsAvx2, kMinAvx512SpeedupVsScalar,
            kMaxDefaultOverFastest);
    } else {
        std::printf("matrix: performance result=SKIP (pass --check for regression "
                    "floors)\n");
    }

    const bool pass = all_correct && performance_ok;
    std::printf("matrix: RESULT=%s\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}

#else

int run_matrix(int walks, bool check) {
    (void)walks;
    (void)check;
    std::printf("matrix: unsupported platform (matrix requires Linux x86-64)\n");
    return 2;
}

#endif

}  // namespace

int main(int argc, char** argv) {
    int walks = 3;
    bool high_shift = false;
    bool include_legacy = false;
    bool matrix = false;
    bool check = false;
    bool shift_given = false;
    int shift_limit = 168;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--walks") == 0 && i + 1 < argc) {
            walks = std::atoi(argv[++i]);
            if (walks < 1) walks = 1;
        } else if (std::strcmp(argv[i], "--high-shift") == 0) {
            high_shift = true;
        } else if (std::strcmp(argv[i], "--legacy") == 0) {
            include_legacy = true;
        } else if (std::strcmp(argv[i], "--matrix") == 0) {
            matrix = true;
        } else if (std::strcmp(argv[i], "--check") == 0) {
            check = true;
        } else if (std::strcmp(argv[i], "--shift") == 0 && i + 1 < argc) {
            shift_limit = std::atoi(argv[++i]);
            if (shift_limit < 0) shift_limit = 0;
            if (shift_limit > 168) shift_limit = 168;
            shift_given = true;
        } else if (std::strcmp(argv[i], "--help") == 0) {
            std::printf(
                "usage: glyph-scorer-bench [--walks N] [--high-shift] [--shift N] "
                "[--legacy]\n"
                "       glyph-scorer-bench --matrix [--walks N] [--check]\n"
                "\n"
                "  --walks N    measured iterations per backend (default 3; "
                "--check needs >= 3)\n"
                "  --high-shift measure the high-acceptance scenario instead of the "
                "provider fixture\n"
                "  --shift N    shift limit for --high-shift (0..168, default 168)\n"
                "  --legacy     add the frame-by-frame AVX2 baseline to the "
                "high-shift/default benchmark\n"
                "  --matrix     scalar/AVX2/AVX-512/default matrix on the provider "
                "fixture (Linux x86-64)\n"
                "  --check      with --matrix, enforce relative performance floors\n");
            return 0;
        }
    }

    if (matrix && (high_shift || include_legacy || shift_given)) {
        std::fprintf(stderr,
                     "--matrix measures the provider fixture; it cannot be combined "
                     "with --high-shift, --shift, or --legacy\n");
        return 2;
    }
    if (check && !matrix) {
        std::fprintf(stderr, "--check is only meaningful with --matrix\n");
        return 2;
    }

    if (matrix) return run_matrix(walks, check);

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
