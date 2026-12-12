#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "glyph/scorer/ann.hpp"
#include "glyph/scorer/backend.hpp"
#include "glyph/scorer/context.hpp"
#include "glyph/scorer/detail/bpp9000.hpp"
#include "glyph/scorer/glyph_scorer.h"
#include "glyph/scorer/keccak.hpp"
#include "glyph/scorer/nonce.hpp"
#include "glyph/scorer/scorer.hpp"
#include "glyph/scorer/sha256.hpp"
#include "glyph/scorer/task.hpp"
#include "http/msgpack.hpp"
#include "core/core_bridge.hpp"
#include "http/service.hpp"
#include "provider_fixture.hpp"

namespace {

int g_checks = 0;
int g_failures = 0;

void report_failure(const char* file, int line, const char* expression) {
    ++g_failures;
    std::fprintf(stderr, "FAIL %s:%d: %s\n", file, line, expression);
}

#define CHECK(expr)                                      \
    do {                                                 \
        ++g_checks;                                      \
        if (!(expr)) report_failure(__FILE__, __LINE__, #expr); \
    } while (false)

#define CHECK_EQ(a, b)                                                       \
    do {                                                                     \
        ++g_checks;                                                          \
        const auto lhs = (a);                                                \
        const auto rhs = (b);                                                \
        if (!(lhs == rhs)) {                                                 \
            std::fprintf(stderr, "FAIL %s:%d: %s == %s (got %llu vs %llu)\n", \
                         __FILE__, __LINE__, #a, #b,                         \
                         static_cast<unsigned long long>(lhs),               \
                         static_cast<unsigned long long>(rhs));              \
            ++g_failures;                                                    \
        }                                                                    \
    } while (false)

std::vector<std::uint8_t> from_hex(std::string_view hex) {
    std::vector<std::uint8_t> out;
    out.reserve(hex.size() / 2);
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
        const int hi = nibble(hex[i]);
        const int lo = nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) return {};
        out.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
    }
    return out;
}

std::shared_ptr<const glyph::scorer::Context> shared_context() {
    static std::shared_ptr<const glyph::scorer::Context> context =
        glyph::scorer::Context::create(
            glyph::scorer::fixtures::kProviderSpectrumDigest.data());
    return context;
}

std::vector<std::uint8_t> provider_targets() {
    std::vector<std::uint8_t> out;
    out.reserve(glyph::scorer::fixtures::kProviderTargets.size());
    for (char c : glyph::scorer::fixtures::kProviderTargets) {
        out.push_back(static_cast<std::uint8_t>(c == '1' ? 1 : 0));
    }
    return out;
}

glyph::scorer::TaskDescriptor provider_task(std::span<const std::uint8_t> targets) {
    glyph::scorer::TaskDescriptor task;
    task.task_id = "epoch-243";
    task.mining_seed = glyph::scorer::fixtures::kProviderSpectrumDigest;
    task.anchor_tick_digest = glyph::scorer::fixtures::kProviderAnchorDigest;
    task.epoch = 243;
    task.shift_limit = 6;
    task.max_mutations = 255;
    task.targets = targets;
    return task;
}

// The root network's own emitted trits. Using them as targets makes the parent
// master every graded frame, which is how the high-acceptance fixtures reach
// the shift cap.
std::vector<std::uint8_t> root_outputs(const glyph::scorer::Context& context,
                                       const glyph::scorer::Ann& root,
                                       std::uint64_t count) {
    glyph::scorer::detail::ProductionEngine collector;
    collector.configure(&context.pool(), context.control_index(),
                        context.output_index());
    glyph::scorer::detail::ProductionBasicAnn basic;
    basic.neighbor = root.neighbor;
    basic.initial = root.initial;
    basic.lut = root.lut;
    collector.expand(basic);
    return collector.collect_outputs_for_test(count);
}

void test_k12() {
    struct Vector {
        std::size_t length;
        const char* hex;
    };
    static constexpr Vector vectors[] = {
        {0, "1ac2d450fc3b4205d19da7bfca1b37513c0803577ac7167f06fe2ce1f0ef39e5"},
        {1, "f10d1d3b698c7253e46257d309b645261659719e329d008d89396fca3a5d1a37"},
        {32, "bcbd590f077e78eb7bf0c00e23a29d022991d85e1fca8309855936426e76a215"},
        {64, "6ddafeeefc36fb5730d061ea5f648cc59066b6fbb996d739b8d29ab9342f3dc4"},
        {96, "3bb39d835bba2fb43daf051ca4286abc2d4b69c7444b011ae549b21a67ef2100"},
        {168, "fb1bb836caf592c9d6baf1e9afcb9f9a1af81c91129e2707f473b88a54ac36f7"},
        {8192, "3b718ff9c6f646a9af8c791ffb752ba28857c3df2204500bf2ac8aa4f712a40c"},
        {8193, "7d4cf044d94aa85bfc030cc7bdbc5801871296733e090080b5696f9247ffb44e"},
    };
    for (const Vector& vector : vectors) {
        std::vector<std::uint8_t> input(vector.length);
        for (std::size_t i = 0; i < input.size(); ++i) {
            input[i] = static_cast<std::uint8_t>(i * 37 + 11);
        }
        std::uint8_t out[32];
        glyph::scorer::kangaroo_twelve(input.data(), input.size(), out, sizeof(out));
        const auto expected = from_hex(vector.hex);
        CHECK(expected.size() == 32);
        CHECK(std::memcmp(out, expected.data(), 32) == 0);
    }
}

