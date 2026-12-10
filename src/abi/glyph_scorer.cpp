#include "glyph/scorer/glyph_scorer.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>

#include "glyph/scorer/ann.hpp"
#include "glyph/scorer/backend.hpp"
#include "glyph/scorer/context.hpp"
#include "glyph/scorer/nonce.hpp"
#include "glyph/scorer/scorer.hpp"
#include "glyph/scorer/task.hpp"
#include "glyph/scorer/version.hpp"

namespace glyph::scorer {
bool probe_rewires(const Context& context, const std::uint8_t* targets,
                   std::size_t targets_len, std::uint32_t shift_limit,
                   const std::uint8_t* parent_ann, std::uint32_t parent_shift,
                   const std::uint32_t* slots, const std::uint32_t* targets_neurons,
                   std::size_t count, std::uint32_t* errors, std::uint32_t* shifts);
}

#if defined(GLYPH_SCORER_ENABLE_CUDA)
namespace glyph::scorer::cuda {
bool available();
bool score_batch(const std::uint8_t* parent_ann, const std::uint8_t* targets,
                 std::size_t targets_len, std::uint32_t shift_limit,
                 std::uint32_t parent_shift, const std::uint8_t* public_key,
                 const std::uint8_t* nonces, std::size_t nonce_count,
                 const std::uint8_t* anchor_tick_digest,
                 const glyph::scorer::RandomPool& pool, std::uint32_t control,
                 std::uint32_t output, std::uint32_t* errors,
                 std::uint32_t* shifts);
}  // namespace glyph::scorer::cuda
#endif

