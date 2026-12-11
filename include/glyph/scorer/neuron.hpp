#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "glyph/scorer/ann.hpp"
#include "glyph/scorer/context.hpp"
#include "glyph/scorer/deadline.hpp"
#include "glyph/scorer/rating.hpp"

namespace glyph::scorer {

// Structure of a canonical ANN under a scoring context: the backward closure
// of the control neuron, the output's readout cone outside it, the core slots
// that read the output, and the free-neuron count. Identical to the numbers
// glyph_scorer_ann_shape reports.
struct AnnShape {
    std::uint32_t core = 0;     // neurons in the control's backward closure
    std::uint32_t cone = 0;     // output closure neurons outside core
    std::uint32_t readers = 0;  // core links whose source is the output
    std::uint32_t coupled = 0;  // 1 when the output is in the control closure
    std::uint32_t free = 0;     // population - core - cone
};

[[nodiscard]] AnnShape ann_shape(const Context& context, const Ann& ann) noexcept;

// One explicit wiring rewire: neighbor slot (neuron * 3 + k) reads target.
struct Move {
    std::uint32_t slot = 0;
    std::uint32_t target = 0;
};

struct MoveResult {
    Rating rating{};
    Ann ann{};
};

// Applies explicit wiring moves to `parent` and rates the result at
// `parent_shift` with the same scalar reference engine that scores shares.
// Returns false on invalid dimensions, an out-of-range move, or a network the
// engine cannot rate (tick limit).
[[nodiscard]] bool rate_moves(const Context& context,
                              std::span<const std::uint8_t> targets,
                              std::uint32_t shift_limit, const Ann& parent,
                              std::uint32_t parent_shift, std::span<const Move> moves,
                              MoveResult& out,
                              const Deadline& deadline = Deadline::none()) noexcept;

struct WiringChange {
    std::uint32_t slot = 0;
    std::uint32_t target = 0;
};

struct Changes {
    std::uint32_t changes_per_step = 0;
    // steps * changes_per_step entries in walk order.
    std::vector<WiringChange> changes;
};

// Decodes the wiring changes a canonical ant nonce proposes for the first
// `steps` mutation steps. The derivation is core's: K12(public_key ||
// nonce[0..2]=0 || anchor) feeds random2 over the context pool. Returns false
// for a non-canonical nonce, an out-of-range step count, or no context pool.
[[nodiscard]] bool decode_changes(
    const Context& context, const std::array<std::uint8_t, 32>& public_key,
    const std::array<std::uint8_t, 32>& nonce,
    const std::array<std::uint8_t, 32>& anchor_tick_digest,
    std::uint32_t max_mutations, std::uint32_t steps, Changes& out);

enum class ProbeStatus {
    Ok = 0,
    InvalidInput,
    Coupled,   // the output is in the control closure; cprobe does not apply
    Internal,
};

// Readout-only single-rewire probe against a cached control trajectory. Exact
// for slots on neurons outside the control closure; core-slot candidates are
// not simulated and are reported as Rating::kInvalidError.
[[nodiscard]] ProbeStatus cprobe_rewires(
    const Context& context, std::span<const std::uint8_t> targets,
    std::uint32_t shift_limit, const Ann& parent, std::uint32_t parent_shift,
    std::span<const Move> moves, std::span<std::uint32_t> out_errors,
    std::span<std::uint32_t> out_shifts);

// Slots (neuron * 3 + k) belonging to neurons in the output's readout cone
// outside the control closure. Empty when the output is coupled or the ANN is
// invalid.
[[nodiscard]] std::vector<std::uint32_t> readout_cone_slots(const Context& context,
                                                            const Ann& parent);

// Exact single-rewire probe shared with glyph_scorer_probe (src/core/probe.cpp).
[[nodiscard]] bool probe_rewires(const Context& context, const std::uint8_t* targets,
                                 std::size_t targets_len, std::uint32_t shift_limit,
                                 const std::uint8_t* parent_ann,
                                 std::uint32_t parent_shift, const std::uint32_t* slots,
                                 const std::uint32_t* targets_neurons, std::size_t count,
                                 std::uint32_t* errors, std::uint32_t* shifts);

}  // namespace glyph::scorer
