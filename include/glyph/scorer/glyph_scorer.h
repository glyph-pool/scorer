#ifndef GLYPH_SCORER_H
#define GLYPH_SCORER_H

/*
 * Glyph Pool bpp9000 scorer: stable C ABI for bun:ffi (and any other C caller).
 *
 * Ownership and threading
 * -----------------------
 * - Every buffer is owned by the caller. The library never retains an input
 *   pointer after the call returns, except for `glyph_scorer_init`, which copies
 *   the 32-byte mining seed into the active context.
 * - Output buffers must be at least the documented size. `error` may be NULL
 *   when `error_len` is 0; otherwise it is NUL-terminated and truncated to fit.
 * - The active context is process-global and immutable. `glyph_score` and
 *   `glyph_score_task` are reentrant and thread-safe: any number of worker
 *   threads may score concurrently with one active context. `glyph_scorer_init`
 *   may be called concurrently with scoring; in-flight calls keep the old
 *   context alive. Call `glyph_scorer_init` before spawning scoring threads so
 *   they do not observe GLYPH_SCORER_ERR_NO_CONTEXT.
 * - The explicit `glyph_scorer_context` API is independent of the active
 *   context and is the right choice when one process must hold more than one
 *   epoch seed.
 * - No exception crosses this ABI. All failures return a negative code and,
 *   when requested, a message in `error`.
 *
 * Length rules
 * ------------
 * - public_key, nonce, anchor_digest, expected_task_hash: exactly 32 bytes.
 * - parent_ann: exactly 34816 bytes (canonical ANN layout).
 * - targets: exactly 8760 + shift_limit bytes, each 0..2. For the live provider
 *   (epoch 243) shift_limit is 6, so targets is 8766 bytes.
 * - shift_limit: 0..168. parent_shift: 0..168 and <= shift_limit.
 * - threshold: the provider's maximum allowed error count. It must be strictly
 *   between 3504 (advance threshold) and 8760 (frame width), as core's
 *   checkAlgoThreshold requires. A candidate is acceptable when
 *   score <= threshold; score is an error count and lower is better.
 * - max_mutations: 0..255 (provider nonceRules.kMax; nonce[2] is one byte).
 */

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#if defined(GLYPH_SCORER_BUILDING)
#define GLYPH_SCORER_API __declspec(dllexport)
#else
#define GLYPH_SCORER_API __declspec(dllimport)
#endif
#else
#define GLYPH_SCORER_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define GLYPH_SCORER_ABI_VERSION 2u

#define GLYPH_SCORER_ANN_BYTES 34816u
#define GLYPH_SCORER_PUBLIC_KEY_BYTES 32u
#define GLYPH_SCORER_NONCE_BYTES 32u
#define GLYPH_SCORER_ANCHOR_BYTES 32u
#define GLYPH_SCORER_TASK_HASH_BYTES 32u
#define GLYPH_SCORER_WINDOW_WIDTH 8760u
#define GLYPH_SCORER_SHIFT_CAP 168u
#define GLYPH_SCORER_TARGETS_MAX 8928u
#define GLYPH_SCORER_SOLUTION_THRESHOLD 4350u
#define GLYPH_SCORER_ADVANCE_THRESHOLD 3504u
#define GLYPH_SCORER_MAX_MUTATIONS 255u

/* Acceptance helpers. Score/error is an error count: lower is better, and a
 * candidate is good when score <= threshold. Never invert these. */
GLYPH_SCORER_API int32_t glyph_scorer_is_good_score(uint32_t score, uint32_t threshold);
GLYPH_SCORER_API int32_t glyph_scorer_clears_floor(uint32_t score, uint32_t shift,
                                                   uint32_t threshold);

