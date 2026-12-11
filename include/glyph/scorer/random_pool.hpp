#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

#include "glyph/scorer/constants.hpp"

namespace glyph::scorer {

// The epoch random pool. Derivation is deterministic:
//   state = mining_seed || zero(168)
//   for each 200-byte block: KeccakP1600_Permute_12rounds(state); emit state
// It is ~512 MiB and immutable after construction, so it is safe to share
// between scoring threads and, when a cache path is configured, between
// processes via a read-only file mapping.
class RandomPool {
  public:
    static constexpr std::size_t kBytes = kRandomPoolBytes;

    [[nodiscard]] static std::shared_ptr<const RandomPool> derive(
        const std::uint8_t seed[32]);

    [[nodiscard]] const std::uint8_t* bytes() const noexcept { return bytes_.get(); }
    [[nodiscard]] std::size_t size() const noexcept { return kBytes; }
    [[nodiscard]] const std::array<std::uint8_t, 32>& seed() const noexcept { return seed_; }

    RandomPool(const RandomPool&) = delete;
    RandomPool& operator=(const RandomPool&) = delete;

    explicit RandomPool(const std::uint8_t seed[32]);
    RandomPool(const std::uint8_t seed[32], std::shared_ptr<const std::uint8_t[]> bytes);

  private:

    std::array<std::uint8_t, 32> seed_{};
    std::shared_ptr<const std::uint8_t[]> bytes_;
};

void random2(const std::uint8_t seed[32], const RandomPool& pool, std::uint8_t* out,
             std::size_t output_size) noexcept;

}  // namespace glyph::scorer
