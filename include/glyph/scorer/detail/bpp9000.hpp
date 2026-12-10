#pragma once

// Deterministic scalar bpp9000 engine, templated on the pinned parameter set so
// tests can exercise the same code with small parameters. The production
// instantiation is ProductionEngine at the bottom of this header, used by
// src/core/scorer.cpp for the scalar path.
//
// Algorithm source: qubic/core v1.316.0 src/mining/score_bpp9000.h and its
// independent reference test/score_bpp9000_reference.h. The rolling-frame
// advance mirrors core's AVX-512 advanceShift: one replay from tick 0 per
// network, a ring of the last `windowWidth` wrong-output bits, and a frame stop
// when the window error exceeds advanceThreshold or the frame reaches
// shiftLimit. It is bit-identical to calling score() once per frame.

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "glyph/scorer/constants.hpp"
#include "glyph/scorer/deadline.hpp"
#include "glyph/scorer/keccak.hpp"
#include "glyph/scorer/nonce.hpp"
#include "glyph/scorer/random_pool.hpp"
#include "glyph/scorer/detail/tick_avx2.hpp"
#include "glyph/scorer/rating.hpp"

namespace glyph::scorer::detail {

template <typename P>
struct BasicAnn {
    std::array<std::uint16_t, P::numberOfLinks> neighbor{};
    std::array<std::uint8_t, P::populationThreshold> initial{};
    std::array<std::uint8_t, P::populationThreshold * P::lutSize> lut{};
};

template <typename P>
class Bpp9000Engine {
  public:
    static constexpr std::uint64_t kPopulation = P::populationThreshold;
    static constexpr std::uint64_t kNeighbors = P::numberOfNeighbors;
    static constexpr std::uint64_t kLutSize = P::lutSize;
    static constexpr std::uint64_t kLinks = P::numberOfLinks;
    static constexpr std::uint64_t kWindow = P::windowWidth;
    static constexpr std::uint64_t kShiftCap = P::shiftCap;
    static constexpr std::uint64_t kMaxTicks = P::maxNumberOfTicks;
    static constexpr std::uint64_t kMutations = P::numberOfMutations;
    static constexpr std::uint64_t kMaxChanges = P::maxChangesPerStep;
    static constexpr std::uint32_t kAdvanceThreshold = P::advanceThreshold;
    static constexpr std::uint64_t kMaxTargets = P::windowWidth + P::shiftCap;
    static constexpr std::uint64_t kMutationSeeds =
        ((P::numberOfMutations * P::maxChangesPerStep * sizeof(std::uint64_t) + 63) / 64) * 64 /
        sizeof(std::uint64_t);

    static_assert(P::numberOfNeighbors == 3, "the LUT index is hardcoded for 3 neighbours");
    static_assert(P::numberOfOutputNeurons == 1, "only output neuron 0 is graded");
    static_assert(P::populationThreshold % 16 == 0,
                  "population must be a multiple of 16 for the root-material draw");
    static_assert(P::populationThreshold <= 65536, "neighbour indices are 16-bit");
    static_assert(P::advanceThreshold < P::windowWidth, "advance gate must fit in a frame");
    static_assert(P::shiftCap >= 1 && P::shiftCap <= P::windowWidth,
                  "shift cap must keep the last frame inside the target sequence");
    static_assert(P::windowWidth >= 1, "window must be positive");

    struct RootMaterial {
        std::array<std::uint8_t, P::populationThreshold * P::lutSize> lut{};
        std::array<std::uint8_t, P::populationThreshold> start{};
        std::array<std::uint64_t, P::numberOfLinks> wire{};
    };
    static_assert(sizeof(RootMaterial) ==
                      P::populationThreshold * P::lutSize + P::populationThreshold +
                          P::numberOfLinks * sizeof(std::uint64_t),
                  "RootMaterial must be padding-free");
    static_assert(sizeof(RootMaterial) % 64 == 0,
                  "root-material draw must be 64-byte aligned for random2");

    enum class Abort {
        None = 0,
        Deadline,
        TickLimit,
    };

    void configure(const RandomPool* pool, std::uint32_t control_index,
                   std::uint32_t output_index) noexcept {
        pool_ = pool;
        control_index_ = control_index;
        output_index_ = output_index;
    }