/* Stable negative error codes. Values are part of the ABI. */
#define GLYPH_SCORER_OK 0
#define GLYPH_SCORER_ERR_ARGUMENT (-1)
#define GLYPH_SCORER_ERR_NO_CONTEXT (-2)
#define GLYPH_SCORER_ERR_TASK (-3)
#define GLYPH_SCORER_ERR_TASK_HASH (-4)
#define GLYPH_SCORER_ERR_ANN (-5)
#define GLYPH_SCORER_ERR_NONCE (-6)
#define GLYPH_SCORER_ERR_PARENT_SHIFT (-7)
#define GLYPH_SCORER_ERR_THRESHOLD (-8)
#define GLYPH_SCORER_ERR_DEADLINE (-9)
#define GLYPH_SCORER_ERR_WALK_TIMEOUT (-10)
#define GLYPH_SCORER_ERR_INTERNAL (-11)
#define GLYPH_SCORER_ERR_BUSY (-12)
#define GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE (-13)
/* The output neuron is inside the control closure, so the readout-only probe
 * does not apply; use glyph_scorer_probe for those networks. */
#define GLYPH_SCORER_ERR_COUPLED (-14)

/* Execution backends for capability/selection. A single walk runs on one
 * backend; CPU+GPU scheduling across walks belongs to the caller. */
#define GLYPH_SCORER_BACKEND_CPU 1u
#define GLYPH_SCORER_BACKEND_GPU 2u

/* Opaque explicit context. */
typedef struct glyph_scorer_context glyph_scorer_context;

GLYPH_SCORER_API uint32_t glyph_scorer_abi_version(void);

/* "glyph-scorer <semver>+g<12hex>"; static storage, valid for the process. */
GLYPH_SCORER_API const char* glyph_scorer_version(void);

/* Selected walk ISA: "scalar", "avx2", or "avx512". Static storage. */
GLYPH_SCORER_API const char* glyph_scorer_cpu_backend(void);

/* Available compiled/runtime paths: bit 0 scalar, bit 1 AVX2, bit 2 AVX-512. */
GLYPH_SCORER_API uint32_t glyph_scorer_cpu_feature_mask(void);

/* Device backends available in this build: CPU always, GPU only when a real
 * GPU implementation is linked. The current release returns CPU only. */
GLYPH_SCORER_API uint32_t glyph_scorer_capabilities(void);

/* Validates a requested device mask (CPU, GPU, or CPU|GPU) against
 * glyph_scorer_capabilities(). Returns GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE
 * for a GPU request in a CPU-only build; it never silently substitutes GPU. */
GLYPH_SCORER_API int32_t glyph_scorer_select_backend(uint32_t requested,
                                                      uint32_t* out_selected,
                                                      char* error, size_t error_len);

/* Human-readable name for a negative code. Static storage. */
GLYPH_SCORER_API const char* glyph_scorer_strerror(int32_t code);

/*
 * Derives the random pool for the epoch seed (~512 MiB, several seconds) and
 * makes it the active context. `mining_seed` must be exactly 32 bytes.
 */
GLYPH_SCORER_API int32_t glyph_scorer_init(const uint8_t* mining_seed,
                                           size_t mining_seed_len, char* error,
                                           size_t error_len);

/* Releases the active context. Safe to call at shutdown. */
GLYPH_SCORER_API void glyph_scorer_shutdown(void);

/*
 * Exact scoring primitive requested by the pool/miner integration. Uses the
 * active context's mining seed. It validates targets, ANN, nonce, parent shift,
 * and threshold, but does not bind a task descriptor; callers that have a task
 * hash must use glyph_score_task.
 *
 * On success returns 0 and writes all three outputs. On failure returns a
 * negative code and leaves outputs set to 0.
 */
GLYPH_SCORER_API int32_t glyph_score(
    const uint8_t* targets, size_t targets_len, uint32_t shift_limit,
    const uint8_t* parent_ann, size_t parent_ann_len, uint32_t parent_shift,
    const uint8_t* public_key, const uint8_t* nonce, const uint8_t* anchor_digest,
    uint32_t threshold, uint32_t* out_score, uint32_t* out_shift,
    uint32_t* out_ranking_key, char* error, size_t error_len);

/*
 * Backend-explicit variant of glyph_score. GLYPH_SCORER_BACKEND_CPU runs the
 * normal CPU dispatch. GLYPH_SCORER_BACKEND_GPU returns
 * GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE in a CPU-only build; there is no fake
 * GPU path. Result shape is identical for any real backend.
 */
