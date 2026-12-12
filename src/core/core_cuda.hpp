#pragma once

#include <cstddef>
#include <cstdint>

namespace glyph::scorer { class RandomPool; }

namespace glyph::scorer::cuda {

bool available();

// Cached scoring path: process-wide, per-device grow-only buffer buckets and
// one non-blocking stream per device. Falls back to `launch_uncached` once when
// the cache cannot allocate.
bool launch(const std::uint8_t* parent_ann, const std::uint8_t* targets,
            std::size_t targets_len, std::uint32_t shift_limit,
            std::uint32_t parent_shift, const std::uint64_t* seeds,
            const std::uint8_t* nonces, std::size_t nonce_count,
            std::uint32_t control, std::uint32_t output, std::uint32_t* errors,
            std::uint32_t* shifts, int device);

// Allocate-per-call reference path, retained as the recoverable fallback and
// used by the equivalence tests. This is the pre-cache implementation.
bool launch_uncached(const std::uint8_t* parent_ann, const std::uint8_t* targets,
                     std::size_t targets_len, std::uint32_t shift_limit,
                     std::uint32_t parent_shift, const std::uint64_t* seeds,
                     const std::uint8_t* nonces, std::size_t nonce_count,
                     std::uint32_t control, std::uint32_t output,
                     std::uint32_t* errors, std::uint32_t* shifts, int device);

bool parent_rating(const std::uint8_t* parent_ann, const std::uint8_t* targets,
                   std::size_t targets_len, std::uint32_t shift_limit,
                   std::uint32_t parent_shift, std::uint32_t control,
                   std::uint32_t output, std::uint32_t* errors,
                   std::uint32_t* shifts, int device);

bool score_batch(const std::uint8_t* parent_ann, const std::uint8_t* targets,
                 std::size_t targets_len, std::uint32_t shift_limit,
                 std::uint32_t parent_shift, const std::uint8_t* public_key,
                 const std::uint8_t* nonces, std::size_t nonce_count,
                 const std::uint8_t* anchor_tick_digest, const RandomPool& pool,
                 std::uint32_t control, std::uint32_t output, std::uint32_t* errors,
                 std::uint32_t* shifts);

// Test/reference variant of `score_batch` that always uses the
// allocate-per-call path, including the multi-device split.
bool score_batch_uncached(const std::uint8_t* parent_ann, const std::uint8_t* targets,
                          std::size_t targets_len, std::uint32_t shift_limit,
                          std::uint32_t parent_shift, const std::uint8_t* public_key,
                          const std::uint8_t* nonces, std::size_t nonce_count,
                          const std::uint8_t* anchor_tick_digest,
                          const RandomPool& pool, std::uint32_t control,
                          std::uint32_t output, std::uint32_t* errors,
                          std::uint32_t* shifts);

// Process-wide cache limit. `cache_budget_bytes()` reads
// GLYPH_SCORER_CUDA_CACHE_MB (default 512 MiB, 0 disables retention) once.
[[nodiscard]] std::size_t cache_budget_bytes();
void set_cache_limit(std::size_t bytes);
[[nodiscard]] std::size_t cache_limit();

// Testing aid: fail the next `failures` cached allocations so the
// allocate-per-call fallback can be compared with the cached path.
void set_cache_allocation_failures(std::uint32_t failures);

// Number of sticky CUDA faults observed since process start. Each fault emits
// one `scorer.cuda_fatal` record and poisons the device until its next use.
[[nodiscard]] std::uint64_t fatal_count();

}  // namespace glyph::scorer::cuda