namespace {

std::mutex g_context_mutex;
std::shared_ptr<const glyph::scorer::Context> g_context;

struct ContextHandle {
    std::shared_ptr<const glyph::scorer::Context> context;
};

void write_error(char* error, std::size_t error_len, const char* message) noexcept {
    if (error == nullptr || error_len == 0) return;
    if (message == nullptr) message = "";
    std::snprintf(error, error_len, "%s", message);
}

void write_error(char* error, std::size_t error_len,
                 const std::string& message) noexcept {
    write_error(error, error_len, message.c_str());
}

void zero_outputs(std::uint32_t* score, std::uint32_t* shift,
                  std::uint32_t* ranking, std::uint32_t* parent_error = nullptr,
                  std::uint32_t* parent_shift = nullptr) noexcept {
    if (score) *score = 0;
    if (shift) *shift = 0;
    if (ranking) *ranking = 0;
    if (parent_error) *parent_error = 0;
    if (parent_shift) *parent_shift = 0;
}

std::shared_ptr<const glyph::scorer::Context> active_context() {
    std::lock_guard<std::mutex> lock(g_context_mutex);
    return g_context;
}

int32_t map_status(glyph::scorer::ScoreStatus status) noexcept {
    using glyph::scorer::ScoreStatus;
    switch (status) {
        case ScoreStatus::Scored: return GLYPH_SCORER_OK;
        case ScoreStatus::InvalidNonce: return GLYPH_SCORER_ERR_NONCE;
        case ScoreStatus::TaskHashMismatch: return GLYPH_SCORER_ERR_TASK_HASH;
        case ScoreStatus::InvalidTask: return GLYPH_SCORER_ERR_TASK;
        case ScoreStatus::InvalidAnn: return GLYPH_SCORER_ERR_ANN;
        case ScoreStatus::InvalidParentShift: return GLYPH_SCORER_ERR_PARENT_SHIFT;
        case ScoreStatus::WalkTimeout: return GLYPH_SCORER_ERR_WALK_TIMEOUT;
        case ScoreStatus::DeadlineExceeded: return GLYPH_SCORER_ERR_DEADLINE;
        case ScoreStatus::Internal: return GLYPH_SCORER_ERR_INTERNAL;
    }
    return GLYPH_SCORER_ERR_INTERNAL;
}

// Core's checkAlgoThreshold: the provider threshold must sit strictly between
// the advance gate and the frame width. It is a maximum error count, not a
// minimum score.
bool threshold_is_valid(std::uint32_t threshold) noexcept {
    return threshold > glyph::scorer::kAdvanceThreshold &&
           threshold < glyph::scorer::kWindowWidth;
}

// Shared implementation for the primitive entry points. `max_mutations` is
// 255 for glyph_score (the provider bound) and the descriptor value for
// glyph_score_task.
int32_t score_walk_impl(const glyph::scorer::Context& context,
                        const std::uint8_t* targets, std::size_t targets_len,
                        std::uint32_t shift_limit, const std::uint8_t* parent_ann,
                        std::size_t parent_ann_len, std::uint32_t parent_shift,
                        const std::uint8_t* public_key, const std::uint8_t* nonce,
                        const std::uint8_t* anchor_digest, std::uint32_t threshold,
                        std::uint32_t max_mutations, std::uint32_t deadline_ms,
                        std::uint32_t* out_score, std::uint32_t* out_shift,
                        std::uint32_t* out_ranking_key, std::uint32_t* out_parent_error,
                        std::uint32_t* out_parent_shift, char* error,
                        std::size_t error_len) {
    zero_outputs(out_score, out_shift, out_ranking_key, out_parent_error,
                 out_parent_shift);
    if (targets == nullptr || parent_ann == nullptr || public_key == nullptr ||
        nonce == nullptr || anchor_digest == nullptr || out_score == nullptr ||
        out_shift == nullptr || out_ranking_key == nullptr) {
        write_error(error, error_len, "null pointer argument");
        return GLYPH_SCORER_ERR_ARGUMENT;
    }
    if (!threshold_is_valid(threshold)) {
        write_error(error, error_len,
                    "threshold must be a maximum error count between advanceThreshold and windowWidth");
        return GLYPH_SCORER_ERR_THRESHOLD;
    }

    glyph::scorer::Ann parent;
    const auto ann_error =
        glyph::scorer::decode_ann(std::span<const std::uint8_t>(parent_ann, parent_ann_len),
                                  parent);
    if (ann_error != glyph::scorer::AnnError::None) {
        write_error(error, error_len, glyph::scorer::ann_error_message(ann_error));
        return GLYPH_SCORER_ERR_ANN;
    }

    glyph::scorer::WalkRequest request;
    request.targets = std::span<const std::uint8_t>(targets, targets_len);
    request.shift_limit = shift_limit;
    request.max_mutations = max_mutations;
    request.parent = parent;
    request.parent_shift = parent_shift;
    std::memcpy(request.public_key.data(), public_key, 32);
    std::memcpy(request.nonce.data(), nonce, 32);
    std::memcpy(request.anchor_tick_digest.data(), anchor_digest, 32);
    if (deadline_ms != 0) request.deadline = glyph::scorer::Deadline::after_ms(deadline_ms);

    const glyph::scorer::ScoreResult result = glyph::scorer::score_walk(context, request);
    if (result.status != glyph::scorer::ScoreStatus::Scored) {
        write_error(error, error_len, result.message);
        return map_status(result.status);
    }
    *out_score = result.score;
    *out_shift = result.shift;
    *out_ranking_key = result.ranking_key;
    if (out_parent_error) *out_parent_error = result.parent_error;
    if (out_parent_shift) *out_parent_shift = result.parent_shift;
    return GLYPH_SCORER_OK;
}

int32_t score_task_impl(const glyph::scorer::Context& context,
                        const char* task_id, std::size_t task_id_len,
                        std::uint32_t epoch, const std::uint8_t* expected_task_hash,
                        const std::uint8_t* targets, std::size_t targets_len,
                        std::uint32_t shift_limit, std::uint32_t max_mutations,
                        const std::uint8_t* parent_ann, std::size_t parent_ann_len,
                        std::uint32_t parent_shift, const std::uint8_t* public_key,
                        const std::uint8_t* nonce, const std::uint8_t* anchor_digest,
                        std::uint32_t threshold, std::uint32_t* out_score,
                        std::uint32_t* out_shift, std::uint32_t* out_ranking_key,
                        std::uint32_t* out_parent_error,
                        std::uint32_t* out_parent_shift, char* error,
                        std::size_t error_len) {
    zero_outputs(out_score, out_shift, out_ranking_key, out_parent_error,
                 out_parent_shift);
    if (task_id == nullptr || expected_task_hash == nullptr || targets == nullptr ||
        parent_ann == nullptr || public_key == nullptr || nonce == nullptr ||
        anchor_digest == nullptr || out_score == nullptr || out_shift == nullptr ||
        out_ranking_key == nullptr) {
        write_error(error, error_len, "null pointer argument");
        return GLYPH_SCORER_ERR_ARGUMENT;
    }
    if (!threshold_is_valid(threshold)) {
        write_error(error, error_len,
                    "threshold must be a maximum error count between advanceThreshold and windowWidth");
        return GLYPH_SCORER_ERR_THRESHOLD;
    }

    glyph::scorer::Ann parent;
    const auto ann_error =
        glyph::scorer::decode_ann(std::span<const std::uint8_t>(parent_ann, parent_ann_len),
                                  parent);
    if (ann_error != glyph::scorer::AnnError::None) {
        write_error(error, error_len, glyph::scorer::ann_error_message(ann_error));
        return GLYPH_SCORER_ERR_ANN;
    }

    glyph::scorer::TaskDescriptor task;
    task.task_id = std::string_view(task_id, task_id_len);
    task.mining_seed = context.mining_seed();
    std::memcpy(task.anchor_tick_digest.data(), anchor_digest, 32);
    task.epoch = epoch;
    task.shift_limit = shift_limit;
    task.max_mutations = max_mutations;
    task.targets = std::span<const std::uint8_t>(targets, targets_len);

    const auto task_error = glyph::scorer::validate_task(task);
    if (task_error != glyph::scorer::TaskError::None) {
        write_error(error, error_len, glyph::scorer::task_error_message(task_error));
        return GLYPH_SCORER_ERR_TASK;
    }

    glyph::scorer::ScoreRequest request;
    request.task = task;
    request.parent = parent;
    request.parent_shift = parent_shift;
    std::memcpy(request.public_key.data(), public_key, 32);
    std::memcpy(request.nonce.data(), nonce, 32);
    std::memcpy(request.anchor_tick_digest.data(), anchor_digest, 32);
    std::memcpy(request.expected_task_hash.data(), expected_task_hash, 32);

    const glyph::scorer::ScoreResult result = glyph::scorer::score_ant(context, request);
    if (result.status != glyph::scorer::ScoreStatus::Scored) {
        write_error(error, error_len, result.message);
        return map_status(result.status);
    }
    *out_score = result.score;
    *out_shift = result.shift;
    *out_ranking_key = result.ranking_key;
    if (out_parent_error) *out_parent_error = result.parent_error;
    if (out_parent_shift) *out_parent_shift = result.parent_shift;
    return GLYPH_SCORER_OK;
}

}  // namespace