GLYPH_SCORER_API int32_t glyph_score_backend(
    uint32_t backend, const uint8_t* targets, size_t targets_len,
    uint32_t shift_limit, const uint8_t* parent_ann, size_t parent_ann_len,
    uint32_t parent_shift, const uint8_t* public_key, const uint8_t* nonce,
    const uint8_t* anchor_digest, uint32_t threshold, uint32_t* out_score,
    uint32_t* out_shift, uint32_t* out_ranking_key, char* error, size_t error_len);

/*
 * Depth-aware variant: identical to glyph_score but also returns the parent
 * network's rating on the child's task frames, before mutation (core
 * getAntParentRating()). The pool's depth gate compares the child against this
 * pair on the same data: child must clear the floor and be strictly better
 * (higher shift, then lower error).
 */
GLYPH_SCORER_API int32_t glyph_score_with_parent(
    const uint8_t* targets, size_t targets_len, uint32_t shift_limit,
    const uint8_t* parent_ann, size_t parent_ann_len, uint32_t parent_shift,
    const uint8_t* public_key, const uint8_t* nonce, const uint8_t* anchor_digest,
    uint32_t threshold, uint32_t* out_score, uint32_t* out_shift,
    uint32_t* out_ranking_key, uint32_t* out_parent_error,
    uint32_t* out_parent_shift, char* error, size_t error_len);

/*
 * Full fail-closed scoring entry point: recomputes the canonical task hash from
 * the descriptor fields and the active mining seed, compares it to
 * expected_task_hash in constant time, then scores.
 */
GLYPH_SCORER_API int32_t glyph_score_task(
    const char* task_id, size_t task_id_len, uint32_t epoch,
    const uint8_t* expected_task_hash, const uint8_t* targets,
    size_t targets_len, uint32_t shift_limit, uint32_t max_mutations,
    const uint8_t* parent_ann, size_t parent_ann_len, uint32_t parent_shift,
    const uint8_t* public_key, const uint8_t* nonce, const uint8_t* anchor_digest,
    uint32_t threshold, uint32_t* out_score, uint32_t* out_shift,
    uint32_t* out_ranking_key, char* error, size_t error_len);

/* Depth-aware variant of glyph_score_task. */
GLYPH_SCORER_API int32_t glyph_score_task_with_parent(
    const char* task_id, size_t task_id_len, uint32_t epoch,
    const uint8_t* expected_task_hash, const uint8_t* targets,
    size_t targets_len, uint32_t shift_limit, uint32_t max_mutations,
    const uint8_t* parent_ann, size_t parent_ann_len, uint32_t parent_shift,
    const uint8_t* public_key, const uint8_t* nonce, const uint8_t* anchor_digest,
    uint32_t threshold, uint32_t* out_score, uint32_t* out_shift,
    uint32_t* out_ranking_key, uint32_t* out_parent_error,
    uint32_t* out_parent_shift, char* error, size_t error_len);

/* Strict child-vs-parent comparison on the same task data: higher shift wins,
 * then lower error. Returns 1 when the child is better, 0 otherwise. */
GLYPH_SCORER_API int32_t glyph_scorer_improves_parent(uint32_t child_error,
                                                      uint32_t child_shift,
                                                      uint32_t parent_error,
                                                      uint32_t parent_shift);

/* Computes the canonical descriptor hash, for callers building a task. */
GLYPH_SCORER_API int32_t glyph_task_hash(
    const char* task_id, size_t task_id_len, uint32_t epoch,
    const uint8_t* mining_seed, const uint8_t* anchor_digest, uint32_t shift_limit,
    uint32_t max_mutations, const uint8_t* targets, size_t targets_len,
    uint8_t* out_hash, char* error, size_t error_len);

/*
 * Context API for callers that manage more than one seed. The context is
 * immutable after creation and may be shared by any number of threads.
 */
