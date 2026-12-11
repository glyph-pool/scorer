#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <optional>
#include <string>
#include <vector>

#include "glyph/scorer/constants.hpp"
#include "glyph/scorer/context.hpp"
#include "glyph/scorer/craft.hpp"
#include "provider_fixture.hpp"

namespace {

using glyph::scorer::Ann;
using glyph::scorer::CraftHit;
using glyph::scorer::CraftRequest;
using glyph::scorer::CraftResult;
using glyph::scorer::Context;

struct ExpectedHit {
    std::uint64_t counter;
    std::uint32_t k;
};

Ann fixture_parent() {
    // Deterministic valid parent: slot s currently reads neuron s % 1024, so
    // both the direct and the "current source + 1" change forms are exercised.
    Ann parent{};
    for (std::size_t i = 0; i < parent.neighbor.size(); ++i) {
        parent.neighbor[i] = static_cast<std::uint16_t>(i % glyph::scorer::kPopulation);
    }
    return parent;
}

CraftResult run_craft(const Context& context, const Ann& parent, const char* spec,
                      std::uint32_t changes_per_step, std::uint32_t mutation_budget,
                      std::uint64_t salt, std::uint32_t want, std::uint64_t max_tries,
                      std::optional<std::uint64_t> counter_start) {
    CraftRequest request;
    request.changes_per_step = changes_per_step;
    request.mutation_budget = mutation_budget;
    request.spec = spec;
    request.salt = salt;
    request.want = want;
    request.max_tries = max_tries;
    request.threads = 1;
    request.counter_start = counter_start;
    return glyph::scorer::craft_nonce(
        context, glyph::scorer::fixtures::kProviderPublicKey,
        glyph::scorer::fixtures::kProviderAnchorDigest, parent, request);
}

int failures = 0;

void check(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL craft: %s\n", what);
        ++failures;
    }
}

void expect_error(const CraftResult& result, const char* message, const char* what) {
    check(!result.ok, what);
    check(result.error == message, what);
}

void expect_hits(const CraftResult& result, std::initializer_list<ExpectedHit> expected,
                 std::uint64_t tries, const char* what) {
    check(result.ok, what);
    if (!result.ok) {
        std::fprintf(stderr, "  craft error: %s\n", result.error.c_str());
        return;
    }
    check(result.hits.size() == expected.size(), what);
    if (result.hits.size() != expected.size()) {
        std::fprintf(stderr, "  got %zu hits, expected %zu\n", result.hits.size(),
                     expected.size());
        return;
    }
    std::size_t i = 0;
    for (const auto& hit : expected) {
        check(result.hits[i].counter == hit.counter, what);
        check(result.hits[i].k == hit.k, what);
        ++i;
    }
    check(result.tries == tries, what);
    if (result.tries != tries) {
        std::fprintf(stderr, "  got %llu tries, expected %llu\n",
                     static_cast<unsigned long long>(result.tries),
                     static_cast<unsigned long long>(tries));
    }
}

}  // namespace

int test_craft_vectors(const Context& context) {
    const Ann parent = fixture_parent();

    // Grammar and range rejection.
    expect_error(run_craft(context, parent, "at:0:1:2", 1, 0, 0, 1, 1000,
                           std::nullopt),
                 "spec out of range", "at steps 0 rejected");
    expect_error(run_craft(context, parent, "at:5:1:2,3", 1, 0, 0, 1, 1000,
                           std::nullopt),
                 "invalid spec", "at malformed move rejected");
    expect_error(run_craft(context, parent, "cut:1:", 10, 0, 0, 1, 1000,
                           std::nullopt),
                 "invalid spec", "cut empty slots rejected");
    expect_error(run_craft(context, parent, "nope:1", 1, 0, 0, 1, 1000,
                           std::nullopt),
                 "invalid spec", "unknown kind rejected");
    expect_error(run_craft(context, parent, "seq:1000:0:1:2", 2, 0, 0, 1, 1000,
                           std::nullopt),
                 "seq spec requires changes_per_step 1", "seq needs L=1");
    expect_error(run_craft(context, parent, "at:5:1:2", 11, 0, 0, 1, 1000,
                           std::nullopt),
                 "invalid changes_per_step", "L above 10 rejected");
    expect_error(run_craft(context, parent, "at:5:1:2", 1, 256, 0, 1, 1000,
                           std::nullopt),
                 "invalid mutation_budget", "K above 255 rejected");
    expect_error(run_craft(context, parent, "at:5:1:2", 1, 0, 0, 0, 1000,
                           std::nullopt),
                 "invalid want", "want 0 rejected");
    expect_error(run_craft(context, parent, "at:5:1:2", 1, 0, 0, 257, 1000,
                           std::nullopt),
                 "invalid want", "want above 256 rejected");
    CraftRequest bad_threads;
    bad_threads.spec = "at:5:1:2";
    bad_threads.threads = 257;
    bad_threads.counter_start = 0;
    expect_error(glyph::scorer::craft_nonce(
                     context, glyph::scorer::fixtures::kProviderPublicKey,
                     glyph::scorer::fixtures::kProviderAnchorDigest, parent,
                     bad_threads),
                 "invalid threads", "threads above 256 rejected");

    // Fixed vectors generated with qscore's `craft` (build.sh, qubic/core
    // c0ee814) after pinning its 40-bit start window. Counter, K and tries are
    // exact for threads == 1.
    expect_hits(run_craft(context, parent, "cut:1:100", 10, 0, 123456789, 2, 2000,
                          777777),
                {{778002, 0}, {778308, 0}}, 532, "cut fixed vector");

    expect_hits(run_craft(context, parent, "cut:2:100", 10, 5, 987654321, 2, 50000,
                          0),
                {{105, 5}, {286, 5}}, 287, "cut fixed vector with K");

    expect_hits(run_craft(context, parent, "at:50:7:9", 10, 0, 123456789, 2,
                          100000, 424242),
                {{427498, 0}, {427742, 0}}, 3501, "at fixed vector");

    expect_hits(run_craft(context, parent, "seq:1000:0:7:9", 1, 0, 123456789, 1,
                          500000, 999),
                {{3281, 0}}, 2283, "seq fixed vector");

    // With Kmax the hit's K is the first change's step + 1.
    expect_hits(run_craft(context, parent, "seq:10:8:7:9", 1, 0, 123456789, 1,
                          2000000, 12345),
                {{131578, 1}}, 119234, "seq Kmax fixed vector");

    // The same pinned request is reproducible.
    const auto again = run_craft(context, parent, "cut:1:100", 10, 0, 123456789, 2,
                                 2000, 777777);
    check(again.ok && again.tries == 532 && again.hits.size() == 2 &&
              again.hits[0].counter == 778002 && again.hits[1].counter == 778308,
          "pinned search is reproducible");

    // A large seq budget takes the 2^32 precomputation path; a deadline must
    // abort it cooperatively instead of scanning to completion.
    CraftRequest bounded;
    bounded.spec = "seq:1000:0:7:9";
    bounded.threads = 1;
    bounded.max_tries = 0;  // unlimited -> precompute the hot set
    bounded.counter_start = 0;
    bounded.deadline = glyph::scorer::Deadline::after_ms(30);
    const auto aborted = glyph::scorer::craft_nonce(
        context, glyph::scorer::fixtures::kProviderPublicKey,
        glyph::scorer::fixtures::kProviderAnchorDigest, parent, bounded);
    check(!aborted.ok, "deadline aborts the seq scan");
    check(aborted.deadline_hit, "deadline flag set");
    check(aborted.error == "deadline_exceeded", "deadline error message");

    return failures;
}