extern "C" {

uint32_t glyph_scorer_abi_version(void) { return GLYPH_SCORER_ABI_VERSION; }

const char* glyph_scorer_version(void) { return "glyph-scorer " GLYPH_SCORER_VERSION_STRING; }

const char* glyph_scorer_cpu_backend(void) {
    return glyph::scorer::backend_name(glyph::scorer::active_backend());
}

uint32_t glyph_scorer_cpu_feature_mask(void) {
    return glyph::scorer::available_backend_mask();
}

uint32_t glyph_scorer_capabilities(void) {
    uint32_t mask = GLYPH_SCORER_BACKEND_CPU;
#if defined(GLYPH_SCORER_ENABLE_CUDA)
    if (glyph::scorer::cuda::available()) mask |= GLYPH_SCORER_BACKEND_GPU;
#endif
    return mask;
}

int32_t glyph_scorer_select_backend(uint32_t requested, uint32_t* out_selected,
                                    char* error, size_t error_len) {
    if (out_selected == nullptr) {
        write_error(error, error_len, "out_selected is null");
        return GLYPH_SCORER_ERR_ARGUMENT;
    }
    *out_selected = 0;
    if (requested == 0 || (requested & ~(GLYPH_SCORER_BACKEND_CPU |
                                          GLYPH_SCORER_BACKEND_GPU)) != 0) {
        write_error(error, error_len, "backend mask must be CPU, GPU, or CPU|GPU");
        return GLYPH_SCORER_ERR_ARGUMENT;
    }
    const uint32_t missing = requested & ~glyph_scorer_capabilities();
    if (missing != 0) {
        write_error(error, error_len,
                    "requested backend is not available in this build");
        return GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE;
    }
    *out_selected = requested;
    return GLYPH_SCORER_OK;
}

int32_t glyph_score_backend(uint32_t backend, const uint8_t* targets,
                            size_t targets_len, uint32_t shift_limit,
                            const uint8_t* parent_ann, size_t parent_ann_len,
                            uint32_t parent_shift, const uint8_t* public_key,
                            const uint8_t* nonce, const uint8_t* anchor_digest,
                            uint32_t threshold, uint32_t* out_score,
                            uint32_t* out_shift, uint32_t* out_ranking_key,
                            char* error, size_t error_len) {
    if (backend == GLYPH_SCORER_BACKEND_CPU) {
        return glyph_score(targets, targets_len, shift_limit, parent_ann,
                           parent_ann_len, parent_shift, public_key, nonce,
                           anchor_digest, threshold, out_score, out_shift,
                           out_ranking_key, error, error_len);
    }
    zero_outputs(out_score, out_shift, out_ranking_key);
    if (backend == GLYPH_SCORER_BACKEND_GPU) {
#if defined(GLYPH_SCORER_ENABLE_CUDA)
        const auto context = active_context();
        if (!context) {
            write_error(error, error_len, "no active scoring context");
            return GLYPH_SCORER_ERR_NO_CONTEXT;
        }
        std::uint32_t gpu_error = 0;
        std::uint32_t gpu_shift = 0;
        if (glyph::scorer::cuda::score_batch(
                parent_ann, targets, targets_len, shift_limit, parent_shift,
                public_key, nonce, 1, anchor_digest, context->pool(),
                context->control_index(), context->output_index(), &gpu_error,
                &gpu_shift)) {
            *out_score = gpu_error;
            *out_shift = gpu_shift;
            if (out_ranking_key) {
                *out_ranking_key = ((0xFFFFU - (gpu_shift & 0xFFFFU)) << 16) |
                                   (gpu_error & 0xFFFFU);
            }
            return GLYPH_SCORER_OK;
        }
        write_error(error, error_len, "CUDA scoring failed");
        return GLYPH_SCORER_ERR_INTERNAL;
#else
        write_error(error, error_len,
                    "GPU backend is not available in this build");
        return GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE;
#endif
    }
    write_error(error, error_len, "unknown backend");
    return GLYPH_SCORER_ERR_ARGUMENT;
}

const char* glyph_scorer_strerror(int32_t code) {
    switch (code) {
        case GLYPH_SCORER_OK: return "ok";
        case GLYPH_SCORER_ERR_ARGUMENT: return "invalid argument";
        case GLYPH_SCORER_ERR_NO_CONTEXT: return "no active scoring context";
        case GLYPH_SCORER_ERR_TASK: return "invalid task descriptor or targets";
        case GLYPH_SCORER_ERR_TASK_HASH: return "task hash mismatch";
        case GLYPH_SCORER_ERR_ANN: return "invalid ANN";
        case GLYPH_SCORER_ERR_NONCE: return "invalid nonce";
        case GLYPH_SCORER_ERR_PARENT_SHIFT: return "invalid parent shift";
        case GLYPH_SCORER_ERR_THRESHOLD: return "threshold mismatch";
        case GLYPH_SCORER_ERR_DEADLINE: return "deadline exceeded";
        case GLYPH_SCORER_ERR_WALK_TIMEOUT: return "walk tick limit reached";
        case GLYPH_SCORER_ERR_INTERNAL: return "internal error";
        case GLYPH_SCORER_ERR_BUSY: return "scorer busy";
        case GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE: return "requested backend is unavailable";
        default: return "unknown error";
    }
}

int32_t glyph_scorer_is_good_score(uint32_t score, uint32_t threshold) {
    // Score is an error count: at or below the threshold is good.
    return score <= threshold ? 1 : 0;
}

int32_t glyph_scorer_clears_floor(uint32_t score, uint32_t shift, uint32_t threshold) {
    // Core Rating::clearsFloor: any advanced frame clears the frame-0 floor.
    return (shift > 0 || score <= threshold) ? 1 : 0;
}

int32_t glyph_scorer_init(const uint8_t* mining_seed, size_t mining_seed_len,
                          char* error, size_t error_len) {
    if (mining_seed == nullptr || mining_seed_len != 32) {
        write_error(error, error_len, "mining_seed must be 32 bytes");
        return GLYPH_SCORER_ERR_ARGUMENT;
    }
    try {
        auto context = glyph::scorer::Context::create(mining_seed);
        std::lock_guard<std::mutex> lock(g_context_mutex);
        g_context = std::move(context);
    } catch (const std::exception& e) {
        write_error(error, error_len, e.what());
        return GLYPH_SCORER_ERR_INTERNAL;
    } catch (...) {
        write_error(error, error_len, "failed to derive the scoring context");
        return GLYPH_SCORER_ERR_INTERNAL;
    }
    return GLYPH_SCORER_OK;
}

void glyph_scorer_shutdown(void) {
    std::lock_guard<std::mutex> lock(g_context_mutex);
    g_context.reset();
}

int32_t glyph_score(const uint8_t* targets, size_t targets_len,
                    uint32_t shift_limit, const uint8_t* parent_ann,
                    size_t parent_ann_len, uint32_t parent_shift,
                    const uint8_t* public_key, const uint8_t* nonce,
                    const uint8_t* anchor_digest, uint32_t threshold,
                    uint32_t* out_score, uint32_t* out_shift,
                    uint32_t* out_ranking_key, char* error, size_t error_len) {
    const auto context = active_context();
    if (!context) {
        zero_outputs(out_score, out_shift, out_ranking_key);
        write_error(error, error_len,
                    "no active context; call glyph_scorer_init with the mining seed first");
        return GLYPH_SCORER_ERR_NO_CONTEXT;
    }
    return score_walk_impl(*context, targets, targets_len, shift_limit, parent_ann,
                           parent_ann_len, parent_shift, public_key, nonce,
                           anchor_digest, threshold, GLYPH_SCORER_MAX_MUTATIONS,
                           0, out_score, out_shift, out_ranking_key, nullptr, nullptr,
                           error, error_len);
}

int32_t glyph_score_task(
    const char* task_id, size_t task_id_len, uint32_t epoch,
    const uint8_t* expected_task_hash, const uint8_t* targets, size_t targets_len,
    uint32_t shift_limit, uint32_t max_mutations, const uint8_t* parent_ann,
    size_t parent_ann_len, uint32_t parent_shift, const uint8_t* public_key,
    const uint8_t* nonce, const uint8_t* anchor_digest, uint32_t threshold,
    uint32_t* out_score, uint32_t* out_shift, uint32_t* out_ranking_key,
    char* error, size_t error_len) {
    const auto context = active_context();
    if (!context) {
        zero_outputs(out_score, out_shift, out_ranking_key);
        write_error(error, error_len,
                    "no active context; call glyph_scorer_init with the mining seed first");
        return GLYPH_SCORER_ERR_NO_CONTEXT;
    }
    return score_task_impl(*context, task_id, task_id_len, epoch, expected_task_hash,
                           targets, targets_len, shift_limit, max_mutations,
                           parent_ann, parent_ann_len, parent_shift, public_key,
                           nonce, anchor_digest, threshold, out_score, out_shift,
                           out_ranking_key, nullptr, nullptr, error, error_len);
}

int32_t glyph_score_with_parent(
    const uint8_t* targets, size_t targets_len, uint32_t shift_limit,
    const uint8_t* parent_ann, size_t parent_ann_len, uint32_t parent_shift,
    const uint8_t* public_key, const uint8_t* nonce, const uint8_t* anchor_digest,
    uint32_t threshold, uint32_t* out_score, uint32_t* out_shift,
    uint32_t* out_ranking_key, uint32_t* out_parent_error,
    uint32_t* out_parent_shift, char* error, size_t error_len) {
    const auto context = active_context();
    if (!context) {
        zero_outputs(out_score, out_shift, out_ranking_key, out_parent_error,
                     out_parent_shift);
        write_error(error, error_len,
                    "no active context; call glyph_scorer_init with the mining seed first");
        return GLYPH_SCORER_ERR_NO_CONTEXT;
    }
    return score_walk_impl(*context, targets, targets_len, shift_limit, parent_ann,
                           parent_ann_len, parent_shift, public_key, nonce,
                           anchor_digest, threshold, GLYPH_SCORER_MAX_MUTATIONS,
                           0, out_score, out_shift, out_ranking_key,
                           out_parent_error, out_parent_shift, error, error_len);
}

int32_t glyph_score_task_with_parent(
    const char* task_id, size_t task_id_len, uint32_t epoch,
    const uint8_t* expected_task_hash, const uint8_t* targets, size_t targets_len,
    uint32_t shift_limit, uint32_t max_mutations, const uint8_t* parent_ann,
    size_t parent_ann_len, uint32_t parent_shift, const uint8_t* public_key,
    const uint8_t* nonce, const uint8_t* anchor_digest, uint32_t threshold,
    uint32_t* out_score, uint32_t* out_shift, uint32_t* out_ranking_key,
    uint32_t* out_parent_error, uint32_t* out_parent_shift, char* error,
    size_t error_len) {
    const auto context = active_context();
    if (!context) {
        zero_outputs(out_score, out_shift, out_ranking_key, out_parent_error,
                     out_parent_shift);
        write_error(error, error_len,
                    "no active context; call glyph_scorer_init with the mining seed first");
        return GLYPH_SCORER_ERR_NO_CONTEXT;
    }
    return score_task_impl(*context, task_id, task_id_len, epoch, expected_task_hash,
                           targets, targets_len, shift_limit, max_mutations,
                           parent_ann, parent_ann_len, parent_shift, public_key,
                           nonce, anchor_digest, threshold, out_score, out_shift,
                           out_ranking_key, out_parent_error, out_parent_shift,
                           error, error_len);
}

int32_t glyph_scorer_improves_parent(uint32_t child_error, uint32_t child_shift,
                                     uint32_t parent_error,
                                     uint32_t parent_shift) {
    // Core Rating::isBetterThan: higher shift wins; equal shift needs a lower
    // error count. The sentinel is never a valid rating.
    if (child_error == 0xFFFFFFFFU || parent_error == 0xFFFFFFFFU) return 0;
    if (child_shift != parent_shift) return child_shift > parent_shift ? 1 : 0;
    return child_error < parent_error ? 1 : 0;
}

int32_t glyph_task_hash(const char* task_id, size_t task_id_len, uint32_t epoch,
                        const uint8_t* mining_seed, const uint8_t* anchor_digest,
                        uint32_t shift_limit, uint32_t max_mutations,
                        const uint8_t* targets, size_t targets_len,
                        uint8_t* out_hash, char* error, size_t error_len) {
    if (out_hash == nullptr) {
        write_error(error, error_len, "out_hash is null");
        return GLYPH_SCORER_ERR_ARGUMENT;
    }
    if (mining_seed == nullptr || anchor_digest == nullptr) {
        write_error(error, error_len, "mining_seed and anchor_digest are required");
        return GLYPH_SCORER_ERR_ARGUMENT;
    }
    glyph::scorer::TaskDescriptor task;
    task.task_id = std::string_view(task_id ? task_id : "", task_id_len);
    std::memcpy(task.mining_seed.data(), mining_seed, 32);
    std::memcpy(task.anchor_tick_digest.data(), anchor_digest, 32);
    task.epoch = epoch;
    task.shift_limit = shift_limit;
    task.max_mutations = max_mutations;
    task.targets = std::span<const std::uint8_t>(targets, targets_len);

    const auto task_error = glyph::scorer::validate_task(task);
    if (task_error != glyph::scorer::TaskError::None) {
        write_error(error, error_len, glyph::scorer::task_error_message(task_error));
        return GLYPH_SCORER_ERR_TASK;
    }
    const auto hash = glyph::scorer::compute_task_hash(task);
    std::memcpy(out_hash, hash.data(), hash.size());
    return GLYPH_SCORER_OK;
}

int32_t glyph_scorer_context_create(const uint8_t* mining_seed,
                                    size_t mining_seed_len,
                                    glyph_scorer_context** out_context, char* error,
                                    size_t error_len) {
    if (out_context == nullptr) {
        write_error(error, error_len, "out_context is null");
        return GLYPH_SCORER_ERR_ARGUMENT;
    }
    *out_context = nullptr;
    if (mining_seed == nullptr || mining_seed_len != 32) {
        write_error(error, error_len, "mining_seed must be 32 bytes");
        return GLYPH_SCORER_ERR_ARGUMENT;
    }
    try {
        auto context = glyph::scorer::Context::create(mining_seed);
        auto* handle = new ContextHandle{std::move(context)};
        *out_context = reinterpret_cast<glyph_scorer_context*>(handle);
    } catch (const std::exception& e) {
        write_error(error, error_len, e.what());
        return GLYPH_SCORER_ERR_INTERNAL;
    } catch (...) {
        write_error(error, error_len, "failed to derive the scoring context");
        return GLYPH_SCORER_ERR_INTERNAL;
    }
    return GLYPH_SCORER_OK;
}

void glyph_scorer_context_destroy(glyph_scorer_context* context) {
    if (!context) return;
    auto* handle = reinterpret_cast<ContextHandle*>(context);
    delete handle;
}

int32_t glyph_score_context(const glyph_scorer_context* context,
                            const uint8_t* targets, size_t targets_len,
                            uint32_t shift_limit, const uint8_t* parent_ann,
                            size_t parent_ann_len, uint32_t parent_shift,
                            const uint8_t* public_key, const uint8_t* nonce,
                            const uint8_t* anchor_digest, uint32_t threshold,
                            uint32_t* out_score, uint32_t* out_shift,
                            uint32_t* out_ranking_key, char* error,
                            size_t error_len) {
    if (context == nullptr) {
        zero_outputs(out_score, out_shift, out_ranking_key);
        write_error(error, error_len, "context is null");
        return GLYPH_SCORER_ERR_NO_CONTEXT;
    }
    const auto* handle = reinterpret_cast<const ContextHandle*>(context);
    return score_walk_impl(*handle->context, targets, targets_len, shift_limit, parent_ann,
                           parent_ann_len, parent_shift, public_key, nonce,
                           anchor_digest, threshold, GLYPH_SCORER_MAX_MUTATIONS,
                           0, out_score, out_shift, out_ranking_key, nullptr, nullptr,
                           error, error_len);
}

int32_t glyph_scorer_derive_root(const glyph_scorer_context* context,
                                 const uint8_t* public_key, uint8_t* out_ann,
                                 size_t out_ann_len, char* error, size_t error_len) {
    if (context == nullptr) {
        write_error(error, error_len, "context is null");
        return GLYPH_SCORER_ERR_NO_CONTEXT;
    }
    if (public_key == nullptr || out_ann == nullptr ||
        out_ann_len != GLYPH_SCORER_ANN_BYTES) {
        write_error(error, error_len, "public_key/out_ann invalid");
        return GLYPH_SCORER_ERR_ARGUMENT;
    }
    try {
        const auto* handle = reinterpret_cast<const ContextHandle*>(context);
        std::array<std::uint8_t, 32> key{};
        std::memcpy(key.data(), public_key, key.size());
        const glyph::scorer::Ann ann =
            glyph::scorer::derive_root_ann(*handle->context, key);
        glyph::scorer::encode_ann(ann, std::span<std::uint8_t>(out_ann, out_ann_len));
    } catch (...) {
        write_error(error, error_len, "root derivation failed");
        return GLYPH_SCORER_ERR_INTERNAL;
    }
    return GLYPH_SCORER_OK;
}

int32_t glyph_scorer_validate_ann(const uint8_t* ann, size_t ann_len, char* error,
                                  size_t error_len) {
    if (ann == nullptr) {
        write_error(error, error_len, "ann is null");
        return GLYPH_SCORER_ERR_ARGUMENT;
    }
    glyph::scorer::Ann decoded;
    const auto ann_error =
        glyph::scorer::decode_ann(std::span<const std::uint8_t>(ann, ann_len), decoded);
    if (ann_error != glyph::scorer::AnnError::None) {
        write_error(error, error_len, glyph::scorer::ann_error_message(ann_error));
        return GLYPH_SCORER_ERR_ANN;
    }
    return GLYPH_SCORER_OK;
}

int32_t glyph_scorer_validate_nonce(const uint8_t* nonce, size_t nonce_len,
                                    uint32_t mode, uint32_t max_mutations,
                                    uint32_t* out_changes_per_step,
                                    uint32_t* out_mutation_budget, char* error,
                                    size_t error_len) {
    if (out_changes_per_step) *out_changes_per_step = 0;
    if (out_mutation_budget) *out_mutation_budget = 0;
    if (mode > 1) {
        write_error(error, error_len, "mode must be 0 (standalone) or 1 (ant)");
        return GLYPH_SCORER_ERR_ARGUMENT;
    }
    glyph::scorer::NonceInfo info{};
    const auto nonce_error = glyph::scorer::validate_nonce(
        nonce, nonce_len,
        mode == 1 ? glyph::scorer::NonceMode::Ant : glyph::scorer::NonceMode::Standalone,
        max_mutations, &info);
    if (nonce_error != glyph::scorer::NonceError::None) {
        write_error(error, error_len, glyph::scorer::nonce_error_message(nonce_error));
        return nonce ? GLYPH_SCORER_ERR_NONCE : GLYPH_SCORER_ERR_ARGUMENT;
    }
    if (out_changes_per_step) *out_changes_per_step = info.changes_per_step;
    if (out_mutation_budget) *out_mutation_budget = info.mutation_budget;
    return GLYPH_SCORER_OK;
}

}  // extern "C"