GLYPH_SCORER_API int32_t glyph_scorer_context_create(
    const uint8_t* mining_seed, size_t mining_seed_len,
    glyph_scorer_context** out_context, char* error, size_t error_len);
GLYPH_SCORER_API void glyph_scorer_context_destroy(glyph_scorer_context* context);
GLYPH_SCORER_API int32_t glyph_score_context(
    const glyph_scorer_context* context, const uint8_t* targets, size_t targets_len,
    uint32_t shift_limit, const uint8_t* parent_ann, size_t parent_ann_len,
    uint32_t parent_shift, const uint8_t* public_key, const uint8_t* nonce,
    const uint8_t* anchor_digest, uint32_t threshold, uint32_t* out_score,
    uint32_t* out_shift, uint32_t* out_ranking_key, char* error, size_t error_len);
/* Batch ant-walk scoring for the GPU backend. Each nonce is independent and
 * produces its own (error, shift). The parent ANN, targets and public key are
 * shared. Returns GLYPH_SCORER_ERR_BACKEND_UNAVAILABLE when this build has no
 * CUDA device. */
GLYPH_SCORER_API int32_t glyph_scorer_score_batch(
    const glyph_scorer_context* context, const uint8_t* targets, size_t targets_len,
    uint32_t shift_limit, const uint8_t* parent_ann, size_t parent_ann_len,
    uint32_t parent_shift, const uint8_t* public_key, const uint8_t* nonces,
    size_t nonce_count, const uint8_t* anchor_digest, uint32_t* out_errors,
    uint32_t* out_shifts, char* error, size_t error_len);
/* Active-context batch entry point, for callers using glyph_scorer_init(). */
GLYPH_SCORER_API int32_t glyph_scorer_score_batch_active(
    const uint8_t* targets, size_t targets_len, uint32_t shift_limit,
    const uint8_t* parent_ann, size_t parent_ann_len, uint32_t parent_shift,
    const uint8_t* public_key, const uint8_t* nonces, size_t nonce_count,
    const uint8_t* anchor_digest, uint32_t* out_errors, uint32_t* out_shifts,
    char* error, size_t error_len);
/* Structure of a canonical ANN under the active context: backward closure of
 * the control neuron, the output's readout cone outside it, the core slots
 * that read the output, and the free-neuron count. */
GLYPH_SCORER_API int32_t glyph_scorer_ann_shape(
    const uint8_t* ann, size_t ann_len, uint32_t* out_core, uint32_t* out_cone,
    uint32_t* out_readers, uint32_t* out_coupled, uint32_t* out_free, char* error,
    size_t error_len);
/* Exact single-rewire probes under the active context. Every candidate is
 * walked by the CPU reference engine. */
GLYPH_SCORER_API int32_t glyph_scorer_probe(
    const uint8_t* targets, size_t targets_len, uint32_t shift_limit,
    const uint8_t* parent_ann, size_t parent_ann_len, uint32_t parent_shift,
    const uint32_t* slots, const uint32_t* targets_neurons, size_t count,
    uint32_t* out_errors, uint32_t* out_shifts, char* error, size_t error_len);

/* Derives the canonical root ANN for a public key under a context's seed. */
GLYPH_SCORER_API int32_t glyph_scorer_derive_root(
    const glyph_scorer_context* context, const uint8_t* public_key,
    uint8_t* out_ann, size_t out_ann_len, char* error, size_t error_len);

/* Active-context variant of glyph_scorer_derive_root. */
GLYPH_SCORER_API int32_t glyph_scorer_derive_root_active(
    const uint8_t* public_key, uint8_t* out_ann, size_t out_ann_len, char* error,
    size_t error_len);

/*
 * Applies explicit wiring moves to the parent ANN and rates the child at
 * parent_shift with the CPU reference engine (the same walk that scores
 * shares, stopped by advanceShift instead of a nonce walk).
 *
 * slots[i] is a neighbor slot in 0..3071 (neuron * 3 + k); targets_neurons[i]
 * is the new source in 0..1023. count is 1..1024. out_ann is the rewired child
 * in canonical layout (exactly 34816 bytes) and may alias parent_ann.
 */
