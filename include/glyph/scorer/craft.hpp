#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "glyph/scorer/ann.hpp"
#include "glyph/scorer/context.hpp"
#include "glyph/scorer/deadline.hpp"

namespace glyph::scorer {

// One crafted nonce: `counter` is the searched counter field, `k` the
// mutation budget the hit must carry.
struct CraftHit {
    std::uint64_t counter = 0;
    std::uint32_t k = 0;
};

struct CraftRequest {
    std::uint32_t changes_per_step = 1;  // L, 1..10
    std::uint32_t mutation_budget = 0;   // K, 0..255
    std::string spec;                    // qscore grammar: at/cut/seq
    std::uint64_t salt = 0;
    std::uint32_t want = 1;              // hits requested, 1..256
    std::uint64_t max_tries = 0;         // 0 = no explicit try budget
    std::uint32_t threads = 0;           // 0 = implementation default
    Deadline deadline = Deadline::none();
    // The reference scorer randomises the 40-bit counter window on every call,
    // so a caller that wants more hits just calls again. Set this to pin the
    // window and make a single-threaded search fully reproducible.
    std::optional<std::uint64_t> counter_start;
};

struct CraftResult {
    bool ok = false;
    bool deadline_hit = false;
    std::string error;  // stable reason when !ok
    std::vector<CraftHit> hits;
    std::uint64_t tries = 0;
};

// Searches nonces whose walk hash stream carries the wiring changes named by
// `request.spec` against `parent`. The walk itself is core's; this only
// matches the stream, exactly as qscore's craft does.
//
// Determinism: with counter_start set and threads == 1 the result, including
// tries, is a pure function of the arguments. Several threads scan the same
// deterministic counter sequence but hits race, so their composition and tries
// can vary between runs. Without counter_start the 40-bit window is random.
[[nodiscard]] CraftResult craft_nonce(const Context& context,
                                     const std::array<std::uint8_t, 32>& public_key,
                                     const std::array<std::uint8_t, 32>& anchor_tick_digest,
                                     const Ann& parent, const CraftRequest& request);

}  // namespace glyph::scorer