    [[nodiscard]] bool load_targets(const std::uint8_t* targets, std::uint32_t targets_len,
                                    std::uint32_t shift_limit) noexcept {
        if (shift_limit > kShiftCap) return false;
        if (targets_len != kWindow + shift_limit) return false;
        for (std::uint32_t i = 0; i < targets_len; ++i) {
            if (targets[i] > 2) return false;
        }
        std::memset(targets_.data(), 0, targets_.size());
        if (targets_len) std::memcpy(targets_.data(), targets, targets_len);
        shift_limit_ = shift_limit;
        return true;
    }

    // Builds the identity root network: RootMaterial -> canonical trits and
    // indices. The caller must have configured control/output (they do not
    // depend on the root material).
    [[nodiscard]] BasicAnn<P> derive_root(const std::uint8_t public_key[32]) noexcept {
        derive_root_material(public_key);
        for (std::uint64_t i = 0; i < kPopulation * kLutSize; ++i) {
            lut_[i] = static_cast<std::uint8_t>(root_material_.lut[i] % 3);
        }
        for (std::uint64_t n = 0; n < kPopulation; ++n) {
            initial_[n] = static_cast<std::uint8_t>(root_material_.start[n] % 3);
        }
        for (std::uint64_t i = 0; i < kLinks; ++i) {
            neighbor_[i] = static_cast<std::uint16_t>(root_material_.wire[i] % kPopulation);
        }
        rebuild_caches();
        BasicAnn<P> out;
        out.neighbor = neighbor_;
        out.initial = initial_;
        out.lut = lut_;
        return out;
    }

    // Ant-colony walk from the parent network. Nonce must be canonical for ant
    // mode and nonce[2] <= max_mutations. Returns an invalid rating without a
    // numeric score when the nonce, parent shift, topology, or deadline fails.
    [[nodiscard]] Rating score_ant(const BasicAnn<P>& parent, std::uint32_t parent_shift,
                                   const std::uint8_t public_key[32],
                                   const std::uint8_t nonce[32],
                                   const std::uint8_t anchor_tick_digest[32],
                                   std::uint32_t max_mutations,
                                   const Deadline& deadline) noexcept {
        abort_ = Abort::None;
        parent_rating_ = Rating::worst();

        NonceInfo info{};
        if (validate_nonce(nonce, 32, NonceMode::Ant, max_mutations, &info) != NonceError::None) {
            return Rating::worst();
        }
        if (!pool_ || parent_shift > shift_limit_) return Rating::worst();

        neighbor_ = parent.neighbor;
        initial_ = parent.initial;
        lut_ = parent.lut;
        if (!validate_topology()) return Rating::worst();
        rebuild_caches();

        derive_mutation_seeds(public_key, nonce, anchor_tick_digest);
        shift_ = parent_shift;
        return compute_from_current(info.changes_per_step, info.mutation_budget, info.mode, deadline);
    }

    // Score a network that is already expanded in the working arrays. Used by
    // tests; production entry points use score_ant.
    [[nodiscard]] Rating advance_shift(const Deadline& deadline = Deadline::none()) noexcept {
        return advance_impl(deadline);
    }

    void expand(const BasicAnn<P>& ann) noexcept {
        neighbor_ = ann.neighbor;
        initial_ = ann.initial;
        lut_ = ann.lut;
        rebuild_caches();
    }

    [[nodiscard]] Rating parent_rating() const noexcept { return parent_rating_; }
    [[nodiscard]] Abort abort_reason() const noexcept { return abort_; }
    [[nodiscard]] std::uint64_t shift() const noexcept { return shift_; }

    void set_shift(std::uint64_t s) noexcept { shift_ = s; }
    void set_simd_enabled(bool enabled) noexcept { simd_enabled_ = enabled; }
    void begin_ticks_for_test() noexcept {
        std::memcpy(out_.data(), initial_.data(), static_cast<std::size_t>(kPopulation));
    }
    void tick_for_test() noexcept { tick(); }
    // Scalar output collector used to build a high-acceptance/worst-shift
    // differential fixture. Returns up to count emitted output trits.
    [[nodiscard]] std::vector<std::uint8_t> collect_outputs_for_test(
        std::uint64_t count) {
        std::vector<std::uint8_t> outputs;
        outputs.reserve(static_cast<std::size_t>(count));
        std::memcpy(out_.data(), initial_.data(), static_cast<std::size_t>(kPopulation));
        std::uint64_t ticks = 0;
        while (outputs.size() < count) {
            ++ticks;
            if (ticks >= kMaxTicks) break;
            std::memcpy(prev_.data(), out_.data(), static_cast<std::size_t>(kPopulation));
            tick_scalar_body();
            if (out_[control_index_] != 2) {
                outputs.push_back(out_[output_index_]);
            }
        }
        return outputs;
    }
    void mutate_for_test(std::uint32_t mode, std::uint64_t seed) noexcept {
        mutate(mode, seed);
    }
    struct TraceEntry {
        std::uint64_t step;
        std::uint32_t error;
        std::uint32_t shift;
        bool accepted;
    };
    void set_trace(std::vector<TraceEntry>* trace) noexcept { trace_ = trace; }
    [[nodiscard]] const std::array<std::uint8_t, kPopulation>& output_for_test() const noexcept {
        return out_;
    }
    [[nodiscard]] bool simd_active() const noexcept {
        return simd_enabled_ && avx2_available();
    }