GLYPH_SCORER_API int32_t glyph_scorer_moves(
    const uint8_t* targets, size_t targets_len, uint32_t shift_limit,
    const uint8_t* parent_ann, size_t parent_ann_len, uint32_t parent_shift,
    const uint32_t* slots, const uint32_t* targets_neurons, size_t count,
    uint32_t* out_error, uint32_t* out_shift, uint8_t* out_ann, size_t out_ann_len,
    char* error, size_t error_len);

/*
 * Decodes the wiring changes a canonical ant nonce proposes for the first
 * `steps` mutation steps: slot = seed % 3072, target = (seed / 3072) % 1024.
 * Out slots/targets hold steps * L entries in walk order; capacity must be at
 * least that. out_changes_per_step receives L.
 */
GLYPH_SCORER_API int32_t glyph_scorer_changes(
    const uint8_t* public_key, const uint8_t* nonce, const uint8_t* anchor_digest,
    uint32_t max_mutations, uint32_t steps, uint32_t* out_slots,
    uint32_t* out_targets, size_t capacity, size_t* out_count,
    uint32_t* out_changes_per_step, char* error, size_t error_len);

/*
 * Readout-only single-rewire probe against a cached control trajectory. Exact
 * for slots on neurons outside the control closure. Out errors/shifts must
 * hold `count` entries. A core-slot candidate is not simulated and receives
 * 0xFFFFFFFF in out_errors. Returns GLYPH_SCORER_ERR_COUPLED when the output
 * is inside the control closure; glyph_scorer_probe is the exact fallback.
 *
 * count is 1..4096.
 */
GLYPH_SCORER_API int32_t glyph_scorer_cprobe(
    const uint8_t* targets, size_t targets_len, uint32_t shift_limit,
    const uint8_t* parent_ann, size_t parent_ann_len, uint32_t parent_shift,
    const uint32_t* slots, const uint32_t* targets_neurons, size_t count,
    uint32_t* out_errors, uint32_t* out_shifts, char* error, size_t error_len);

/*
 * Searches nonces whose walk hash stream carries the wiring changes named by
 * `spec` (qscore grammar: "at:S:s:t,s:t", "cut:S:s,s", "seq:W:Kmax:s:t,s:t";
 * seq requires changes_per_step == 1). Uses the active context's pool.
 *
 * Hits are written in discovery order: out_counters[i], out_ks[i].
 * out_count receives min(want, capacity) written hits; out_tries the nonces
 * tried. GLYPH_SCORER_ERR_DEADLINE means the walk hit its deadline with a
 * partial result.
 */
GLYPH_SCORER_API int32_t glyph_scorer_craft(
    const uint8_t* public_key, const uint8_t* anchor_tick_digest,
    const uint8_t* parent_ann, size_t parent_ann_len, uint32_t changes_per_step,
    uint32_t mutation_budget, const char* spec, size_t spec_len, uint64_t salt,
    uint32_t want, uint64_t max_tries, uint32_t threads, uint32_t deadline_ms,
    uint64_t* out_counters, uint32_t* out_ks, size_t capacity, size_t* out_count,
    uint64_t* out_tries, char* error, size_t error_len);

/* Validates a canonical ANN. Returns 0 or GLYPH_SCORER_ERR_ANN. */
GLYPH_SCORER_API int32_t glyph_scorer_validate_ann(const uint8_t* ann, size_t ann_len,
                                                   char* error, size_t error_len);

/*
 * Validates a nonce. mode: 0 = standalone, 1 = ant. Returns 0 when valid.
 * On valid ant nonces, out_changes_per_step receives L and out_mutation_budget
 * receives K (both may be NULL).
 */
GLYPH_SCORER_API int32_t glyph_scorer_validate_nonce(
    const uint8_t* nonce, size_t nonce_len, uint32_t mode, uint32_t max_mutations,
    uint32_t* out_changes_per_step, uint32_t* out_mutation_budget, char* error,
    size_t error_len);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* GLYPH_SCORER_H */
