// Context-taking neuron operations shared by the HTTP service and the C ABI.
//
// - ann_shape / readout_cone_slots: the control closure and output readout
//   cone used by the decoupling planner.
// - rate_moves: apply explicit wiring moves and rate the child at a shift.
// - decode_changes: what wiring changes a canonical ant nonce proposes.
// - cprobe_rewires: qscore's readout-only probe against a cached control
//   trajectory, exact for rewires outside the control closure.
//
// Nothing here re-implements the walk or the mutation law: the exact probes use
// glyph::scorer::detail::ProductionEngine, the same scalar reference engine
// src/core/probe.cpp and src/core/scorer.cpp walk.

#include "glyph/scorer/neuron.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

#include "glyph/scorer/detail/bpp9000.hpp"
#include "glyph/scorer/keccak.hpp"
#include "glyph/scorer/nonce.hpp"
#include "glyph/scorer/random_pool.hpp"

namespace glyph::scorer {
namespace {

using Closure = std::array<bool, kPopulation>;

Closure closure(const Ann& ann, std::uint32_t start, const Closure* stop) noexcept {
    Closure seen{};
    std::array<std::uint32_t, kPopulation> stack{};
    std::size_t top = 0;
    seen[start] = true;
    stack[top++] = start;
    while (top > 0) {
        const std::uint32_t neuron = stack[--top];
        for (std::uint32_t k = 0; k < kNeighborsPerNeuron; ++k) {
            const std::uint32_t source = ann.neighbor[neuron * kNeighborsPerNeuron + k];
            if ((stop == nullptr || !(*stop)[source]) && !seen[source]) {
                seen[source] = true;
                stack[top++] = source;
            }
        }
    }
    return seen;
}

std::uint32_t count(const Closure& set) noexcept {
    std::uint32_t total = 0;
    for (bool value : set) total += value ? 1U : 0U;
    return total;
}

// Cached control trajectory: row 0 is the start state, row t the state after
// tick t, for the control's backward closure only.
struct CoreCache {
    Closure core{};
    std::array<std::uint32_t, kPopulation> index{};
    std::vector<std::uint32_t> list;
    std::vector<std::uint8_t> values;  // rows x |core|
    std::vector<std::uint32_t> emits;  // absolute emit tick of each output
    bool timed_out = false;
    std::size_t rows = 0;

