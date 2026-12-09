// Shared implementation for one ISA-specific translation unit.
// The including file defines GLYPH_CORE_NAMESPACE. Runtime CPU checks live in
// core_bridge.cpp, which is compiled without ISA flags, so no ISA-specific
// instruction can execute before the check.

#include <cstdint>
#include <cstring>

#include "core_bridge.hpp"
#include "src/mining/score_bpp9000.h"

namespace glyph::scorer::core_bridge::GLYPH_CORE_NAMESPACE {

namespace {

using Params = GLYPH_CORE_ENGINE_NAMESPACE::Bpp9000Params<
    18, 1, 8928, 8760, 100000, 3, 1024, 1000, 4350, 168>;
using Engine = GLYPH_CORE_ENGINE_NAMESPACE::ScoreBpp9000<Params>;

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

}  // namespace

Result score(const std::uint8_t* pool, std::uint32_t control_index,
             std::uint32_t output_index, const std::uint8_t* parent_ann,
             const std::uint8_t* targets, std::uint32_t targets_len,
             std::uint32_t shift_limit, std::uint32_t parent_shift,
             const std::uint8_t* public_key, const std::uint8_t* nonce,
             const std::uint8_t* anchor_tick_digest) noexcept {
    Engine& engine = thread_engine();
    engine.controlIndex = control_index;
    engine.outputIndex = output_index;

    if (!engine.loadTaskTargets(targets, targets_len)) {
        return Result{};
    }

    Engine::ANN parent;
    static_assert(sizeof(parent) == 34816, "core ANN must match the canonical layout");
    std::memcpy(&parent, parent_ann, sizeof(parent));

    const GLYPH_CORE_ENGINE_NAMESPACE::Rating rating =
        engine.computeScoreFromParent(
        parent, parent_shift, public_key, nonce, anchor_tick_digest, pool,
        shift_limit);
    if (!rating.isValid()) return Result{};
    Result result;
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