extern "C" int32_t glyph_scorer_score_batch_active(
    const uint8_t* targets, size_t targets_len, uint32_t shift_limit,
    const uint8_t* parent_ann, size_t parent_ann_len, uint32_t parent_shift,
    const uint8_t* public_key, const uint8_t* nonces, size_t nonce_count,
    const uint8_t* anchor_digest, uint32_t* out_errors, uint32_t* out_shifts,
    char* error, size_t error_len) {
    const auto context = active_context();
    if (!context) {
        write_error(error, error_len, "no active scoring context");
        return GLYPH_SCORER_ERR_NO_CONTEXT;
    }
    ContextHandle handle{context};
    return glyph_scorer_score_batch(reinterpret_cast<const glyph_scorer_context*>(&handle),
                                    targets, targets_len, shift_limit, parent_ann,
                                    parent_ann_len, parent_shift, public_key, nonces,
                                    nonce_count, anchor_digest, out_errors, out_shifts,
                                    error, error_len);
}

extern "C" int32_t glyph_scorer_score_batch(
    const glyph_scorer_context* context, const uint8_t* targets, size_t targets_len,
    uint32_t shift_limit, const uint8_t* parent_ann, size_t parent_ann_len,
    uint32_t parent_shift, const uint8_t* public_key, const uint8_t* nonces,
    size_t nonce_count, const uint8_t* anchor_digest, uint32_t* out_errors,
    uint32_t* out_shifts, char* error, size_t error_len) {
    if (context == nullptr) {
        write_error(error, error_len, "context is null");
        return GLYPH_SCORER_ERR_NO_CONTEXT;
    }
    if (targets == nullptr || parent_ann == nullptr || public_key == nullptr ||
        nonces == nullptr || out_errors == nullptr || out_shifts == nullptr ||
        nonce_count == 0) {
        write_error(error, error_len, "batch arguments are invalid");
        return GLYPH_SCORER_ERR_ARGUMENT;
    }
    if (parent_ann_len != GLYPH_SCORER_ANN_BYTES || shift_limit > GLYPH_SCORER_SHIFT_CAP ||
        parent_shift > shift_limit || targets_len != GLYPH_SCORER_WINDOW_WIDTH + shift_limit) {
        write_error(error, error_len, "batch task dimensions are invalid");
        return GLYPH_SCORER_ERR_ARGUMENT;
    }
    if (glyph_scorer_validate_ann(parent_ann, parent_ann_len, error, error_len) != GLYPH_SCORER_OK) {
        return GLYPH_SCORER_ERR_ANN;
    }
    for (size_t i = 0; i < nonce_count; ++i) {
        const uint8_t* nonce = nonces + i * 32;
        const uint32_t changes = nonce[1] & 0x0Fu;
        const uint32_t mode = (nonce[1] >> 4) & 0x03u;
        if (nonce[0] != 1 || changes < 1 || changes > 10 || mode != 2 ||
            (nonce[1] & 0xC0u) != 0) {
            write_error(error, error_len, "batch contains a non-canonical ant nonce");
            return GLYPH_SCORER_ERR_NONCE;
        }
    }
#if defined(GLYPH_SCORER_ENABLE_CUDA)
    const auto* handle = reinterpret_cast<const ContextHandle*>(context);
    if (glyph::scorer::cuda::score_batch(
            parent_ann, targets, targets_len, shift_limit, parent_shift, public_key,
            nonces, nonce_count, anchor_digest, handle->context->pool(),
            handle->context->control_index(), handle->context->output_index(),
            out_errors, out_shifts)) {
        return GLYPH_SCORER_OK;
    }
    write_error(error, error_len, "CUDA batch scoring failed");
    return GLYPH_SCORER_ERR_INTERNAL;
#else
    (void)anchor_digest;
    write_error(error, error_len, "GPU backend is not available in this build");
    return GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE;
#endif
}