  private:
    void derive_root_material(const std::uint8_t seed[32]) noexcept {
        std::uint8_t hash[32];
        kangaroo_twelve_32(seed, 32, hash);
        random2(hash, *pool_, reinterpret_cast<std::uint8_t*>(&root_material_),
                sizeof(root_material_));
    }

    void derive_mutation_seeds(const std::uint8_t public_key[32],
                               const std::uint8_t nonce[32],
                               const std::uint8_t anchor_tick_digest[32]) noexcept {
        std::uint8_t combined[96];
        std::memcpy(combined, public_key, 32);
        std::memcpy(combined + 32, nonce, 32);
        combined[32] = 0;
        combined[33] = 0;
        combined[34] = 0;
        std::memcpy(combined + 64, anchor_tick_digest, 32);
        std::uint8_t hash[32];
        kangaroo_twelve_32(combined, 96, hash);
        random2(hash, *pool_, reinterpret_cast<std::uint8_t*>(mutation_seed_.data()),
                sizeof(mutation_seed_));
    }

    [[nodiscard]] bool validate_topology() const noexcept {
        if (control_index_ >= kPopulation || output_index_ >= kPopulation ||
            control_index_ == output_index_) {
            return false;
        }
        for (std::uint64_t i = 0; i < kLinks; ++i) {
            if (neighbor_[i] >= kPopulation) return false;
        }
        for (std::uint64_t n = 0; n < kPopulation; ++n) {
            if (initial_[n] > 2) return false;
        }
        for (std::uint64_t i = 0; i < kPopulation * kLutSize; ++i) {
            if (lut_[i] > 2) return false;
        }
        return true;
    }

    void rebuild_caches() noexcept {
        for (std::uint64_t n = 0; n < kPopulation; ++n) {
            slot0_[n] = neighbor_[n * kNeighbors + 0];
            slot1_[n] = neighbor_[n * kNeighbors + 1];
            slot2_[n] = neighbor_[n * kNeighbors + 2];
        }
        for (std::uint64_t i = 0; i < kPopulation * kLutSize; ++i) {
            lut32_[i] = lut_[i];
        }
        caches_valid_ = true;
    }

    void tick() noexcept {
        if (!caches_valid_) rebuild_caches();
        std::memcpy(prev_.data(), out_.data(), static_cast<std::size_t>(kPopulation));
#if defined(__x86_64__)
        if (simd_active()) {
            tick_avx2(prev_.data(), out_.data(), slot0_.data(), slot1_.data(),
                      slot2_.data(), lut32_.data(),
                      static_cast<std::uint32_t>(kPopulation));
            return;
        }
#endif
        tick_scalar_body();
    }

    void tick_scalar_body() noexcept {
        for (std::uint64_t n = 0; n < kPopulation; ++n) {
            const std::uint64_t base = n * kNeighbors;
            const std::uint64_t t0 = prev_[neighbor_[base + 0]];
            const std::uint64_t t1 = prev_[neighbor_[base + 1]];
            const std::uint64_t t2 = prev_[neighbor_[base + 2]];
            out_[n] = lut_[n * kLutSize + (t0 + 3 * t1 + 9 * t2)];
        }
    }

