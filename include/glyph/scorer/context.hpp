#pragma once

#include <array>
#include <cstdint>
#include <memory>

#include "glyph/scorer/random_pool.hpp"

namespace glyph::scorer {

// Immutable per-mining-seed scoring context: the random pool plus the global
// control/output neurons derived from the seed. All members are const after
// construction, so one context may be shared by any number of scoring threads.
class Context {
  public:
    [[nodiscard]] static std::shared_ptr<const Context> create(
        const std::uint8_t mining_seed[32]);

    [[nodiscard]] const RandomPool& pool() const noexcept { return *pool_; }
    [[nodiscard]] const std::array<std::uint8_t, 32>& mining_seed() const noexcept {
        return mining_seed_;
    }
    [[nodiscard]] std::uint32_t control_index() const noexcept { return control_index_; }
    [[nodiscard]] std::uint32_t output_index() const noexcept { return output_index_; }

    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;

  private:
    Context(const std::uint8_t mining_seed[32],
            std::shared_ptr<const RandomPool> pool);

    std::array<std::uint8_t, 32> mining_seed_{};
    std::shared_ptr<const RandomPool> pool_;
    std::uint32_t control_index_ = 0;
    std::uint32_t output_index_ = 0;
};

}  // namespace glyph::scorer