extern "C" int32_t glyph_scorer_ann_shape(
    const uint8_t* ann, size_t ann_len, uint32_t* out_core, uint32_t* out_cone,
    uint32_t* out_readers, uint32_t* out_coupled, uint32_t* out_free, char* error,
    size_t error_len) {
    if (out_core == nullptr || out_cone == nullptr || out_readers == nullptr ||
        out_coupled == nullptr || out_free == nullptr) {
        write_error(error, error_len, "shape outputs are null");
        return GLYPH_SCORER_ERR_ARGUMENT;
    }
    *out_core = 0;
    *out_cone = 0;
    *out_readers = 0;
    *out_coupled = 0;
    *out_free = 0;
    const auto context = active_context();
    if (!context) {
        write_error(error, error_len, "no active scoring context");
        return GLYPH_SCORER_ERR_NO_CONTEXT;
    }
    if (glyph_scorer_validate_ann(ann, ann_len, error, error_len) != GLYPH_SCORER_OK) {
        return GLYPH_SCORER_ERR_ANN;
    }
    constexpr uint32_t kPopulation = 1024;
    constexpr uint32_t kNeighbors = 3;
    const auto* sources = reinterpret_cast<const uint16_t*>(ann);
    const uint32_t control = context->control_index();
    const uint32_t output = context->output_index();
    auto closure = [&](uint32_t start, const std::array<bool, kPopulation>* stop) {
        std::array<bool, kPopulation> seen{};
        std::array<uint32_t, kPopulation> stack{};
        size_t top = 0;
        seen[start] = true;
        stack[top++] = start;
        while (top > 0) {
            const uint32_t neuron = stack[--top];
            for (uint32_t k = 0; k < kNeighbors; ++k) {
                const uint32_t source = sources[neuron * kNeighbors + k];
                if ((stop == nullptr || !(*stop)[source]) && !seen[source]) {
                    seen[source] = true;
                    stack[top++] = source;
                }
            }
        }
        uint32_t count = 0;
        for (bool value : seen) count += value ? 1 : 0;
        return std::pair{seen, count};
    };
    const auto core = closure(control, nullptr);
    const auto cone_full = closure(output, &core.first);
    const uint32_t cone = cone_full.second;
    uint32_t readers = 0;
    for (uint32_t n = 0; n < kPopulation; ++n) {
        if (!core.first[n]) continue;
        for (uint32_t k = 0; k < kNeighbors; ++k) {
            if (sources[n * kNeighbors + k] == output) ++readers;
        }
    }
    *out_core = core.second;
    *out_cone = cone;
    *out_readers = readers;
    *out_coupled = core.first[output] ? 1u : 0u;
    *out_free = kPopulation - core.second - cone;
    return GLYPH_SCORER_OK;
}