    // One replay from tick 0, sliding the graded frame while it is mastered.
    // Equivalent to the core reference calling score() for each shift.
    [[nodiscard]] Rating advance_impl(const Deadline& deadline) noexcept {
        abort_ = Abort::None;
        if (shift_ > shift_limit_) return Rating::worst();

        const std::uint64_t frame0 = shift_;
        std::memcpy(out_.data(), initial_.data(), static_cast<std::size_t>(kPopulation));
        std::uint64_t ticks = 0;
        std::uint64_t emit_count = 0;
        std::uint32_t window_sum = 0;

        for (;;) {
            ++ticks;
            if (ticks >= kMaxTicks) {
                abort_ = Abort::TickLimit;
                return Rating::worst();
            }
            if ((ticks & 0x3FFU) == 0 && deadline.expired()) {
                abort_ = Abort::Deadline;
                return Rating::worst();
            }

            tick();

            if (out_[control_index_] == 2) continue;  // no emit while control is unknown

            const std::uint64_t abs_index = emit_count++;
            if (abs_index < frame0) continue;

            const std::uint64_t rel = abs_index - frame0;
            if (rel >= kWindow) {
                window_sum -= ring_[rel % kWindow];
            }
            const std::uint8_t wrong =
                (out_[output_index_] != targets_[abs_index]) ? std::uint8_t{1} : std::uint8_t{0};
            ring_[rel % kWindow] = wrong;
            window_sum += wrong;

            if (rel + 1 >= kWindow) {
                const std::uint64_t frame = frame0 + (rel + 1 - kWindow);
                shift_ = frame;
                if (!(window_sum <= kAdvanceThreshold && frame < shift_limit_)) {
                    return Rating{window_sum, static_cast<std::uint32_t>(frame)};
                }
                shift_ = frame + 1;
            }
        }
    }

    void mutate(std::uint32_t mode, std::uint64_t seed) noexcept {
        if (mode == 1) {  // start state
            const std::uint64_t delta = seed & 1ULL;
            const std::uint64_t n = (seed >> 1) % kPopulation;
            initial_[n] = static_cast<std::uint8_t>((initial_[n] + 1 + delta) % 3);
        } else if (mode == 2) {  // wiring
            const std::uint64_t flat_slot = seed % kLinks;
            std::uint32_t target = static_cast<std::uint32_t>((seed / kLinks) % kPopulation);
            const std::uint32_t previous = neighbor_[flat_slot];
            while (target == previous) {
                target = static_cast<std::uint32_t>((target + 1) % kPopulation);
            }
            neighbor_[flat_slot] = static_cast<std::uint16_t>(target);
            const std::uint64_t neuron = flat_slot / kNeighbors;
            const std::uint64_t slot = flat_slot % kNeighbors;
            if (slot == 0) slot0_[neuron] = target;
            else if (slot == 1) slot1_[neuron] = target;
            else slot2_[neuron] = target;
        } else if (mode == 3) {  // lut
            const std::uint64_t delta = seed & 1ULL;
            const std::uint64_t flat_index = (seed >> 1) % (kPopulation * kLutSize);
            lut_[flat_index] =
                static_cast<std::uint8_t>((lut_[flat_index] + 1 + delta) % 3);
            lut32_[flat_index] = lut_[flat_index];
        }
    }

    void snapshot_prev() noexcept {
        prev_initial_ = initial_;
        prev_neighbor_ = neighbor_;
        prev_lut_ = lut_;
    }
    void rollback_prev() noexcept {
        initial_ = prev_initial_;
        neighbor_ = prev_neighbor_;
        lut_ = prev_lut_;
        // The accelerated caches are derived from the network; a rollback must
        // rebuild them or the SIMD path would keep the rejected mutation. The
        // scalar path does not use them, so skip the rebuild there.
        if (simd_active()) {
            rebuild_caches();
        } else {
            caches_valid_ = false;
        }
    }
    void snapshot_best() noexcept {
        best_initial_ = initial_;
        best_neighbor_ = neighbor_;
        best_lut_ = lut_;
    }