    [[nodiscard]] std::size_t width() const noexcept { return list.size(); }
};

CoreCache build_core_cache(const Context& context, const Ann& parent,
                           std::uint32_t shift_limit) {
    CoreCache cache;
    cache.core = closure(parent, context.control_index(), nullptr);
    cache.list.reserve(kPopulation);
    for (std::uint32_t n = 0; n < kPopulation; ++n) {
        if (!cache.core[n]) continue;
        cache.index[n] = static_cast<std::uint32_t>(cache.list.size());
        cache.list.push_back(n);
    }

    std::array<std::uint8_t, kPopulation> current{};
    std::array<std::uint8_t, kPopulation> next{};
    for (std::uint32_t n : cache.list) current[n] = parent.initial[n];

    auto push_row = [&] {
        for (std::uint32_t n : cache.list) cache.values.push_back(current[n]);
        ++cache.rows;
    };
    push_row();

    const std::uint64_t need = static_cast<std::uint64_t>(shift_limit) + kWindowWidth;
    std::uint64_t ticks = 0;
    while (cache.emits.size() < need) {
        if (++ticks >= kMaxNumberOfTicks) {
            cache.timed_out = true;
            break;
        }
        for (std::uint32_t n : cache.list) {
            const std::uint64_t base = static_cast<std::uint64_t>(n) * kNeighborsPerNeuron;
            const std::uint64_t lane =
                static_cast<std::uint64_t>(current[parent.neighbor[base + 0]]) +
                3ULL * static_cast<std::uint64_t>(current[parent.neighbor[base + 1]]) +
                9ULL * static_cast<std::uint64_t>(current[parent.neighbor[base + 2]]);
            next[n] = parent.lut[n * kLutSize + lane];
        }
        for (std::uint32_t n : cache.list) current[n] = next[n];
        push_row();
        if (current[context.control_index()] != 2) {
            cache.emits.push_back(static_cast<std::uint32_t>(ticks));
        }
    }
    return cache;
}

// Rating of `parent` with one rewired slot, replaying only the output's
// readout cone and reading core neurons from the cached trajectory. Mirrors
// core advanceShift()/score() for all rewires outside the control closure.
Rating cone_rate(const CoreCache& cache, std::span<const std::uint8_t> targets,
                 const Ann& parent, std::uint32_t output, std::uint32_t slot,
                 std::uint32_t target, std::uint32_t shift0,
                 std::uint32_t shift_limit) noexcept {
    Ann modified = parent;
    modified.neighbor[slot] = static_cast<std::uint16_t>(target);

    const Closure cone = closure(modified, output, &cache.core);
    std::vector<std::uint32_t> list;
    list.reserve(kPopulation);
    for (std::uint32_t n = 0; n < kPopulation; ++n) {
        if (cone[n] && !cache.core[n]) list.push_back(n);
    }
    if (list.empty()) return Rating::worst();

    std::array<std::uint8_t, kPopulation> current{};
    std::array<std::uint8_t, kPopulation> next{};
    for (std::uint32_t n : list) current[n] = modified.initial[n];

    std::vector<std::uint8_t> outputs;
    outputs.reserve(cache.emits.size());
    const std::size_t width = cache.width();
    std::size_t emit = 0;
    for (std::size_t t = 1; t < cache.rows && emit < cache.emits.size(); ++t) {
        const std::uint8_t* previous = cache.values.data() + (t - 1) * width;
        auto value = [&](std::uint32_t source) -> std::uint32_t {
            return cache.core[source] ? previous[cache.index[source]] : current[source];
        };
        for (std::uint32_t n : list) {
            const std::uint64_t base = static_cast<std::uint64_t>(n) * kNeighborsPerNeuron;
            const std::uint64_t lane = value(modified.neighbor[base + 0]) +
                                       3 * value(modified.neighbor[base + 1]) +
                                       9 * value(modified.neighbor[base + 2]);
            next[n] = modified.lut[n * kLutSize + lane];
        }
        for (std::uint32_t n : list) current[n] = next[n];
        if (cache.emits[emit] == t) {
            outputs.push_back(cache.core[output]
                                  ? cache.values[t * width + cache.index[output]]
                                  : current[output]);
            ++emit;
        }
    }

    std::vector<std::uint32_t> prefix(outputs.size() + 1, 0);
    for (std::size_t i = 0; i < outputs.size(); ++i) {
        prefix[i + 1] = prefix[i] + (outputs[i] != targets[i] ? 1U : 0U);
    }
    // qscore compares against the target stream at the same absolute emit
    // index; the caller passes the task targets for the frames it grades.
    std::uint64_t shift = shift0;
    for (;;) {
        std::uint32_t error;
        if (shift + kWindowWidth > outputs.size()) {
            error = Rating::kInvalidError;  // core would hit the tick limit
        } else {
            error = prefix[shift + kWindowWidth] - prefix[shift];
        }
        if (error > kAdvanceThreshold || shift >= shift_limit) {
            return Rating{error, static_cast<std::uint32_t>(shift)};
        }
        ++shift;
    }
}

}  // namespace

AnnShape ann_shape(const Context& context, const Ann& ann) noexcept {
    AnnShape shape;
    const Closure core = closure(ann, context.control_index(), nullptr);
    const Closure cone = closure(ann, context.output_index(), &core);
    std::uint32_t readers = 0;
    for (std::uint32_t n = 0; n < kPopulation; ++n) {
        if (!core[n]) continue;
        for (std::uint32_t k = 0; k < kNeighborsPerNeuron; ++k) {
            if (ann.neighbor[n * kNeighborsPerNeuron + k] == context.output_index()) {
                ++readers;
            }
        }
    }
    shape.core = count(core);
    shape.cone = count(cone);
    shape.readers = readers;
    shape.coupled = core[context.output_index()] ? 1U : 0U;
    shape.free = static_cast<std::uint32_t>(kPopulation) - shape.core - shape.cone;
    return shape;
}

bool rate_moves(const Context& context, std::span<const std::uint8_t> targets,
                std::uint32_t shift_limit, const Ann& parent,
                std::uint32_t parent_shift, std::span<const Move> moves,
                MoveResult& out, const Deadline& deadline) noexcept {
    if (shift_limit > kShiftCap || parent_shift > shift_limit) return false;
    if (targets.size() != kWindowWidth + shift_limit) return false;
    if (moves.empty()) return false;
    for (std::uint8_t value : targets) {
        if (value > 2) return false;
    }
    Ann modified = parent;
    for (const Move& move : moves) {
        if (move.slot >= kPopulation * kNeighborsPerNeuron || move.target >= kPopulation) {
            return false;
        }
        modified.neighbor[move.slot] = static_cast<std::uint16_t>(move.target);
    }

    detail::ProductionEngine engine;
    engine.configure(&context.pool(), context.control_index(), context.output_index());
    if (!engine.load_targets(targets.data(), static_cast<std::uint32_t>(targets.size()),
                             shift_limit)) {
        return false;
    }
    detail::ProductionBasicAnn basic;
    basic.neighbor = modified.neighbor;
    basic.initial = modified.initial;
    basic.lut = modified.lut;
    engine.expand(basic);
    engine.set_shift(parent_shift);
    const Rating rating = engine.advance_shift(deadline);
    if (!rating.valid()) return false;
    out.rating = rating;
    out.ann = modified;
    return true;
}

bool decode_changes(const Context& context,
                    const std::array<std::uint8_t, 32>& public_key,
                    const std::array<std::uint8_t, 32>& nonce,
                    const std::array<std::uint8_t, 32>& anchor_tick_digest,
                    std::uint32_t max_mutations, std::uint32_t steps,
                    Changes& out) {
    NonceInfo info{};
    if (validate_nonce(nonce.data(), nonce.size(), NonceMode::Ant, max_mutations, &info) !=
        NonceError::None) {
        return false;
    }
    if (steps == 0 || steps > kNumberOfMutations) return false;
    if (info.changes_per_step == 0 || info.changes_per_step > kMaxChangesPerStep) return false;

    std::uint8_t combined[96];
    std::memcpy(combined, public_key.data(), 32);
    std::memcpy(combined + 32, nonce.data(), 32);
    combined[32] = 0;
    combined[33] = 0;
    combined[34] = 0;
    std::memcpy(combined + 64, anchor_tick_digest.data(), 32);
    std::uint8_t hash[32];
    kangaroo_twelve_32(combined, sizeof(combined), hash);

    std::array<std::uint64_t, detail::ProductionEngine::kMutationSeeds> seeds{};
    random2(hash, context.pool(), reinterpret_cast<std::uint8_t*>(seeds.data()),
            sizeof(seeds));

    const std::uint32_t per_step = info.changes_per_step;
    out.changes_per_step = per_step;
    out.changes.clear();
    out.changes.reserve(static_cast<std::size_t>(steps) * per_step);
    for (std::uint32_t step = 0; step < steps; ++step) {
        for (std::uint32_t i = 0; i < per_step; ++i) {
            const std::uint64_t seed =
                seeds[static_cast<std::size_t>(step) * kMaxChangesPerStep + i];
            out.changes.push_back(WiringChange{
                static_cast<std::uint32_t>(seed % (kPopulation * kNeighborsPerNeuron)),
                static_cast<std::uint32_t>((seed / (kPopulation * kNeighborsPerNeuron)) %
                                           kPopulation)});
        }
    }
    return true;
}

ProbeStatus cprobe_rewires(const Context& context, std::span<const std::uint8_t> targets,
                           std::uint32_t shift_limit, const Ann& parent,
                           std::uint32_t parent_shift, std::span<const Move> moves,
                           std::span<std::uint32_t> out_errors,
                           std::span<std::uint32_t> out_shifts) {
    if (shift_limit > kShiftCap || parent_shift > shift_limit) {
        return ProbeStatus::InvalidInput;
    }
    if (targets.size() != kWindowWidth + shift_limit) return ProbeStatus::InvalidInput;
    for (std::uint8_t value : targets) {
        if (value > 2) return ProbeStatus::InvalidInput;
    }
    if (moves.empty() || out_errors.size() < moves.size() ||
        out_shifts.size() < moves.size()) {
        return ProbeStatus::InvalidInput;
    }
    for (const Move& move : moves) {
        if (move.slot >= kPopulation * kNeighborsPerNeuron || move.target >= kPopulation) {
            return ProbeStatus::InvalidInput;
        }
    }

    const CoreCache cache = build_core_cache(context, parent, shift_limit);
    const std::uint32_t output = context.output_index();
    if (cache.core[output]) return ProbeStatus::Coupled;

    for (std::size_t i = 0; i < moves.size(); ++i) {
        const Move& move = moves[i];
        if (cache.core[move.slot / kNeighborsPerNeuron]) {
            // Core slots need the full simulation: report the sentinel so the
            // caller falls back to glyph_scorer_probe.
            out_errors[i] = Rating::kInvalidError;
            out_shifts[i] = parent_shift;
            continue;
        }
        const Rating rating =
            cone_rate(cache, targets, parent, output, move.slot, move.target,
                      parent_shift, shift_limit);
        out_errors[i] = rating.error;
        out_shifts[i] = rating.shift;
    }
    return ProbeStatus::Ok;
}

std::vector<std::uint32_t> readout_cone_slots(const Context& context,
                                              const Ann& parent) {
    std::vector<std::uint32_t> slots;
    const Closure core = closure(parent, context.control_index(), nullptr);
    if (core[context.output_index()]) return slots;
    const Closure cone = closure(parent, context.output_index(), &core);
    for (std::uint32_t n = 0; n < kPopulation; ++n) {
        if (!cone[n] || core[n]) continue;
        for (std::uint32_t k = 0; k < kNeighborsPerNeuron; ++k) {
            slots.push_back(static_cast<std::uint32_t>(n * kNeighborsPerNeuron + k));
        }
    }
    return slots;
}

}  // namespace glyph::scorer