extern "C" int32_t glyph_scorer_probe(
    const uint8_t* targets, size_t targets_len, uint32_t shift_limit,
    const uint8_t* parent_ann, size_t parent_ann_len, uint32_t parent_shift,
    const uint32_t* slots, const uint32_t* targets_neurons, size_t count,
    uint32_t* out_errors, uint32_t* out_shifts, char* error, size_t error_len) {
    const auto context = active_context();
    if (!context) {
        write_error(error, error_len, "no active scoring context");
        return GLYPH_SCORER_ERR_NO_CONTEXT;
    }
    if (targets == nullptr || parent_ann == nullptr || slots == nullptr ||
        targets_neurons == nullptr || out_errors == nullptr || out_shifts == nullptr ||
        count == 0 || count > 64) {
        write_error(error, error_len, "probe arguments are invalid");
        return GLYPH_SCORER_ERR_ARGUMENT;
    }
    if (parent_ann_len != GLYPH_SCORER_ANN_BYTES ||
        glyph_scorer_validate_ann(parent_ann, parent_ann_len, error, error_len) != GLYPH_SCORER_OK) {
        return GLYPH_SCORER_ERR_ANN;
    }
    if (!glyph::scorer::probe_rewires(*context, targets, targets_len, shift_limit,
                                      parent_ann, parent_shift, slots, targets_neurons,
                                      count, out_errors, out_shifts)) {
        write_error(error, error_len, "probe could not rate every rewire");
        return GLYPH_SCORER_ERR_INTERNAL;
    }
    return GLYPH_SCORER_OK;
}
