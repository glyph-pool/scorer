#pragma once

#include <cstddef>
#include <cstdint>

namespace glyph::scorer { class RandomPool; }

namespace glyph::scorer::cuda {

bool available();
bool launch(const std::uint8_t* parent_ann, const std::uint8_t* targets,
            std::size_t targets_len, std::uint32_t shift_limit,
            std::uint32_t parent_shift, const std::uint64_t* seeds,
            const std::uint8_t* nonces, std::size_t nonce_count,
            std::uint32_t control, std::uint32_t output, std::uint32_t* errors,
            std::uint32_t* shifts, int device);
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

}  // namespace glyph::scorer::cuda
