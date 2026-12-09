#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>

#include "glyph/scorer/ann.hpp"
#include "glyph/scorer/context.hpp"
#include "glyph/scorer/deadline.hpp"
#include "glyph/scorer/rating.hpp"
#include "glyph/scorer/task.hpp"

namespace glyph::scorer {

enum class ScoreStatus {
    Scored = 0,
    InvalidNonce,
    TaskHashMismatch,
    InvalidTask,
    InvalidAnn,
    InvalidParentShift,
    WalkTimeout,
    DeadlineExceeded,
    Internal,
};

[[nodiscard]] const char* score_status_name(ScoreStatus status) noexcept;

struct ScoreRequest {
    TaskDescriptor task;
    Ann parent;
    std::array<std::uint8_t, 32> public_key{};
    std::array<std::uint8_t, 32> nonce{};
    std::array<std::uint8_t, 32> anchor_tick_digest{};
    std::array<std::uint8_t, 32> expected_task_hash{};
    std::uint32_t parent_shift = 0;
    Deadline deadline = Deadline::none();
};

struct ScoreResult {
    ScoreStatus status = ScoreStatus::Internal;
    std::uint32_t score = 0;
    std::uint32_t shift = 0;
    std::uint32_t ranking_key = 0;
    // Parent's rating on the child's task frames, before mutation. This is the
    // pool's depth gate input: child must clear the floor and be strictly
    // better than this rating on the same data.
    std::uint32_t parent_error = Rating::kInvalidError;
    std::uint32_t parent_shift = 0;
    std::string message;
};

// Full fail-closed ant-colony scoring path: descriptor validation, canonical
// task-hash comparison, ANN validation, nonce validation, parent-shift check,
// then the deterministic walk. The context must have been created from
// task.mining_seed.
[[nodiscard]] ScoreResult score_ant(const Context& context, const ScoreRequest& request);

// Task-hash-free walk primitive. Validates targets, ANN, nonce, and shifts, but
// does not bind a task descriptor. The HTTP service and glyph_score_task use
// the full path; this exists for the low-level C ABI primitive.
enum class WalkBackend {
    Auto = 0,  // core SIMD when available, scalar fallback
    Scalar,    // force the scalar reference engine (tests/benchmarks)
};

struct WalkRequest {
    WalkBackend backend = WalkBackend::Auto;
    std::span<const std::uint8_t> targets;
    std::uint32_t shift_limit = 0;
    std::uint32_t max_mutations = kProviderMaxMutations;
    Ann parent;
    std::uint32_t parent_shift = 0;
    std::array<std::uint8_t, 32> public_key{};
    std::array<std::uint8_t, 32> nonce{};
    std::array<std::uint8_t, 32> anchor_tick_digest{};
    Deadline deadline = Deadline::none();
};

[[nodiscard]] ScoreResult score_walk(const Context& context, const WalkRequest& request);

// Derives the identity root ANN from a public key and the context's mining seed.
[[nodiscard]] Ann derive_root_ann(const Context& context,
                                  const std::array<std::uint8_t, 32>& public_key);

}  // namespace glyph::scorer
