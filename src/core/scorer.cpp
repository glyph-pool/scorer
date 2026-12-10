#include "glyph/scorer/scorer.hpp"

#include <cstring>

#include "glyph/scorer/detail/bpp9000.hpp"
#include "glyph/scorer/nonce.hpp"
#include "core_bridge.hpp"

namespace glyph::scorer {
namespace {

detail::ProductionEngine& thread_engine() {
    thread_local detail::ProductionEngine engine;
    return engine;
}

detail::ProductionBasicAnn to_basic(const Ann& ann) {
    detail::ProductionBasicAnn out;
    out.neighbor = ann.neighbor;
    out.initial = ann.initial;
    out.lut = ann.lut;
    return out;
}

Ann from_basic(const detail::ProductionBasicAnn& ann) {
    Ann out;
    out.neighbor = ann.neighbor;
    out.initial = ann.initial;
    out.lut = ann.lut;
    return out;
}

ScoreResult make_error(ScoreStatus status, std::string message) {
    ScoreResult result;
    result.status = status;
    result.message = std::move(message);
    return result;
}

}  // namespace

const char* score_status_name(ScoreStatus status) noexcept {
    switch (status) {
        case ScoreStatus::Scored: return "scored";
        case ScoreStatus::InvalidNonce: return "invalid_nonce";
        case ScoreStatus::TaskHashMismatch: return "task_hash_mismatch";
        case ScoreStatus::InvalidTask: return "invalid_task";
        case ScoreStatus::InvalidAnn: return "invalid_ann";
        case ScoreStatus::InvalidParentShift: return "invalid_parent_shift";
        case ScoreStatus::WalkTimeout: return "walk_timeout";
        case ScoreStatus::DeadlineExceeded: return "deadline_exceeded";
        case ScoreStatus::Internal: return "internal";
    }
    return "internal";
}

ScoreResult score_walk(const Context& context, const WalkRequest& request) {
    if (request.targets.size() > kMaxTargets) {
        return make_error(ScoreStatus::InvalidTask, "targets longer than the pinned sequence");
    }
    if (request.shift_limit > kShiftCap) {
        return make_error(ScoreStatus::InvalidTask, "shift_limit must be 0..168");
    }
    if (request.targets.size() != kWindowWidth + request.shift_limit) {
        return make_error(ScoreStatus::InvalidTask,
                          "targets must be exactly windowWidth + shift_limit bytes");
    }
    for (std::uint8_t v : request.targets) {
        if (v > 2) return make_error(ScoreStatus::InvalidTask, "targets contains a byte above 2");
    }
    if (request.max_mutations > kProviderMaxMutations) {
        return make_error(ScoreStatus::InvalidTask, "max_mutations must be 0..255");
    }

    const AnnError ann_error = validate_ann(request.parent);
    if (ann_error != AnnError::None) {
        return make_error(ScoreStatus::InvalidAnn, ann_error_message(ann_error));
    }

    if (request.parent_shift > kShiftCap) {
        return make_error(ScoreStatus::InvalidParentShift, "parent shift must be 0..168");
    }
    if (request.parent_shift > request.shift_limit) {
        return make_error(ScoreStatus::InvalidParentShift,
                          "parent shift exceeds the task shift_limit");
    }

    NonceInfo nonce_info{};
    const NonceError nonce_error =
        validate_nonce(request.nonce.data(), request.nonce.size(), NonceMode::Ant,
                       request.max_mutations, &nonce_info);
    if (nonce_error != NonceError::None) {
        return make_error(ScoreStatus::InvalidNonce, nonce_error_message(nonce_error));
    }

    if (request.backend == WalkBackend::Auto &&
        core_bridge::best_backend() != core_bridge::Backend::Unavailable) {
        if (request.deadline.expired()) {
            return make_error(ScoreStatus::DeadlineExceeded, "walk exceeded its deadline");
        }
        std::array<std::uint8_t, kAnnBytes> ann_bytes{};
        encode_ann(request.parent, ann_bytes);
        const core_bridge::Result core = core_bridge::score(
            context.pool().bytes(), context.control_index(), context.output_index(),
            ann_bytes.data(), request.targets.data(),
            static_cast<std::uint32_t>(request.targets.size()), request.shift_limit,
            request.parent_shift, request.public_key.data(), request.nonce.data(),
            request.anchor_tick_digest.data(), request.deadline);
        if (core.deadline_hit || request.deadline.expired()) {
            return make_error(ScoreStatus::DeadlineExceeded, "walk exceeded its deadline");
        }
        if (!core.ok) {
            return make_error(ScoreStatus::WalkTimeout,
                              "walk exceeded the tick limit or was refused by the core engine");
        }
        ScoreResult result;
        result.status = ScoreStatus::Scored;
        result.score = core.error;
        result.shift = core.shift;
        result.ranking_key =
            Rating{core.error, core.shift}.ranking_key();
        result.parent_error = core.parent_error;  // sentinel if parent unrated
        result.parent_shift = core.parent_shift;
        return result;
    }

    detail::ProductionEngine& engine = thread_engine();
    engine.configure(&context.pool(), context.control_index(), context.output_index());
    if (!engine.load_targets(request.targets.data(),
                             static_cast<std::uint32_t>(request.targets.size()),
                             request.shift_limit)) {
        return make_error(ScoreStatus::InvalidTask, "targets rejected by the engine");
    }

    const Rating rating =
        engine.score_ant(to_basic(request.parent), request.parent_shift,
                         request.public_key.data(), request.nonce.data(),
                         request.anchor_tick_digest.data(), request.max_mutations,
                         request.deadline);

    if (rating.valid()) {
        ScoreResult result;
        result.status = ScoreStatus::Scored;
        result.score = rating.error;
        result.shift = rating.shift;
        result.ranking_key = rating.ranking_key();
        const Rating parent = engine.parent_rating();
        if (parent.valid()) {
            result.parent_error = parent.error;
            result.parent_shift = parent.shift;
        } else {
            result.parent_error = Rating::kInvalidError;
            result.parent_shift = 0;
        }
        return result;
    }

    switch (engine.abort_reason()) {
        case detail::ProductionEngine::Abort::Deadline:
            return make_error(ScoreStatus::DeadlineExceeded, "walk exceeded its deadline");
        case detail::ProductionEngine::Abort::TickLimit:
            return make_error(ScoreStatus::WalkTimeout, "walk exceeded the tick limit");
        case detail::ProductionEngine::Abort::None:
            break;
    }
    // The walk ran to completion but no rollout produced a valid rating (for
    // example, every rollout hit the tick limit). Core returns the invalid
    // rating; the wire reports a walk timeout rather than a numeric score.
    return make_error(ScoreStatus::WalkTimeout,
                      "walk did not produce a valid rating within the tick limit");
}

ScoreResult score_ant(const Context& context, const ScoreRequest& request) {
    const TaskDescriptor& task = request.task;

    if (!constant_time_equal(task.mining_seed.data(), context.mining_seed().data(),
                             task.mining_seed.size())) {
        return make_error(ScoreStatus::InvalidTask,
                          "task mining_seed does not match the scoring context");
    }

    const TaskError task_error = validate_task(task);
    if (task_error != TaskError::None) {
        return make_error(ScoreStatus::InvalidTask, task_error_message(task_error));
    }

    const auto actual_hash = compute_task_hash(task);
    if (!constant_time_equal(actual_hash.data(), request.expected_task_hash.data(),
                             actual_hash.size())) {
        return make_error(ScoreStatus::TaskHashMismatch,
                          "task_hash does not match the canonical descriptor encoding");
    }

    WalkRequest walk;
    walk.targets = task.targets;
    walk.shift_limit = task.shift_limit;
    walk.max_mutations = task.max_mutations;
    walk.parent = request.parent;
    walk.parent_shift = request.parent_shift;
    walk.public_key = request.public_key;
    walk.nonce = request.nonce;
    walk.anchor_tick_digest = request.anchor_tick_digest;
    walk.deadline = request.deadline;
    return score_walk(context, walk);
}

Ann derive_root_ann(const Context& context,
                    const std::array<std::uint8_t, 32>& public_key) {
    detail::ProductionEngine& engine = thread_engine();
    engine.configure(&context.pool(), context.control_index(), context.output_index());
    return from_basic(engine.derive_root(public_key.data()));
}

}  // namespace glyph::scorer
