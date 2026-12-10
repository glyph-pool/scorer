// Shared implementation for one ISA-specific translation unit.
// The including file defines GLYPH_CORE_NAMESPACE and, for the AVX2 TU,
// GLYPH_CORE_ROLLING. Runtime CPU checks live in core_bridge.cpp, which is
// compiled without ISA flags, so no ISA-specific instruction can execute
// before the check.

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "core_bridge.hpp"
#include "glyph/scorer/deadline.hpp"
#include "src/mining/score_bpp9000.h"

namespace glyph::scorer::core_bridge::GLYPH_CORE_NAMESPACE {

namespace {

using Params = GLYPH_CORE_ENGINE_NAMESPACE::Bpp9000Params<
    18, 1, 8928, 8760, 100000, 3, 1024, 1000, 4350, 168>;
using Engine = GLYPH_CORE_ENGINE_NAMESPACE::ScoreBpp9000<Params>;
using Rating = GLYPH_CORE_ENGINE_NAMESPACE::Rating;

Engine& thread_engine() {
    static thread_local Engine engine;
    static thread_local bool initialized = false;
    if (!initialized) {
        setMem(&engine, sizeof(engine), 0);
        engine.initMemory();
        initialized = true;
    }
    return engine;
}

#if defined(GLYPH_CORE_ROLLING)
constexpr std::uint64_t kMaxChanges =
    GLYPH_CORE_ENGINE_NAMESPACE::BPP9000_MAX_CHANGES_PER_STEP;

// One replay from tick 0, sliding the graded frame while it is mastered. This
// is the core AVX-512 advanceShift/ring algorithm applied to the AVX2 tick.
// It is exactly equivalent to the legacy score()-per-frame loop because each
// score() replays the same network from tick 0, so the emit stream does not
// depend on the shift. Grading in the same replay removes one replay per frame
// that the network masters, which is the whole cost of the legacy path.
Rating rolling_advance(Engine& engine, const Deadline& deadline,
                       bool& deadline_hit) noexcept {
    if (deadline.expired()) {
        deadline_hit = true;
        return Rating::worst();
    }
    const std::uint64_t frame0 = engine.shift;
    engine.startTicks();

    std::array<std::uint8_t, static_cast<std::size_t>(Engine::windowWidth)> ring{};
    std::uint64_t ticks = 0;
    std::uint64_t emit_count = 0;
    std::uint32_t window_sum = 0;

    for (;;) {
        ++ticks;
        if (ticks >= Engine::maxNumberOfTicks) {
            return Rating{Rating::INVALID_ERROR, static_cast<std::uint32_t>(engine.shift)};
        }
        if ((ticks & 0x3FFU) == 0 && deadline.expired()) {
            deadline_hit = true;
            return Rating::worst();
        }

        engine.tick();

        if (engine.tritOf(engine.controlIndex) == Engine::TRIT_UNKNOWN) continue;

        const std::uint64_t abs_index = emit_count++;
        if (abs_index < frame0) continue;

        const std::uint64_t rel = abs_index - frame0;
        const std::size_t slot = static_cast<std::size_t>(rel % Engine::windowWidth);
        if (rel >= Engine::windowWidth) {
            window_sum -= ring[slot];
        }
        const std::uint8_t wrong =
            (engine.tritOf(engine.outputIndex) != engine.targetOutputs[abs_index])
                ? std::uint8_t{1}
                : std::uint8_t{0};
        ring[slot] = wrong;
        window_sum += wrong;

        if (rel + 1 >= Engine::windowWidth) {
            const std::uint64_t frame = frame0 + (rel + 1 - Engine::windowWidth);
            engine.shift = frame;
            if (!(window_sum <= Engine::advanceThreshold && frame < engine.shiftLimit)) {
                return Rating{window_sum, static_cast<std::uint32_t>(frame)};
            }
            engine.shift = frame + 1;
        }
    }
}

Rating compute_rolling(Engine& engine, std::uint32_t L, std::uint64_t K,
                       std::uint8_t mode, const Deadline& deadline,
                       bool& deadline_hit) noexcept {
    engine.activeMode = mode;
    Rating cur = rolling_advance(engine, deadline, deadline_hit);
    if (deadline_hit) return Rating::worst();
    Rating best = cur;
    engine.parentRating = cur;
    engine.snapshotBest();

    for (std::uint64_t s = 0; s < Engine::numberOfMutations; ++s) {
        if (deadline.expired()) {
            deadline_hit = true;
            return Rating::worst();
        }
        engine.snapshotPrev();
        const std::uint64_t prev_shift = engine.shift;

        for (std::uint32_t i = 0; i < L; ++i) {
            engine.mutate(mode, engine.mutationSeed[s * kMaxChanges + i]);
        }

        const Rating r = rolling_advance(engine, deadline, deadline_hit);
        if (deadline_hit) return Rating::worst();

        if (s < K) {
            if (r.isValid() && r.errorWorseOrEqual(cur)) {
                cur = r;
            } else {
                engine.rollbackPrev();
                engine.shift = prev_shift;
            }
        } else {
            if (r.isValid() && r.isNotWorseThan(cur)) {
                cur = r;
            } else {
                engine.rollbackPrev();
                engine.shift = prev_shift;
            }
            if (cur.isValid() && cur.isNotWorseThan(best)) {
                best = cur;
                engine.snapshotBest();
            }
        }
    }

    engine.shift = best.shift;
    return best;
}

Rating score_parent_rolling(Engine& engine, const Engine::ANN& parent,
                            std::uint64_t parent_shift,
                            const std::uint8_t* public_key,
                            const std::uint8_t* nonce,
                            const std::uint8_t* anchor_tick_digest,
                            const std::uint8_t* pool, std::uint64_t limit,
                            const Deadline& deadline, bool& deadline_hit) noexcept {
    engine.parentRating = Rating::worst();
    if (!Engine::isCanonicalAntNonce(nonce) || limit > Engine::shiftCap ||
        parent_shift > limit) {
        return Rating::worst();
    }
    engine.shiftLimit = limit;

    engine.expand(parent);
    if (!engine.validateTopology()) return Rating::worst();
    engine.deriveMutationSeeds(public_key, nonce, anchor_tick_digest, pool);

    const std::uint32_t L = Engine::changesPerStep(nonce);
    const std::uint64_t K = nonce[2];
    const std::uint8_t mode = Engine::modeOf(nonce);

    engine.shift = parent_shift;
    return compute_rolling(engine, L, K, mode, deadline, deadline_hit);
}
// Old frame-by-frame path, retained as a differential oracle and benchmark
// baseline. It calls the vendored core's computeScoreFromParent(), which
// replays score() for every candidate frame.
Result score_legacy_impl(const std::uint8_t* pool, std::uint32_t control_index,
                         std::uint32_t output_index, const std::uint8_t* parent_ann,
                         const std::uint8_t* targets, std::uint32_t targets_len,
                         std::uint32_t shift_limit, std::uint32_t parent_shift,
                         const std::uint8_t* public_key, const std::uint8_t* nonce,
                         const std::uint8_t* anchor_tick_digest,
                         const Deadline& deadline) noexcept {
    (void)deadline;
    Engine& engine = thread_engine();
    engine.controlIndex = control_index;
    engine.outputIndex = output_index;
    if (!engine.loadTaskTargets(targets, targets_len)) return Result{};

    Engine::ANN parent;
    std::memcpy(&parent, parent_ann, sizeof(parent));
    const Rating rating = engine.computeScoreFromParent(
        parent, parent_shift, public_key, nonce, anchor_tick_digest, pool,
        shift_limit);
    Result result;
    if (!rating.isValid()) return result;
    result.ok = true;
    result.error = rating.error;
    result.shift = rating.shift;
    if (engine.parentRating.isValid()) {
        result.parent_error = engine.parentRating.error;
        result.parent_shift = engine.parentRating.shift;
    }
    return result;
}

#endif  // GLYPH_CORE_ROLLING

}  // namespace

#if defined(GLYPH_CORE_ROLLING)
Result score_legacy(const std::uint8_t* pool, std::uint32_t control_index,
                    std::uint32_t output_index, const std::uint8_t* parent_ann,
                    const std::uint8_t* targets, std::uint32_t targets_len,
                    std::uint32_t shift_limit, std::uint32_t parent_shift,
                    const std::uint8_t* public_key, const std::uint8_t* nonce,
                    const std::uint8_t* anchor_tick_digest,
                    const Deadline& deadline) noexcept {
    return score_legacy_impl(pool, control_index, output_index, parent_ann, targets,
                             targets_len, shift_limit, parent_shift, public_key, nonce,
                             anchor_tick_digest, deadline);
}
#endif

Result score(const std::uint8_t* pool, std::uint32_t control_index,
             std::uint32_t output_index, const std::uint8_t* parent_ann,
             const std::uint8_t* targets, std::uint32_t targets_len,
             std::uint32_t shift_limit, std::uint32_t parent_shift,
             const std::uint8_t* public_key, const std::uint8_t* nonce,
             const std::uint8_t* anchor_tick_digest,
             const Deadline& deadline) noexcept {
    Engine& engine = thread_engine();
    engine.controlIndex = control_index;
    engine.outputIndex = output_index;

    if (!engine.loadTaskTargets(targets, targets_len)) {
        return Result{};
    }

    Engine::ANN parent;
    static_assert(sizeof(parent) == 34816, "core ANN must match the canonical layout");
    std::memcpy(&parent, parent_ann, sizeof(parent));

    bool deadline_hit = false;
    Rating rating;
#if defined(GLYPH_CORE_ROLLING)
    rating = score_parent_rolling(engine, parent, parent_shift, public_key, nonce,
                                  anchor_tick_digest, pool, shift_limit, deadline,
                                  deadline_hit);
#else
    (void)deadline;
    rating = engine.computeScoreFromParent(parent, parent_shift, public_key, nonce,
                                           anchor_tick_digest, pool, shift_limit);
#endif

    Result result;
    result.deadline_hit = deadline_hit;
    if (!rating.isValid()) return result;

    result.ok = true;
    result.error = rating.error;
    result.shift = rating.shift;
    // Parent defaults to core's invalid sentinel; never 0/0 for "unrated".
    if (engine.parentRating.isValid()) {
        result.parent_error = engine.parentRating.error;
        result.parent_shift = engine.parentRating.shift;
    }
    return result;
}

}  // namespace glyph::scorer::core_bridge::GLYPH_CORE_NAMESPACE
