#include <cstring>
// Exact single-rewire probe. This is the CPU reference for the decoupling
// planner: every candidate network is expanded and walked by the same scalar
// engine that scores shares, so the planner can never admit a predicted child
// the pool would reject.

#include "glyph/scorer/context.hpp"
#include "glyph/scorer/detail/bpp9000.hpp"

namespace glyph::scorer {

bool probe_rewires(const Context& context, const std::uint8_t* targets,
                   std::size_t targets_len, std::uint32_t shift_limit,
                   const std::uint8_t* parent_ann, std::uint32_t parent_shift,
                   const std::uint32_t* slots, const std::uint32_t* targets_neurons,
                   std::size_t count, std::uint32_t* errors,
                   std::uint32_t* shifts) {
    if (targets_len != static_cast<std::size_t>(kWindowWidth) + shift_limit ||
        shift_limit > kShiftCap || parent_shift > shift_limit || count == 0) {
        return false;
    }
    detail::ProductionEngine engine;
    engine.configure(&context.pool(), context.control_index(), context.output_index());
    if (!engine.load_targets(targets, static_cast<std::uint32_t>(targets_len), shift_limit)) {
        return false;
    }
    detail::ProductionBasicAnn parent{};
    std::memcpy(parent.neighbor.data(), parent_ann, parent.neighbor.size() * sizeof(std::uint16_t));
    const std::uint8_t* initial = parent_ann + parent.neighbor.size() * sizeof(std::uint16_t);
    std::memcpy(parent.initial.data(), initial, parent.initial.size());
    std::memcpy(parent.lut.data(), initial + parent.initial.size(), parent.lut.size());
    for (std::size_t i = 0; i < count; ++i) {
        detail::ProductionBasicAnn candidate = parent;
        if (slots[i] >= candidate.neighbor.size() || targets_neurons[i] >= kPopulation) {
            return false;
        }
        candidate.neighbor[slots[i]] = static_cast<std::uint16_t>(targets_neurons[i]);
        engine.expand(candidate);
        engine.set_shift(parent_shift);
        const auto rating = engine.advance_shift();
        if (!rating.valid()) return false;
        errors[i] = rating.error;
        shifts[i] = rating.shift;
    }
    return true;
}

}  // namespace glyph::scorer
