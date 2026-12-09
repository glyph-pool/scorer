#include "glyph/scorer/context.hpp"

#include <cstring>

#include "glyph/scorer/keccak.hpp"

namespace glyph::scorer {

Context::Context(const std::uint8_t mining_seed[32],
                 std::shared_ptr<const RandomPool> pool)
    : pool_(std::move(pool)) {
    std::memcpy(mining_seed_.data(), mining_seed, mining_seed_.size());

    std::uint8_t seed_hash[32];
    kangaroo_twelve_32(mining_seed_.data(), mining_seed_.size(), seed_hash);
    std::uint64_t material[8] = {};
    random2(seed_hash, *pool_, reinterpret_cast<std::uint8_t*>(material), sizeof(material));

    control_index_ = static_cast<std::uint32_t>(material[0] % kPopulation);
    std::uint32_t output = static_cast<std::uint32_t>(material[1] % kPopulation);
    if (output == control_index_) {
        output = static_cast<std::uint32_t>((output + 1) % kPopulation);
    }
    output_index_ = output;
}

std::shared_ptr<const Context> Context::create(const std::uint8_t mining_seed[32]) {
    auto pool = RandomPool::derive(mining_seed);
    return std::shared_ptr<const Context>(new Context(mining_seed, std::move(pool)));
}

}  // namespace glyph::scorer