    [[nodiscard]] Rating compute_from_current(std::uint32_t L, std::uint64_t K,
                                              std::uint32_t mode,
                                              const Deadline& deadline) noexcept {
        Rating cur = advance_impl(deadline);
        if (abort_ == Abort::Deadline) return Rating::worst();
        // A tick-limit timeout invalidates this rollout, not the whole walk.
        // Core's rollingStepsFrom rolls it back and continues; only a real
        // deadline aborts.
        Rating best = cur;
        parent_rating_ = cur;
        snapshot_best();

        for (std::uint64_t s = 0; s < kMutations; ++s) {
            if (deadline.expired()) {
                abort_ = Abort::Deadline;
                return Rating::worst();
            }
            snapshot_prev();
            const std::uint64_t prev_shift = shift_;

            for (std::uint32_t i = 0; i < L; ++i) {
                mutate(mode, mutation_seed_[s * kMaxChanges + i]);
            }

            const Rating r = advance_impl(deadline);
            if (abort_ == Abort::Deadline) return Rating::worst();

            if (s < K) {
                if (r.valid() && r.error_worse_or_equal(cur)) {
                    cur = r;
                } else {
                    rollback_prev();
                    shift_ = prev_shift;
                }
            } else {
                if (r.valid() && r.not_worse_than(cur)) {
                    cur = r;
                } else {
                    rollback_prev();
                    shift_ = prev_shift;
                }
                if (cur.valid() && cur.not_worse_than(best)) {
                    best = cur;
                    snapshot_best();
                }
            }
            if (trace_ != nullptr) {
                trace_->push_back(TraceEntry{s, r.error, r.shift, cur.valid() && cur.shift == r.shift && cur.error == r.error});
            }
        }

        shift_ = best.shift;
        return best;
    }

    const RandomPool* pool_ = nullptr;
    std::uint32_t control_index_ = 0;
    std::uint32_t output_index_ = 0;
    std::uint32_t shift_limit_ = static_cast<std::uint32_t>(kShiftCap);

    std::array<std::uint8_t, kMaxTargets> targets_{};
    std::array<std::uint8_t, kPopulation> initial_{};
    std::array<std::uint8_t, kPopulation> out_{};
    std::array<std::uint8_t, kPopulation + 4> prev_{};
    std::array<std::uint16_t, kLinks> neighbor_{};
    std::array<std::uint8_t, kPopulation * kLutSize> lut_{};
    std::array<std::uint8_t, kWindow> ring_{};
    std::array<std::uint32_t, kPopulation> slot0_{};
    std::array<std::uint32_t, kPopulation> slot1_{};
    std::array<std::uint32_t, kPopulation> slot2_{};
    std::array<std::uint32_t, kPopulation * kLutSize> lut32_{};
    bool caches_valid_ = false;
    bool simd_enabled_ = true;
    std::vector<TraceEntry>* trace_ = nullptr;

    std::array<std::uint8_t, kPopulation> prev_initial_{};
    std::array<std::uint16_t, kLinks> prev_neighbor_{};
    std::array<std::uint8_t, kPopulation * kLutSize> prev_lut_{};
    std::array<std::uint8_t, kPopulation> best_initial_{};
    std::array<std::uint16_t, kLinks> best_neighbor_{};
    std::array<std::uint8_t, kPopulation * kLutSize> best_lut_{};

    RootMaterial root_material_{};
    std::array<std::uint64_t, kMutationSeeds> mutation_seed_{};

    std::uint64_t shift_ = 0;
    Rating parent_rating_ = Rating::worst();
    Abort abort_ = Abort::None;
};

// Production parameter set. Kept in this header so test instantiations can
// share the exact same code path.
struct ProductionParams {
    static constexpr std::uint64_t numberOfInputNeurons = kInputNeurons;
    static constexpr std::uint64_t numberOfOutputNeurons = kOutputNeurons;
    static constexpr std::uint64_t sequenceLength = kSequenceLength;
    static constexpr std::uint64_t windowWidth = kWindowWidth;
    static constexpr std::uint64_t maxNumberOfTicks = kMaxNumberOfTicks;
    static constexpr std::uint64_t numberOfNeighbors = kNeighborsPerNeuron;
    static constexpr std::uint64_t populationThreshold = kPopulation;
    static constexpr std::uint64_t numberOfMutations = kNumberOfMutations;
    static constexpr std::uint32_t solutionThreshold = kSolutionThreshold;
    static constexpr std::uint64_t shiftCap = kShiftCap;
    static constexpr std::uint64_t numberOfLinks = populationThreshold * numberOfNeighbors;
    static constexpr std::uint64_t lutSize = kLutSize;
    static constexpr std::uint64_t maxChangesPerStep = kMaxChangesPerStep;
    static constexpr std::uint32_t advanceThreshold = kAdvanceThreshold;
};

using ProductionEngine = Bpp9000Engine<ProductionParams>;
using ProductionBasicAnn = BasicAnn<ProductionParams>;

}  // namespace glyph::scorer::detail