void test_sha256() {
    const auto empty = glyph::scorer::sha256({});
    const auto empty_expected =
        from_hex("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK(std::memcmp(empty.data(), empty_expected.data(), 32) == 0);

    const std::string abc = "abc";
    const auto digest = glyph::scorer::sha256(
        std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t*>(abc.data()), abc.size()));
    const auto expected =
        from_hex("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(std::memcmp(digest.data(), expected.data(), 32) == 0);
}

void test_nonce_rules() {
    using glyph::scorer::NonceError;
    using glyph::scorer::NonceMode;
    using glyph::scorer::validate_nonce;

    std::uint8_t nonce[32] = {};
    nonce[0] = 1;
    nonce[1] = 0x21;
    CHECK(validate_nonce(nonce, 32, NonceMode::Ant, 255) == NonceError::None);
    CHECK(validate_nonce(nonce, 32, NonceMode::Standalone, 255) == NonceError::None);

    nonce[1] = 0x2A;  // L = 10
    CHECK(validate_nonce(nonce, 32, NonceMode::Ant, 255) == NonceError::None);
    nonce[1] = 0x20;  // L = 0
    CHECK(validate_nonce(nonce, 32, NonceMode::Ant, 255) == NonceError::ChangesPerStep);
    nonce[1] = 0x2B;  // L = 11
    CHECK(validate_nonce(nonce, 32, NonceMode::Ant, 255) == NonceError::ChangesPerStep);
    nonce[1] = 0x11;  // mode 1
    CHECK(validate_nonce(nonce, 32, NonceMode::Ant, 255) == NonceError::Mode);
    nonce[1] = 0x31;  // mode 3
    CHECK(validate_nonce(nonce, 32, NonceMode::Ant, 255) == NonceError::Mode);
    nonce[1] = 0x61;  // reserved bit 6
    CHECK(validate_nonce(nonce, 32, NonceMode::Ant, 255) == NonceError::ReservedBits);

    nonce[1] = 0x21;
    nonce[0] = 0;
    CHECK(validate_nonce(nonce, 32, NonceMode::Ant, 255) == NonceError::Algorithm);
    nonce[0] = 1;
    nonce[2] = 1;
    CHECK(validate_nonce(nonce, 32, NonceMode::Standalone, 255) ==
          NonceError::StandaloneMutationBudget);
    CHECK(validate_nonce(nonce, 32, NonceMode::Ant, 0) ==
          NonceError::MutationBudgetExceeded);
    nonce[2] = 255;
    CHECK(validate_nonce(nonce, 32, NonceMode::Ant, 255) == NonceError::None);
    CHECK(validate_nonce(nonce, 32, NonceMode::Ant, 256) ==
          NonceError::MutationBudgetExceeded);
    CHECK(validate_nonce(nonce, 31, NonceMode::Ant, 255) == NonceError::WrongLength);
}

void test_ann_rules() {
    using glyph::scorer::Ann;
    using glyph::scorer::AnnError;
    Ann ann;
    for (std::size_t i = 0; i < ann.neighbor.size(); ++i) {
        ann.neighbor[i] = static_cast<std::uint16_t>((i * 37) % 1024);
    }
    for (std::size_t i = 0; i < ann.initial.size(); ++i) {
        ann.initial[i] = static_cast<std::uint8_t>(i % 3);
    }
    for (std::size_t i = 0; i < ann.lut.size(); ++i) {
        ann.lut[i] = static_cast<std::uint8_t>((i * 7) % 3);
    }
    CHECK(glyph::scorer::validate_ann(ann) == AnnError::None);

    std::array<std::uint8_t, glyph::scorer::kAnnBytes> bytes{};
    glyph::scorer::encode_ann(ann, bytes);
    Ann decoded;
    CHECK(glyph::scorer::decode_ann(bytes, decoded) == AnnError::None);
    CHECK(decoded.neighbor == ann.neighbor);
    CHECK(decoded.initial == ann.initial);
    CHECK(decoded.lut == ann.lut);

    CHECK(glyph::scorer::decode_ann(
              std::span<const std::uint8_t>(bytes.data(), bytes.size() - 1), decoded) ==
          AnnError::WrongLength);

    Ann bad = ann;
    bad.neighbor[0] = 1024;
    CHECK(glyph::scorer::validate_ann(bad) == AnnError::NeighborOutOfRange);
    bad = ann;
    bad.initial[0] = 3;
    CHECK(glyph::scorer::validate_ann(bad) == AnnError::StartTritOutOfRange);
    bad = ann;
    bad.lut[0] = 3;
    CHECK(glyph::scorer::validate_ann(bad) == AnnError::LutTritOutOfRange);
}

void test_task_hash() {
    std::vector<std::uint8_t> pattern(8766);
    for (std::size_t i = 0; i < pattern.size(); ++i) {
        pattern[i] = static_cast<std::uint8_t>((i * 7 + 3) % 3);
    }
    auto task = provider_task(pattern);
    task.task_id = "epoch-243";
    const auto hash = glyph::scorer::compute_task_hash(task);
    const auto expected =
        from_hex("187e152d9404cc7e443b921529034b16c95e5f7d27e08e78d214744564369dad");
    CHECK(std::memcmp(hash.data(), expected.data(), 32) == 0);

    std::vector<std::uint8_t> encoded;
    glyph::scorer::canonical_task_encoding(task, encoded);
    CHECK(encoded.size() == 8932);
    CHECK(encoded[0] == 0x87);
    // Canonical key order: epoch, targets, task_id, ...
    CHECK(encoded[1] == 0xA5 && std::memcmp(encoded.data() + 2, "epoch", 5) == 0);

    const auto provider_targets_bytes = provider_targets();
    auto provider_hash = glyph::scorer::compute_task_hash(provider_task(provider_targets_bytes));
    CHECK(std::memcmp(provider_hash.data(),
                      glyph::scorer::fixtures::kProviderTaskHash.data(), 32) == 0);

    auto bad = task;
    bad.targets = std::span<const std::uint8_t>(pattern.data(), pattern.size() - 1);
    CHECK(glyph::scorer::validate_task(bad) == glyph::scorer::TaskError::TargetsLength);
    bad = task;
    pattern[100] = 3;
    bad.targets = pattern;
    CHECK(glyph::scorer::validate_task(bad) == glyph::scorer::TaskError::TargetsTritRange);
    pattern[100] = 1;
    bad = task;
    bad.shift_limit = 169;
    CHECK(glyph::scorer::validate_task(bad) == glyph::scorer::TaskError::ShiftLimit);
    bad = task;
    bad.max_mutations = 256;
    CHECK(glyph::scorer::validate_task(bad) == glyph::scorer::TaskError::MaxMutations);
    bad = task;
    bad.task_id = "";
    CHECK(glyph::scorer::validate_task(bad) == glyph::scorer::TaskError::TaskIdLength);
}

void test_root_vector() {
    const auto context = shared_context();
    std::array<std::uint8_t, 32> key = glyph::scorer::fixtures::kProviderPublicKey;
    const glyph::scorer::Ann root = glyph::scorer::derive_root_ann(*context, key);
    CHECK(glyph::scorer::validate_ann(root) == glyph::scorer::AnnError::None);
    std::array<std::uint8_t, glyph::scorer::kAnnBytes> bytes{};
    glyph::scorer::encode_ann(root, bytes);
    const auto hash = glyph::scorer::sha256(bytes);
    CHECK(std::memcmp(hash.data(), glyph::scorer::fixtures::kProviderRootAnnSha256.data(),
                      32) == 0);
}

struct TinyParams {
    [[maybe_unused]] static constexpr std::uint64_t numberOfInputNeurons = 1;
    static constexpr std::uint64_t numberOfOutputNeurons = 1;
    [[maybe_unused]] static constexpr std::uint64_t sequenceLength = 36;
    static constexpr std::uint64_t windowWidth = 32;
    static constexpr std::uint64_t maxNumberOfTicks = 1000;
    static constexpr std::uint64_t numberOfNeighbors = 3;
    static constexpr std::uint64_t populationThreshold = 16;
    static constexpr std::uint64_t numberOfMutations = 8;
    [[maybe_unused]] static constexpr std::uint32_t solutionThreshold = 10;
    static constexpr std::uint64_t shiftCap = 4;
    static constexpr std::uint64_t numberOfLinks = populationThreshold * numberOfNeighbors;
    static constexpr std::uint64_t lutSize = 27;
    static constexpr std::uint64_t maxChangesPerStep = 10;
    static constexpr std::uint32_t advanceThreshold = 5;
};

struct JamParams {
    [[maybe_unused]] static constexpr std::uint64_t numberOfInputNeurons = 1;
    static constexpr std::uint64_t numberOfOutputNeurons = 1;
    [[maybe_unused]] static constexpr std::uint64_t sequenceLength = 36;
    static constexpr std::uint64_t windowWidth = 32;
    static constexpr std::uint64_t maxNumberOfTicks = 10;  // every replay times out
    static constexpr std::uint64_t numberOfNeighbors = 3;
    static constexpr std::uint64_t populationThreshold = 16;
    static constexpr std::uint64_t numberOfMutations = 8;
    [[maybe_unused]] static constexpr std::uint32_t solutionThreshold = 10;
    static constexpr std::uint64_t shiftCap = 4;
    static constexpr std::uint64_t numberOfLinks = populationThreshold * numberOfNeighbors;
    static constexpr std::uint64_t lutSize = 27;
    static constexpr std::uint64_t maxChangesPerStep = 10;
    static constexpr std::uint32_t advanceThreshold = 5;
};

// Verifier-style jam: the control neuron's LUT is all UNKNOWN (2), so every
// replay hits maxNumberOfTicks without emitting. Core rejects each rollout and
// continues the mutation loop; only a real deadline aborts. The parent rating
// must stay the invalid sentinel, not 0/0.
void test_jammed_control_timeout() {
    const auto context = shared_context();
    using Engine = glyph::scorer::detail::Bpp9000Engine<JamParams>;
    using Ann = glyph::scorer::detail::BasicAnn<JamParams>;

    Engine engine;
    engine.configure(&context->pool(), 3, 7);
    std::array<std::uint8_t, 36> targets{};
    for (std::size_t i = 0; i < targets.size(); ++i) {
        targets[i] = static_cast<std::uint8_t>((i * 7 + 3) % 3);
    }
    CHECK(engine.load_targets(targets.data(), static_cast<std::uint32_t>(targets.size()), 4));

    Ann parent;
    for (std::size_t i = 0; i < parent.neighbor.size(); ++i) {
        parent.neighbor[i] = static_cast<std::uint16_t>((i * 37 + 11) % 16);
    }
    for (std::size_t i = 0; i < parent.initial.size(); ++i) {
        parent.initial[i] = static_cast<std::uint8_t>((i * 5 + 1) % 3);
    }
    for (std::size_t i = 0; i < parent.lut.size(); ++i) {
        parent.lut[i] = static_cast<std::uint8_t>((i * 7 + 2) % 3);
    }
    for (std::size_t e = 0; e < 27; ++e) {
        parent.lut[3 * 27 + e] = 2;  // control neuron never emits
    }

    std::array<std::uint8_t, 32> public_key{};
    std::array<std::uint8_t, 32> nonce{};
    std::array<std::uint8_t, 32> anchor{};
    for (std::size_t i = 0; i < 32; ++i) {
        public_key[i] = static_cast<std::uint8_t>(0x11 + i);
        anchor[i] = static_cast<std::uint8_t>(0x33 + i);
    }
    nonce[0] = 1;
    nonce[1] = 0x22;
    nonce[2] = 3;

    std::vector<Engine::TraceEntry> trace;
    engine.set_trace(&trace);
    const glyph::scorer::Rating rating =
        engine.score_ant(parent, 0, public_key.data(), nonce.data(), anchor.data(), 255,
                         glyph::scorer::Deadline::none());
    CHECK(!rating.valid());
    CHECK_EQ(trace.size(), 8U);  // all eight mutation steps still ran
    CHECK_EQ(engine.parent_rating().error, 0xFFFFFFFFU);
    CHECK(engine.abort_reason() == Engine::Abort::TickLimit);
}

void test_tiny_walk() {
    const auto context = shared_context();
    using Engine = glyph::scorer::detail::Bpp9000Engine<TinyParams>;
    using Ann = glyph::scorer::detail::BasicAnn<TinyParams>;

    Engine engine;
    engine.configure(&context->pool(), 3, 7);
    std::array<std::uint8_t, 36> targets{};
    for (std::size_t i = 0; i < targets.size(); ++i) {
        targets[i] = static_cast<std::uint8_t>((i * 7 + 3) % 3);
    }
    CHECK(engine.load_targets(targets.data(), static_cast<std::uint32_t>(targets.size()), 4));

    Ann parent;
    for (std::size_t i = 0; i < parent.neighbor.size(); ++i) {
        parent.neighbor[i] = static_cast<std::uint16_t>((i * 37 + 11) % 16);
    }
    for (std::size_t i = 0; i < parent.initial.size(); ++i) {
        parent.initial[i] = static_cast<std::uint8_t>((i * 5 + 1) % 3);
    }
    for (std::size_t i = 0; i < parent.lut.size(); ++i) {
        parent.lut[i] = static_cast<std::uint8_t>((i * 7 + 2) % 3);
    }

    std::array<std::uint8_t, 32> public_key{};
    std::array<std::uint8_t, 32> nonce{};
    std::array<std::uint8_t, 32> anchor{};
    for (std::size_t i = 0; i < 32; ++i) {
        public_key[i] = static_cast<std::uint8_t>(0x11 + i);
        anchor[i] = static_cast<std::uint8_t>(0x33 + i);
    }
    nonce[0] = 1;
    nonce[1] = 0x22;
    nonce[2] = 3;

    const glyph::scorer::Rating rating =
        engine.score_ant(parent, 0, public_key.data(), nonce.data(), anchor.data(), 255,
                         glyph::scorer::Deadline::none());
    CHECK(rating.valid());
    CHECK_EQ(rating.error, 21U);
    CHECK_EQ(rating.shift, 0U);

    // Scalar/SIMD equivalence: the accelerated path must match the reference.
    engine.set_simd_enabled(false);
    const glyph::scorer::Rating scalar =
        engine.score_ant(parent, 0, public_key.data(), nonce.data(), anchor.data(), 255,
                         glyph::scorer::Deadline::none());
    CHECK_EQ(scalar.error, rating.error);
    CHECK_EQ(scalar.shift, rating.shift);
    engine.set_simd_enabled(true);

    // Determinism: the same engine + inputs produce the same rating.
    const glyph::scorer::Rating again =
        engine.score_ant(parent, 0, public_key.data(), nonce.data(), anchor.data(), 255,
                         glyph::scorer::Deadline::none());
    CHECK_EQ(again.error, rating.error);
    CHECK_EQ(again.shift, rating.shift);

    // Non-canonical nonce is refused before any walk.
    nonce[1] = 0x12;  // mode 1
    const glyph::scorer::Rating refused =
        engine.score_ant(parent, 0, public_key.data(), nonce.data(), anchor.data(), 255,
                         glyph::scorer::Deadline::none());
    CHECK(!refused.valid());
    CHECK(engine.abort_reason() == Engine::Abort::None);

    // Expired deadline aborts a walk rather than changing a completed result.
    nonce[1] = 0x22;
    const glyph::scorer::Rating aborted =
        engine.score_ant(parent, 0, public_key.data(), nonce.data(), anchor.data(), 255,
                         glyph::scorer::Deadline::after_ms(0));
    CHECK(!aborted.valid());
    CHECK(engine.abort_reason() == Engine::Abort::Deadline);
}

// Core-path jam: same sentinel contract through the vendored engine. The
// AVX-512 kernel takes ~2.4 s for 1,000 timed-out rollouts; skip the slower
// fallbacks in this test (the scalar jam above covers continuation).
void test_core_jammed_control_sentinel() {
    if (std::getenv("GLYPH_SCORER_SLOW_TESTS") == nullptr) {
        std::fprintf(stderr, "skip core jam sentinel (set GLYPH_SCORER_SLOW_TESTS=1)\n");
        return;
    }
    if (glyph::scorer::active_backend() != glyph::scorer::Backend::Avx512) {
        std::fprintf(stderr, "skip core jam sentinel on non-avx512 backend\n");
        return;
    }
    const auto context = shared_context();
    const auto targets = provider_targets();
    auto root = glyph::scorer::derive_root_ann(
        *context, glyph::scorer::fixtures::kProviderPublicKey);
    for (std::size_t e = 0; e < 27; ++e) {
        root.lut[context->control_index() * 27 + e] = 2;
    }
    std::array<std::uint8_t, glyph::scorer::kAnnBytes> ann_bytes{};
    glyph::scorer::encode_ann(root, ann_bytes);
    std::array<std::uint8_t, 32> nonce{};
    nonce[0] = 1;
    nonce[1] = 0x21;
    nonce[2] = 0;
    const auto result = glyph::scorer::core_bridge::score(
        context->pool().bytes(), context->control_index(), context->output_index(),
        ann_bytes.data(), targets.data(), static_cast<std::uint32_t>(targets.size()),
        6, 0, glyph::scorer::fixtures::kProviderPublicKey.data(), nonce.data(),
        glyph::scorer::fixtures::kProviderAnchorDigest.data(),
        glyph::scorer::Deadline::none());
    CHECK(!result.ok);
    CHECK_EQ(result.parent_error, 0xFFFFFFFFU);
    CHECK_EQ(result.parent_shift, 0U);
}

// High-acceptance / worst-shift differential fixture: targets are the parent's
// own output stream, so the parent clears every frame and advances to the shift
// cap (168). The rolling AVX2 advance must match scalar and AVX-512 exactly.
void test_high_acceptance_worst_shift() {
    if (std::getenv("GLYPH_SCORER_SLOW_TESTS") == nullptr) {
        std::fprintf(stderr,
                     "skip high-acceptance/worst-shift differential "
                     "(set GLYPH_SCORER_SLOW_TESTS=1)\n");
        return;
    }
    const auto context = shared_context();
    const auto root = glyph::scorer::derive_root_ann(
        *context, glyph::scorer::fixtures::kProviderPublicKey);

    const auto outputs = root_outputs(*context, root, 8928);
    CHECK_EQ(outputs.size(), 8928U);

    std::vector<std::uint8_t> targets(outputs.begin(), outputs.end());
    std::array<std::uint8_t, 32> nonce{};
    nonce[0] = 1;
    nonce[1] = 0x21;  // L = 1, wiring
    nonce[2] = 0;

    std::uint32_t expected_score = 0;
    std::uint32_t expected_shift = 168;
    std::uint32_t expected_parent_error = 0;
    std::uint32_t expected_parent_shift = 168;

    // Full scalar high-acceptance walk is expensive; the slow suite runs it.
    if (std::getenv("GLYPH_SCORER_SLOW_TESTS") != nullptr) {
        glyph::scorer::WalkRequest walk;
        walk.backend = glyph::scorer::WalkBackend::Scalar;
        walk.targets = targets;
        walk.shift_limit = 168;
        walk.max_mutations = 255;
        walk.parent = root;
        walk.parent_shift = 0;
        walk.public_key = glyph::scorer::fixtures::kProviderPublicKey;
        walk.nonce = nonce;
        walk.anchor_tick_digest = glyph::scorer::fixtures::kProviderAnchorDigest;
        const auto scalar = glyph::scorer::score_walk(*context, walk);
        CHECK(scalar.status == glyph::scorer::ScoreStatus::Scored);
        CHECK_EQ(scalar.score, expected_score);
        CHECK_EQ(scalar.shift, expected_shift);
        CHECK_EQ(scalar.parent_error, expected_parent_error);
        CHECK_EQ(scalar.parent_shift, expected_parent_shift);
    }

    std::array<std::uint8_t, glyph::scorer::kAnnBytes> ann_bytes{};
    glyph::scorer::encode_ann(root, ann_bytes);

    auto compare_backend = [&](glyph::scorer::core_bridge::Backend backend) {
        if (!glyph::scorer::core_bridge::backend_available(backend)) return;
        const auto r = glyph::scorer::core_bridge::score_with_backend(
            backend, context->pool().bytes(), context->control_index(),
            context->output_index(), ann_bytes.data(), targets.data(),
            static_cast<std::uint32_t>(targets.size()), 168, 0,
            glyph::scorer::fixtures::kProviderPublicKey.data(), nonce.data(),
            glyph::scorer::fixtures::kProviderAnchorDigest.data(),
            glyph::scorer::Deadline::none());
        CHECK(r.ok);
        CHECK_EQ(r.error, expected_score);
        CHECK_EQ(r.shift, expected_shift);
        CHECK_EQ(r.parent_error, expected_parent_error);
        CHECK_EQ(r.parent_shift, expected_parent_shift);
    };
    compare_backend(glyph::scorer::core_bridge::Backend::Avx2);
    compare_backend(glyph::scorer::core_bridge::Backend::Avx512);

    // Parent-shift differential: start at frame 2 and stop at frame 2, with a
    // non-zero explore budget. Exercises rolling emit indexing from a non-zero
    // shift and the explore branch against the AVX-512 reference and the legacy
    // frame-by-frame AVX2 oracle.
    {
        const std::uint32_t limit = 2;
        const std::uint32_t parent_shift = 2;
        std::vector<std::uint8_t> short_targets(
            outputs.begin(),
            outputs.begin() + static_cast<std::ptrdiff_t>(glyph::scorer::kWindowWidth + limit));
        std::array<std::uint8_t, 32> explore_nonce{};
        explore_nonce[0] = 1;
        explore_nonce[1] = 0x23;  // L = 3, wiring
        explore_nonce[2] = 5;     // explore the first five steps

        auto check = [&](const glyph::scorer::core_bridge::Result& r) {
            CHECK(r.ok);
            CHECK_EQ(r.error, 0U);
            CHECK_EQ(r.shift, parent_shift);
            CHECK_EQ(r.parent_error, 0U);
            CHECK_EQ(r.parent_shift, parent_shift);
        };
        auto run = [&](glyph::scorer::core_bridge::Backend backend) {
            const auto r = glyph::scorer::core_bridge::score_with_backend(
                backend, context->pool().bytes(), context->control_index(),
                context->output_index(), ann_bytes.data(), short_targets.data(),
                static_cast<std::uint32_t>(short_targets.size()), limit, parent_shift,
                glyph::scorer::fixtures::kProviderPublicKey.data(),
                explore_nonce.data(),
                glyph::scorer::fixtures::kProviderAnchorDigest.data(),
                glyph::scorer::Deadline::none());
            check(r);
        };
        if (glyph::scorer::core_bridge::backend_available(
                glyph::scorer::core_bridge::Backend::Avx2)) {
            run(glyph::scorer::core_bridge::Backend::Avx2);
            check(glyph::scorer::core_bridge::score_legacy_avx2(
                context->pool().bytes(), context->control_index(),
                context->output_index(), ann_bytes.data(), short_targets.data(),
                static_cast<std::uint32_t>(short_targets.size()), limit, parent_shift,
                glyph::scorer::fixtures::kProviderPublicKey.data(),
                explore_nonce.data(),
                glyph::scorer::fixtures::kProviderAnchorDigest.data(),
                glyph::scorer::Deadline::none()));
        }
        if (glyph::scorer::core_bridge::backend_available(
                glyph::scorer::core_bridge::Backend::Avx512)) {
            run(glyph::scorer::core_bridge::Backend::Avx512);
        }
    }
}

// The rolling advance must equal core's rule: replay the network from tick 0,
// grade frame after frame, and stop when a frame exceeds the advance gate or
// reaches shift_limit. Small parameters make the sweep exhaustive, including
// the ring wraparound with a nonzero window error -- high acceptance wraps only
// zeros and the provider fixture stops at frame 0. The second advance on the
// same engine catches stale ring state.
void test_rolling_advance_matches_reference() {
    using Engine = glyph::scorer::detail::Bpp9000Engine<TinyParams>;
    using Ann = glyph::scorer::detail::BasicAnn<TinyParams>;
    constexpr std::uint32_t kControl = 3;
    constexpr std::uint32_t kOutput = 7;
    constexpr std::uint64_t kWindow = TinyParams::windowWidth;
    constexpr std::uint64_t kTargets = TinyParams::windowWidth + TinyParams::shiftCap;
    const auto context = shared_context();

    auto make_parent = [](std::uint32_t salt, bool jam_control) {
        Ann parent;
        for (std::size_t i = 0; i < parent.neighbor.size(); ++i) {
            parent.neighbor[i] = static_cast<std::uint16_t>(
                (i * 37 + 11 + salt) % TinyParams::populationThreshold);
        }
        for (std::size_t i = 0; i < parent.initial.size(); ++i) {
            parent.initial[i] = static_cast<std::uint8_t>((i * 5 + 1 + salt) % 3);
        }
        for (std::size_t i = 0; i < parent.lut.size(); ++i) {
            parent.lut[i] = static_cast<std::uint8_t>((i * 7 + 2 + salt) % 3);
        }
        if (jam_control) {
            for (std::uint64_t e = 0; e < TinyParams::lutSize; ++e) {
                parent.lut[static_cast<std::size_t>(kControl) * TinyParams::lutSize + e] = 2;
            }
        }
        return parent;
    };

    // Emit stream from tick 0 under exactly score()'s tick budget.
    auto emits_of = [&](Engine& engine, const Ann& parent) {
        engine.expand(parent);
        engine.begin_ticks_for_test();
        std::vector<std::uint8_t> emits;
        emits.reserve(static_cast<std::size_t>(kTargets));
        std::uint64_t ticks = 0;
        while (emits.size() < kTargets) {
            if (ticks + 1 >= TinyParams::maxNumberOfTicks) break;
            ++ticks;
            engine.tick_for_test();
            const auto& out = engine.output_for_test();
            if (out[kControl] != 2) emits.push_back(out[kOutput]);
        }
        return emits;
    };

    // Frame-by-frame reference: score() per frame from tick 0.
    auto reference = [&](const std::vector<std::uint8_t>& emits,
                         const std::array<std::uint8_t, kTargets>& targets,
                         std::uint32_t parent_shift, std::uint32_t limit,
                         std::uint32_t& error, std::uint32_t& shift) {
        for (std::uint64_t frame = parent_shift;; ++frame) {
            const std::uint64_t need = frame + kWindow;
            if (need > emits.size()) return false;  // tick-limit timeout
            std::uint32_t sum = 0;
            for (std::uint64_t i = frame; i < need; ++i) {
                if (emits[i] != targets[i]) ++sum;
            }
            if (sum > TinyParams::advanceThreshold || frame >= limit) {
                error = sum;
                shift = static_cast<std::uint32_t>(frame);
                return true;
            }
        }
    };

    auto make_targets = [&](const std::vector<std::uint8_t>& emits,
                            std::uint32_t scenario, std::uint32_t salt) {
        std::array<std::uint8_t, kTargets> targets{};
        for (std::uint64_t i = 0; i < kTargets; ++i) {
            const std::uint8_t emit = i < emits.size() ? emits[i] : std::uint8_t{0};
            targets[i] = scenario == 0
                             ? static_cast<std::uint8_t>((i * 5 + salt) % 3)
                             : emit;
        }
        if (scenario == 2) {
            // Flip indices 0..4 and kWindow. Frames 0 and 1 then carry 5
            // errors and master, and kWindow's error enters while index 0's
            // leaves, so the ring wraps around a nonzero sum.
            for (std::uint64_t i = 0; i <= 4; ++i) {
                targets[i] = static_cast<std::uint8_t>((targets[i] + 1) % 3);
            }
            targets[kWindow] = static_cast<std::uint8_t>((targets[kWindow] + 1) % 3);
        }
        return targets;
    };

    std::uint32_t accepted = 0;
    std::uint32_t mid_slide = 0;
    std::uint32_t wrap_cases = 0;
    for (std::uint32_t salt = 0; salt < 4; ++salt) {
        for (std::uint32_t scenario = 0; scenario < 3; ++scenario) {
            for (std::uint32_t jam = 0; jam < 2; ++jam) {
                const Ann parent = make_parent(salt, jam != 0);
                Engine engine;
                engine.configure(&context->pool(), kControl, kOutput);
                engine.set_simd_enabled(false);
                const auto emits = emits_of(engine, parent);
                const auto targets = make_targets(emits, scenario, salt);

                for (std::uint32_t parent_shift = 0;
                     parent_shift <= TinyParams::shiftCap; ++parent_shift) {
                    for (std::uint32_t limit = parent_shift;
                         limit <= TinyParams::shiftCap; ++limit) {
                        std::uint32_t ref_error = 0;
                        std::uint32_t ref_shift = 0;
                        const bool ref_valid =
                            reference(emits, targets, parent_shift, limit, ref_error,
                                      ref_shift);

                        CHECK(engine.load_targets(
                            targets.data(),
                            static_cast<std::uint32_t>(kWindow + limit), limit));
                        engine.expand(parent);
                        engine.set_shift(parent_shift);
                        const glyph::scorer::Rating first = engine.advance_shift();

                        engine.set_shift(parent_shift);
                        const glyph::scorer::Rating second = engine.advance_shift();

                        CHECK_EQ(first.valid(), ref_valid);
                        if (ref_valid) {
                            ++accepted;
                            if (ref_shift > parent_shift) ++mid_slide;
                            CHECK_EQ(first.error, ref_error);
                            CHECK_EQ(first.shift, ref_shift);
                        }
                        CHECK_EQ(second.valid(), first.valid());
                        CHECK_EQ(second.error, first.error);
                        CHECK_EQ(second.shift, first.shift);

                        if (scenario == 2 && jam == 0 && parent_shift == 0 && limit == 2 &&
                            emits.size() >= static_cast<std::size_t>(kWindow + limit)) {
                            // Pins the wrap fixture itself: frame 0 and 1 have 5
                            // errors, frame 2 has 4, and the limit stops the walk.
                            CHECK(ref_valid);
                            CHECK_EQ(ref_error, 4U);
                            CHECK_EQ(ref_shift, 2U);
                            CHECK_EQ(first.error, 4U);
                            CHECK_EQ(first.shift, 2U);
                            ++wrap_cases;
                        }
                    }
                }
            }
        }
    }
    CHECK(accepted > 100);
    CHECK(mid_slide > 0);
    CHECK(wrap_cases > 0);
}

// Mid-slide error stop: the parent masters frames 0 and 1 with 3,504 errors
// each and fails frame 2 with 3,505, so the rolling ring must subtract the
// error leaving the window while carrying a nonzero sum. Frame 2's extra error
// is target index 8,761, outside frames 0 and 1 but inside frame 2.
void test_rolling_error_stop_differential() {
    if (std::getenv("GLYPH_SCORER_SLOW_TESTS") == nullptr) {
        std::fprintf(stderr,
                     "skip mid-slide wrap differential (set GLYPH_SCORER_SLOW_TESTS=1)\n");
        return;
    }
    const auto context = shared_context();
    const auto root = glyph::scorer::derive_root_ann(
        *context, glyph::scorer::fixtures::kProviderPublicKey);
    const auto outputs = root_outputs(*context, root, 8928);
    CHECK_EQ(outputs.size(), 8928U);

    constexpr std::uint32_t kShiftLimit = 3;
    const std::size_t target_count = glyph::scorer::kWindowWidth + kShiftLimit;
    std::vector<std::uint8_t> targets(outputs.begin(),
                                     outputs.begin() + static_cast<std::ptrdiff_t>(target_count));
    for (std::uint32_t i = 2; i <= 3505; ++i) {
        targets[i] = static_cast<std::uint8_t>((targets[i] + 1) % 3);
    }
    targets[8761] = static_cast<std::uint8_t>((targets[8761] + 1) % 3);

    std::array<std::uint8_t, 32> nonce{};
    nonce[0] = 1;
    nonce[1] = 0x21;  // L = 1, wiring
    nonce[2] = 0;

    glyph::scorer::WalkRequest walk;
    walk.backend = glyph::scorer::WalkBackend::Scalar;
    walk.targets = targets;
    walk.shift_limit = kShiftLimit;
    walk.max_mutations = 255;
    walk.parent = root;
    walk.parent_shift = 0;
    walk.public_key = glyph::scorer::fixtures::kProviderPublicKey;
    walk.nonce = nonce;
    walk.anchor_tick_digest = glyph::scorer::fixtures::kProviderAnchorDigest;
    const auto scalar = glyph::scorer::score_walk(*context, walk);
    CHECK(scalar.status == glyph::scorer::ScoreStatus::Scored);
    CHECK_EQ(scalar.parent_error, 3505U);
    CHECK_EQ(scalar.parent_shift, 2U);

    std::array<std::uint8_t, glyph::scorer::kAnnBytes> ann_bytes{};
    glyph::scorer::encode_ann(root, ann_bytes);

    auto compare = [&](const glyph::scorer::core_bridge::Result& r) {
        CHECK(r.ok);
        CHECK_EQ(r.error, scalar.score);
        CHECK_EQ(r.shift, scalar.shift);
        CHECK_EQ(r.parent_error, scalar.parent_error);
        CHECK_EQ(r.parent_shift, scalar.parent_shift);
    };
    auto run = [&](glyph::scorer::core_bridge::Backend backend) {
        compare(glyph::scorer::core_bridge::score_with_backend(
            backend, context->pool().bytes(), context->control_index(),
            context->output_index(), ann_bytes.data(), targets.data(),
            static_cast<std::uint32_t>(targets.size()), kShiftLimit, 0,
            glyph::scorer::fixtures::kProviderPublicKey.data(), nonce.data(),
            glyph::scorer::fixtures::kProviderAnchorDigest.data(),
            glyph::scorer::Deadline::none()));
    };

    if (glyph::scorer::core_bridge::backend_available(
            glyph::scorer::core_bridge::Backend::Avx2)) {
        run(glyph::scorer::core_bridge::Backend::Avx2);
        compare(glyph::scorer::core_bridge::score_legacy_avx2(
            context->pool().bytes(), context->control_index(), context->output_index(),
            ann_bytes.data(), targets.data(),
            static_cast<std::uint32_t>(targets.size()), kShiftLimit, 0,
            glyph::scorer::fixtures::kProviderPublicKey.data(), nonce.data(),
            glyph::scorer::fixtures::kProviderAnchorDigest.data(),
            glyph::scorer::Deadline::none()));
    }
    if (glyph::scorer::core_bridge::backend_available(
            glyph::scorer::core_bridge::Backend::Avx512)) {
        run(glyph::scorer::core_bridge::Backend::Avx512);
    }
}

// A deadline that expires during an AVX2 walk aborts it cooperatively; the
// AVX-512 path has no mid-walk hook and is refused by score_walk after the
// call. Either way the walk must not return a score.
void test_core_deadline() {
    const auto context = shared_context();
    const auto targets = provider_targets();
    const auto root = glyph::scorer::derive_root_ann(
        *context, glyph::scorer::fixtures::kProviderPublicKey);
    std::array<std::uint8_t, 32> nonce{};
    nonce[0] = 1;
    nonce[1] = 0x21;

    if (glyph::scorer::core_bridge::backend_available(
            glyph::scorer::core_bridge::Backend::Avx2)) {
        std::array<std::uint8_t, glyph::scorer::kAnnBytes> ann_bytes{};
        glyph::scorer::encode_ann(root, ann_bytes);
        const auto aborted = glyph::scorer::core_bridge::score_with_backend(
            glyph::scorer::core_bridge::Backend::Avx2, context->pool().bytes(),
            context->control_index(), context->output_index(), ann_bytes.data(),
            targets.data(), static_cast<std::uint32_t>(targets.size()), 6, 0,
            glyph::scorer::fixtures::kProviderPublicKey.data(), nonce.data(),
            glyph::scorer::fixtures::kProviderAnchorDigest.data(),
            glyph::scorer::Deadline::after_ms(1));
        CHECK(!aborted.ok);
        CHECK(aborted.deadline_hit);
    }

    glyph::scorer::WalkRequest walk;
    walk.targets = targets;
    walk.shift_limit = 6;
    walk.max_mutations = 255;
    walk.parent = root;
    walk.public_key = glyph::scorer::fixtures::kProviderPublicKey;
    walk.nonce = nonce;
    walk.anchor_tick_digest = glyph::scorer::fixtures::kProviderAnchorDigest;
    walk.deadline = glyph::scorer::Deadline::after_ms(1);
    const auto refused = glyph::scorer::score_walk(*context, walk);
    CHECK(refused.status == glyph::scorer::ScoreStatus::DeadlineExceeded);
}

void test_production_walk() {
    const auto context = shared_context();
    const auto targets = provider_targets();
    glyph::scorer::TaskDescriptor task = provider_task(targets);
    const auto root = glyph::scorer::derive_root_ann(
        *context, glyph::scorer::fixtures::kProviderPublicKey);

    glyph::scorer::ScoreRequest request;
    request.task = task;
    request.parent = root;
    request.public_key = glyph::scorer::fixtures::kProviderPublicKey;
    request.nonce = {};
    request.nonce[0] = 1;
    request.nonce[1] = 0x21;  // L = 1, wiring mode
    request.nonce[2] = 0;
    request.anchor_tick_digest = glyph::scorer::fixtures::kProviderAnchorDigest;
    request.expected_task_hash = glyph::scorer::fixtures::kProviderTaskHash;
    request.parent_shift = 0;

    const auto result = glyph::scorer::score_ant(*context, request);
    CHECK(result.status == glyph::scorer::ScoreStatus::Scored);
    CHECK_EQ(result.score, glyph::scorer::fixtures::kProviderScore);
    CHECK_EQ(result.shift, glyph::scorer::fixtures::kProviderShift);
    CHECK_EQ(result.ranking_key, glyph::scorer::fixtures::kProviderRankingKey);
    CHECK_EQ(result.parent_error, 5884U);
    CHECK_EQ(result.parent_shift, 0U);
    CHECK_EQ(glyph_scorer_improves_parent(result.score, result.shift,
                                          result.parent_error, result.parent_shift),
             1);

    if (std::getenv("GLYPH_SCORER_SLOW_TESTS") != nullptr &&
        glyph::scorer::core_bridge::backend_available(
            glyph::scorer::core_bridge::Backend::Avx2)) {
        std::array<std::uint8_t, glyph::scorer::kAnnBytes> ann_bytes{};
        glyph::scorer::encode_ann(root, ann_bytes);
        const auto rolling = glyph::scorer::core_bridge::score_with_backend(
            glyph::scorer::core_bridge::Backend::Avx2, context->pool().bytes(),
            context->control_index(), context->output_index(), ann_bytes.data(),
            targets.data(), static_cast<std::uint32_t>(targets.size()),
            task.shift_limit, 0,
            glyph::scorer::fixtures::kProviderPublicKey.data(), request.nonce.data(),
            glyph::scorer::fixtures::kProviderAnchorDigest.data(),
            glyph::scorer::Deadline::none());
        CHECK(rolling.ok);
        CHECK_EQ(rolling.error, result.score);
        CHECK_EQ(rolling.shift, result.shift);
        CHECK_EQ(rolling.parent_error, result.parent_error);
        CHECK_EQ(rolling.parent_shift, result.parent_shift);

        if (std::getenv("GLYPH_SCORER_SLOW_TESTS") != nullptr) {
            const auto legacy = glyph::scorer::core_bridge::score_legacy_avx2(
                context->pool().bytes(), context->control_index(),
                context->output_index(), ann_bytes.data(), targets.data(),
                static_cast<std::uint32_t>(targets.size()), task.shift_limit, 0,
                glyph::scorer::fixtures::kProviderPublicKey.data(),
                request.nonce.data(),
                glyph::scorer::fixtures::kProviderAnchorDigest.data(),
                glyph::scorer::Deadline::none());
            CHECK(legacy.ok);
            CHECK_EQ(legacy.error, result.score);
            CHECK_EQ(legacy.shift, result.shift);
            CHECK_EQ(legacy.parent_error, result.parent_error);
            CHECK_EQ(legacy.parent_shift, result.parent_shift);
        }
    }
}

void test_production_scalar_equivalence() {
    if (std::getenv("GLYPH_SCORER_SLOW_TESTS") == nullptr) {
        std::fprintf(stderr,
                     "skip production scalar equivalence (set GLYPH_SCORER_SLOW_TESTS=1)\n");
        return;
    }
    const auto context = shared_context();
    const auto targets = provider_targets();
    glyph::scorer::TaskDescriptor task = provider_task(targets);
    const auto root = glyph::scorer::derive_root_ann(
        *context, glyph::scorer::fixtures::kProviderPublicKey);

    glyph::scorer::WalkRequest walk;
    walk.backend = glyph::scorer::WalkBackend::Scalar;
    walk.targets = targets;
    walk.shift_limit = task.shift_limit;
    walk.max_mutations = task.max_mutations;
    walk.parent = root;
    walk.parent_shift = 0;
    walk.public_key = glyph::scorer::fixtures::kProviderPublicKey;
    walk.nonce[0] = 1;
    walk.nonce[1] = 0x21;
    walk.anchor_tick_digest = glyph::scorer::fixtures::kProviderAnchorDigest;

    const auto scalar = glyph::scorer::score_walk(*context, walk);
    CHECK(scalar.status == glyph::scorer::ScoreStatus::Scored);
    CHECK_EQ(scalar.score, glyph::scorer::fixtures::kProviderScore);
    CHECK_EQ(scalar.shift, glyph::scorer::fixtures::kProviderShift);
    CHECK_EQ(scalar.parent_error, 5884U);
    CHECK_EQ(scalar.parent_shift, 0U);

    walk.backend = glyph::scorer::WalkBackend::Auto;
    const auto accelerated = glyph::scorer::score_walk(*context, walk);
    CHECK_EQ(accelerated.score, scalar.score);
    CHECK_EQ(accelerated.shift, scalar.shift);
    CHECK_EQ(accelerated.ranking_key, scalar.ranking_key);
    CHECK_EQ(accelerated.parent_error, scalar.parent_error);
    CHECK_EQ(accelerated.parent_shift, scalar.parent_shift);
}

void write_score_item(glyph::scorer::msgpack::Writer& writer, std::string_view request_id,
                      const glyph::scorer::TaskDescriptor& task,
                      const std::array<std::uint8_t, 32>& task_hash,
                      const std::array<std::uint8_t, 32>& nonce,
                      std::span<const std::uint8_t> ann) {
    writer.map_header(7);
    writer.str("schema");
    writer.uint(1);
    writer.str("request_id");
    writer.str(request_id);
    writer.str("algorithm");
    writer.str("bpp9000");
    writer.str("task");
    writer.map_header(8);
    writer.str("task_id");
    writer.str(task.task_id);
    writer.str("task_hash");
    writer.bin(task_hash);
    writer.str("epoch");
    writer.uint(task.epoch);
    writer.str("mining_seed");
    writer.bin(task.mining_seed);
    writer.str("anchor_tick_digest");
    writer.bin(task.anchor_tick_digest);
    writer.str("shift_limit");
    writer.uint(task.shift_limit);
    writer.str("max_mutations");
    writer.uint(task.max_mutations);
    writer.str("targets");
    writer.bin(task.targets);
    writer.str("parent");
    writer.map_header(2);
    writer.str("ann");
    writer.bin(ann);
    writer.str("shift");
    writer.uint(0);
    writer.str("public_key");
    writer.bin(glyph::scorer::fixtures::kProviderPublicKey);
    writer.str("nonce");
    writer.bin(nonce);
}

bool response_uint(const glyph::scorer::msgpack::Value& result, std::string_view key,
                   std::uint32_t& out) {
    bool duplicate = false;
    const auto* value = glyph::scorer::msgpack::find(result, key, duplicate);
    if (duplicate || value == nullptr ||
        value->type != glyph::scorer::msgpack::Type::UInt ||
        value->uint_value > 0xFFFFFFFFULL) {
        return false;
    }
    out = static_cast<std::uint32_t>(value->uint_value);
    return true;
}

std::string response_status(const glyph::scorer::msgpack::Value& result) {
    bool duplicate = false;
    const auto* status = glyph::scorer::msgpack::find(result, "status", duplicate);
    if (duplicate || status == nullptr ||
        status->type != glyph::scorer::msgpack::Type::Str) {
        return {};
    }
    return std::string(status->str);
}

void test_http_contract() {
    using glyph::scorer::http::ScoreService;
    using glyph::scorer::msgpack::Writer;

    const auto targets = provider_targets();
    const auto task = provider_task(targets);
    const auto root = glyph::scorer::derive_root_ann(
        *shared_context(), glyph::scorer::fixtures::kProviderPublicKey);
    std::array<std::uint8_t, glyph::scorer::kAnnBytes> ann_bytes{};
    glyph::scorer::encode_ann(root, ann_bytes);

    std::array<std::uint8_t, 32> nonce{};
    nonce[0] = 1;
    nonce[1] = 0x02;  // L = 2, mode 0: non-canonical, so this never starts a walk
    nonce[2] = 0;

    ScoreService service({});

    // Health and readiness.
    {
        const auto response = service.handle_request("GET", "/healthz", {}, {});
        CHECK_EQ(response.status, 200);
        const std::string body(response.body.begin(), response.body.end());
        CHECK(body.find("\"status\":\"ok\"") != std::string::npos);
        CHECK(body.find("\"scorer_version\":\"") != std::string::npos);
    }
    {
        const auto response = service.handle_request("GET", "/readyz", {}, {});
        CHECK_EQ(response.status, 200);
        const std::string body(response.body.begin(), response.body.end());
        CHECK(body.find("\"status\":\"ready\"") != std::string::npos);
    }
    {
        const auto response = service.handle_request("GET", "/metrics", {}, {});
        CHECK_EQ(response.status, 200);
        const std::string body(response.body.begin(), response.body.end());
        CHECK(body.find("scorer_build_info") != std::string::npos);
        CHECK(body.find("algorithm=\"bpp9000\"") != std::string::npos);
    }

    // Validate-nonce endpoint.
    {
        std::vector<std::uint8_t> body;
        Writer writer(body);
        writer.map_header(5);
        writer.str("schema");
        writer.uint(1);
        writer.str("request_id");
        writer.str("nonce-1");
        writer.str("nonce");
        std::array<std::uint8_t, 32> good{};
        good[0] = 1;
        good[1] = 0x21;
        good[2] = 0;
        writer.bin(good);
        writer.str("mode");
        writer.str("ant");
        writer.str("max_mutations");
        writer.uint(255);
        const auto response = service.handle_request(
            "POST", "/v1/validate-nonce", "application/x-msgpack", body);
        CHECK_EQ(response.status, 200);
        glyph::scorer::msgpack::Value value;
        glyph::scorer::msgpack::ParseError error;
        CHECK(glyph::scorer::msgpack::parse(response.body, value, error));
        bool duplicate = false;
        const auto* valid = glyph::scorer::msgpack::find(value, "valid", duplicate);
        CHECK(valid != nullptr && valid->type == glyph::scorer::msgpack::Type::Bool);
        CHECK(valid != nullptr && valid->boolean);
    }

    // Full score request with a non-canonical nonce: contract status 200,
    // status invalid_nonce, no numeric fields.
    {
        std::vector<std::uint8_t> body;
        Writer writer(body);
        write_score_item(writer, "req-invalid-nonce", task, glyph::scorer::fixtures::kProviderTaskHash,
                         nonce, ann_bytes);
        const auto response = service.handle_request(
            "POST", "/v1/score", "application/x-msgpack", body);
        CHECK_EQ(response.status, 200);
        glyph::scorer::msgpack::Value value;
        glyph::scorer::msgpack::ParseError error;
        CHECK(glyph::scorer::msgpack::parse(response.body, value, error));
        CHECK(response_status(value) == "invalid_nonce");
    }

    // Valid score through HTTP: status scored, with the parent rating on the
    // same data. This is the depth-gate input the pool consumes.
    {
        std::array<std::uint8_t, 32> good_nonce{};
        good_nonce[0] = 1;
        good_nonce[1] = 0x21;  // L = 1, wiring mode
        good_nonce[2] = 0;
        std::vector<std::uint8_t> body;
        Writer writer(body);
        write_score_item(writer, "req-scored", task,
                         glyph::scorer::fixtures::kProviderTaskHash, good_nonce,
                         ann_bytes);
        const auto response = service.handle_request(
            "POST", "/v1/score", "application/x-msgpack", body);
        CHECK_EQ(response.status, 200);
        glyph::scorer::msgpack::Value value;
        glyph::scorer::msgpack::ParseError error;
        CHECK(glyph::scorer::msgpack::parse(response.body, value, error));
        CHECK(response_status(value) == "scored");
        std::uint32_t score = 0, shift = 0, ranking = 0, parent_error = 0,
                      parent_shift = 0;
        CHECK(response_uint(value, "score", score));
        CHECK(response_uint(value, "shift", shift));
        CHECK(response_uint(value, "ranking_key", ranking));
        CHECK(response_uint(value, "parent_error", parent_error));
        CHECK(response_uint(value, "parent_shift", parent_shift));
        CHECK_EQ(score, glyph::scorer::fixtures::kProviderScore);
        CHECK_EQ(shift, glyph::scorer::fixtures::kProviderShift);
        CHECK_EQ(ranking, glyph::scorer::fixtures::kProviderRankingKey);
        CHECK_EQ(parent_error, 5884U);
        CHECK_EQ(parent_shift, 0U);
    }

    // Wrong task hash: fail closed with task_hash_mismatch.
    {
        std::array<std::uint8_t, 32> bad_hash = glyph::scorer::fixtures::kProviderTaskHash;
        bad_hash[0] ^= 0xFF;
        std::vector<std::uint8_t> body;
        Writer writer(body);
        write_score_item(writer, "req-bad-hash", task, bad_hash, nonce, ann_bytes);
        const auto response = service.handle_request(
            "POST", "/v1/score", "application/x-msgpack", body);
        CHECK_EQ(response.status, 200);
        glyph::scorer::msgpack::Value value;
        glyph::scorer::msgpack::ParseError error;
        CHECK(glyph::scorer::msgpack::parse(response.body, value, error));
        CHECK(response_status(value) == "task_hash_mismatch");
    }

    // Wrong ANN length: invalid_ann verdict, not a transport failure.
    {
        std::vector<std::uint8_t> short_ann(ann_bytes.begin(), ann_bytes.end() - 1);
        std::vector<std::uint8_t> body;
        Writer writer(body);
        write_score_item(writer, "req-bad-ann", task,
                         glyph::scorer::fixtures::kProviderTaskHash, nonce, short_ann);
        const auto response = service.handle_request(
            "POST", "/v1/score", "application/x-msgpack", body);
        CHECK_EQ(response.status, 200);
        glyph::scorer::msgpack::Value value;
        glyph::scorer::msgpack::ParseError error;
        CHECK(glyph::scorer::msgpack::parse(response.body, value, error));
        CHECK(response_status(value) == "invalid_ann");
    }

    // Envelope failure: missing algorithm is a 400 invalid_request.
    {
        std::vector<std::uint8_t> body;
        Writer writer(body);
        writer.map_header(2);
        writer.str("schema");
        writer.uint(1);
        writer.str("request_id");
        writer.str("req-missing");
        const auto response = service.handle_request(
            "POST", "/v1/score", "application/x-msgpack", body);
        CHECK_EQ(response.status, 400);
    }

    // Wrong media type.
    {
        const auto response = service.handle_request(
            "POST", "/v1/score", "application/json",
            std::span<const std::uint8_t>{});
        CHECK_EQ(response.status, 415);
    }

    // Batch: two items, results in input order.
    {
        std::array<std::uint8_t, 32> bad_hash = glyph::scorer::fixtures::kProviderTaskHash;
        bad_hash[1] ^= 0xFF;
        std::vector<std::uint8_t> body;
        Writer writer(body);
        writer.map_header(2);
        writer.str("schema");
        writer.uint(1);
        writer.str("requests");
        writer.array_header(2);
        write_score_item(writer, "batch-a", task,
                         glyph::scorer::fixtures::kProviderTaskHash, nonce, ann_bytes);
        write_score_item(writer, "batch-b", task, bad_hash, nonce, ann_bytes);
        const auto response = service.handle_request(
            "POST", "/v1/score-batch", "application/x-msgpack", body);
        CHECK_EQ(response.status, 200);
        glyph::scorer::msgpack::Value value;
        glyph::scorer::msgpack::ParseError error;
        CHECK(glyph::scorer::msgpack::parse(response.body, value, error));
        bool duplicate = false;
        const auto* results = glyph::scorer::msgpack::find(value, "results", duplicate);
        CHECK(results != nullptr && results->type == glyph::scorer::msgpack::Type::Array);
        CHECK(results != nullptr && results->array.size() == 2);
        if (results != nullptr && results->array.size() == 2) {
            CHECK(response_status(results->array[0]) == "invalid_nonce");
            CHECK(response_status(results->array[1]) == "task_hash_mismatch");
        }
    }
}

void test_c_abi_basics() {
    CHECK_EQ(glyph_scorer_abi_version(), 2U);
    CHECK(std::strncmp(glyph_scorer_version(), "glyph-scorer ", 13) == 0);
    CHECK(glyph_scorer_cpu_backend() != nullptr);
    CHECK((glyph_scorer_cpu_feature_mask() & 1U) != 0);  // scalar always present
    CHECK(glyph::scorer::available_backend_mask() != 0);
    // The feature mask reports hardware/compiled capability, not the diagnostic
    // GLYPH_SCORER_FORCE_BACKEND selection; CI runs this under every forced path.
    CHECK_EQ((glyph_scorer_cpu_feature_mask() & 2U) != 0,
             glyph::scorer::core_bridge::backend_available(
                 glyph::scorer::core_bridge::Backend::Avx2));
    CHECK_EQ((glyph_scorer_cpu_feature_mask() & 4U) != 0,
             glyph::scorer::core_bridge::backend_available(
                 glyph::scorer::core_bridge::Backend::Avx512));
    CHECK(std::strcmp(glyph_scorer_strerror(GLYPH_SCORER_OK), "ok") == 0);

    std::array<std::uint8_t, 32> nonce{};
    nonce[0] = 1;
    nonce[1] = 0x21;
    nonce[2] = 0;
    std::uint32_t changes = 0;
    std::uint32_t budget = 0;
    char error[256] = {};
    CHECK_EQ(glyph_scorer_validate_nonce(nonce.data(), 32, 1, 255, &changes, &budget,
                                         error, sizeof(error)),
             0);
    CHECK_EQ(changes, 1U);
    CHECK_EQ(budget, 0U);

    nonce[1] = 0x02;
    CHECK_EQ(glyph_scorer_validate_nonce(nonce.data(), 32, 1, 255, &changes, &budget,
                                         error, sizeof(error)),
             GLYPH_SCORER_ERR_NONCE);

    std::vector<std::uint8_t> targets(8766);
    for (std::size_t i = 0; i < targets.size(); ++i) {
        targets[i] = static_cast<std::uint8_t>((i * 7 + 3) % 3);
    }
    std::array<std::uint8_t, 32> hash{};
    CHECK_EQ(glyph_task_hash("epoch-243", 9, 243,
                             glyph::scorer::fixtures::kProviderSpectrumDigest.data(),
                             glyph::scorer::fixtures::kProviderAnchorDigest.data(), 6, 255,
                             targets.data(), targets.size(), hash.data(), error,
                             sizeof(error)),
             0);
    const auto expected =
        from_hex("187e152d9404cc7e443b921529034b16c95e5f7d27e08e78d214744564369dad");
    CHECK(std::memcmp(hash.data(), expected.data(), 32) == 0);

    CHECK_EQ(glyph_scorer_validate_ann(nullptr, 0, error, sizeof(error)),
             GLYPH_SCORER_ERR_ARGUMENT);

    CHECK((glyph_scorer_capabilities() & GLYPH_SCORER_BACKEND_CPU) != 0);
    uint32_t selected = 0;
    CHECK_EQ(glyph_scorer_select_backend(GLYPH_SCORER_BACKEND_CPU, &selected, error,
                                         sizeof(error)),
             0);
    CHECK_EQ(selected, GLYPH_SCORER_BACKEND_CPU);
    if ((glyph_scorer_capabilities() & GLYPH_SCORER_BACKEND_GPU) == 0) {
        CHECK_EQ(glyph_scorer_select_backend(GLYPH_SCORER_BACKEND_GPU, &selected, error,
                                             sizeof(error)),
                 GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE);
        CHECK_EQ(glyph_scorer_select_backend(GLYPH_SCORER_BACKEND_CPU |
                                                 GLYPH_SCORER_BACKEND_GPU,
                                             &selected, error, sizeof(error)),
                 GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE);
    } else {
        CHECK_EQ(glyph_scorer_select_backend(GLYPH_SCORER_BACKEND_GPU, &selected, error,
                                             sizeof(error)),
                 0);
        CHECK_EQ(selected, GLYPH_SCORER_BACKEND_GPU);
    }

    // GPU backend boundary is explicit and never faked.
    std::uint32_t score = 1;
    std::uint32_t shift = 1;
    std::uint32_t ranking = 1;
    CHECK_EQ(glyph::scorer::core_bridge::Result{}.parent_error, 0xFFFFFFFFU);
    CHECK_EQ(glyph::scorer::ScoreResult{}.parent_error, 0xFFFFFFFFU);
    CHECK_EQ(glyph_scorer_improves_parent(10, 0, 20, 0), 1);
    CHECK_EQ(glyph_scorer_improves_parent(20, 0, 20, 0), 0);
    CHECK_EQ(glyph_scorer_improves_parent(10, 1, 20, 0), 1);
    CHECK_EQ(glyph_scorer_improves_parent(10, 0, 20, 1), 0);
    CHECK_EQ(glyph_scorer_improves_parent(10, 0, 0xFFFFFFFFU, 0), 0);
#if defined(GLYPH_SCORER_ENABLE_CUDA)
    // A CUDA build has the GPU entry point compiled in; without a context it
    // must still fail closed instead of fabricating a score.
    CHECK_EQ(glyph_score_backend(GLYPH_SCORER_BACKEND_GPU, targets.data(),
                                 targets.size(), 6, targets.data(), 34816, 0,
                                 glyph::scorer::fixtures::kProviderPublicKey.data(),
                                 nonce.data(),
                                 glyph::scorer::fixtures::kProviderAnchorDigest.data(),
                                 4350, &score, &shift, &ranking, error,
                                 sizeof(error)),
             GLYPH_SCORER_ERR_NO_CONTEXT);
#else
    CHECK_EQ(glyph_score_backend(GLYPH_SCORER_BACKEND_GPU, targets.data(),
                                 targets.size(), 6, targets.data(), 34816, 0,
                                 glyph::scorer::fixtures::kProviderPublicKey.data(),
                                 nonce.data(),
                                 glyph::scorer::fixtures::kProviderAnchorDigest.data(),
                                 4350, &score, &shift, &ranking, error,
                                 sizeof(error)),
             GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE);
#endif
    CHECK_EQ(score, 0U);
    CHECK_EQ(shift, 0U);
    CHECK_EQ(ranking, 0U);
    // No active context in this process: the primitive must fail closed.
    score = 1;
    shift = 1;
    ranking = 1;
    CHECK_EQ(glyph_score(targets.data(), targets.size(), 6, targets.data(), 34816, 0,
                         glyph::scorer::fixtures::kProviderPublicKey.data(), nonce.data(),
                         glyph::scorer::fixtures::kProviderAnchorDigest.data(), 4350,
                         &score, &shift, &ranking, error, sizeof(error)),
             GLYPH_SCORER_ERR_NO_CONTEXT);
    CHECK_EQ(score, 0U);
    CHECK(error[0] != '\0');
}

}  // namespace

int test_craft_vectors(const glyph::scorer::Context& context);
int test_neuron_endpoints(const glyph::scorer::Context& context);
int test_cuda_cache_policy();
int test_cuda_cache_equivalence();

int main() {
    test_sha256();
    test_k12();
    test_nonce_rules();
    test_ann_rules();
    test_task_hash();
    test_root_vector();
    test_tiny_walk();
    test_jammed_control_timeout();
    test_core_jammed_control_sentinel();
    test_core_deadline();
    test_rolling_advance_matches_reference();
    test_rolling_error_stop_differential();
    test_production_walk();
    test_high_acceptance_worst_shift();
    test_production_scalar_equivalence();
    test_http_contract();
    test_c_abi_basics();
    g_failures += test_craft_vectors(*shared_context());
    g_failures += test_neuron_endpoints(*shared_context());
    g_failures += test_cuda_cache_policy();
    g_failures += test_cuda_cache_equivalence();

    std::printf("checks=%d failures=%d\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
