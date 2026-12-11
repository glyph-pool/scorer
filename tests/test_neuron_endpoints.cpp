// Scoped tests for the neuron-operation endpoints and their ABI wrappers:
// ann-shape, probe/cprobe, moves, derive-root, changes, and the craft envelope.

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#include "glyph/scorer/ann.hpp"
#include "glyph/scorer/constants.hpp"
#include "glyph/scorer/context.hpp"
#include "glyph/scorer/craft.hpp"
#include "glyph/scorer/glyph_scorer.h"
#include "glyph/scorer/neuron.hpp"
#include "glyph/scorer/nonce.hpp"
#include "glyph/scorer/rating.hpp"
#include "glyph/scorer/scorer.hpp"
#include "http/msgpack.hpp"
#include "http/service.hpp"
#include "provider_fixture.hpp"

namespace {

using glyph::scorer::Ann;
using glyph::scorer::AnnShape;
using glyph::scorer::Changes;
using glyph::scorer::Context;
using glyph::scorer::Move;
using glyph::scorer::MoveResult;
using glyph::scorer::ProbeStatus;
using glyph::scorer::Rating;

constexpr std::uint32_t kShiftLimit = 6;

int g_failures = 0;

void check(bool condition, const char* what) {
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "FAIL neuron: %s\n", what);
    }
}

std::vector<std::uint8_t> provider_targets() {
    std::vector<std::uint8_t> out;
    out.reserve(glyph::scorer::fixtures::kProviderTargets.size());
    for (char c : glyph::scorer::fixtures::kProviderTargets) {
        out.push_back(static_cast<std::uint8_t>(c == '1' ? 1 : 0));
    }
    return out;
}

Ann decoupled_ann(const Context& context, const Ann& root) {
    // No neuron reads the output, so the output cannot be in the control's
    // backward closure.
    Ann ann = root;
    for (std::uint16_t& source : ann.neighbor) {
        if (source == context.output_index()) {
            source = static_cast<std::uint16_t>(context.control_index());
        }
    }
    return ann;
}

Ann coupled_ann(const Context& context, const Ann& root) {
    Ann ann = root;
    ann.neighbor[static_cast<std::size_t>(context.control_index()) *
                 glyph::scorer::kNeighborsPerNeuron] =
        static_cast<std::uint16_t>(context.output_index());
    return ann;
}

bool probe_one(const Context& context, std::span<const std::uint8_t> targets,
               const Ann& parent, std::uint32_t parent_shift, const Move& move,
               std::uint32_t& error, std::uint32_t& shift) {
    std::array<std::uint8_t, glyph::scorer::kAnnBytes> bytes{};
    glyph::scorer::encode_ann(parent, bytes);
    return glyph::scorer::probe_rewires(
        context, targets.data(), targets.size(), kShiftLimit, bytes.data(),
        parent_shift, &move.slot, &move.target, 1, &error, &shift);
}

// ---- msgpack helpers --------------------------------------------------------

const glyph::scorer::msgpack::Value* field(const glyph::scorer::msgpack::Value& map,
                                           const char* key) {
    bool duplicate = false;
    const auto* value = glyph::scorer::msgpack::find(map, key, duplicate);
    return duplicate ? nullptr : value;
}

std::string string_field(const glyph::scorer::msgpack::Value& map, const char* key) {
    const auto* value = field(map, key);
    if (value == nullptr || value->type != glyph::scorer::msgpack::Type::Str) return {};
    return std::string(value->str);
}

bool uint_field(const glyph::scorer::msgpack::Value& map, const char* key,
                std::uint32_t& out) {
    const auto* value = field(map, key);
    if (value == nullptr || value->type != glyph::scorer::msgpack::Type::UInt ||
        value->uint_value > 0xFFFFFFFFULL) {
        return false;
    }
    out = static_cast<std::uint32_t>(value->uint_value);
    return true;
}

bool parse_response(const glyph::scorer::http::HttpResponse& response,
                    glyph::scorer::msgpack::Value& value) {
    glyph::scorer::msgpack::ParseError error;
    return glyph::scorer::msgpack::parse(response.body, value, error) &&
           value.type == glyph::scorer::msgpack::Type::Map;
}

// ---- direct kernel tests ----------------------------------------------------

void test_kernels(const Context& context) {
    const Ann root = glyph::scorer::derive_root_ann(
        context, glyph::scorer::fixtures::kProviderPublicKey);
    const auto targets = provider_targets();

    const AnnShape shape = glyph::scorer::ann_shape(context, root);
    check(shape.core + shape.cone + shape.free == glyph::scorer::kPopulation,
          "ann_shape partitions the population");
    check(shape.cone >= 1, "ann_shape counts the readout cone");

    // The explicit move rating must agree with the exact single-rewire probe:
    // both walk the same scalar reference engine.
    const Move move{0, static_cast<std::uint32_t>(
                           (root.neighbor[0] + 1) % glyph::scorer::kPopulation)};
    std::uint32_t probe_error = 0;
    std::uint32_t probe_shift = 0;
    check(probe_one(context, targets, root, 0, move, probe_error, probe_shift),
          "probe_rewires rates the explicit move");
    MoveResult moved;
    check(glyph::scorer::rate_moves(context, targets, kShiftLimit, root, 0,
                                    std::span<const Move>(&move, 1), moved),
          "rate_moves rates the explicit move");
    check(moved.rating.error == probe_error && moved.rating.shift == probe_shift,
          "rate_moves matches probe_rewires");
    check(moved.ann.neighbor[move.slot] == move.target,
          "rate_moves returns the rewired child");

    // Changes decode: canonical ant nonce, L=2.
    std::array<std::uint8_t, 32> nonce{};
    nonce[0] = 1;
    nonce[1] = 0x22;
    nonce[2] = 5;
    Changes first;
    Changes second;
    check(glyph::scorer::decode_changes(
              context, glyph::scorer::fixtures::kProviderPublicKey, nonce,
              glyph::scorer::fixtures::kProviderAnchorDigest, 255, 3, first),
          "decode_changes accepts a canonical ant nonce");
    check(glyph::scorer::decode_changes(
              context, glyph::scorer::fixtures::kProviderPublicKey, nonce,
              glyph::scorer::fixtures::kProviderAnchorDigest, 255, 3, second),
          "decode_changes is repeatable");
    check(first.changes_per_step == 2, "decode_changes reports L");
    check(first.changes.size() == 6, "decode_changes emits steps * L");
    check(first.changes.size() == second.changes.size(),
          "decode_changes is deterministic in size");
    for (std::size_t i = 0; i < first.changes.size(); ++i) {
        check(first.changes[i].slot == second.changes[i].slot &&
                  first.changes[i].target == second.changes[i].target,
              "decode_changes is deterministic");
        check(first.changes[i].slot <
                  glyph::scorer::kPopulation * glyph::scorer::kNeighborsPerNeuron,
              "decoded slot is in range");
        check(first.changes[i].target < glyph::scorer::kPopulation,
              "decoded target is in range");
    }

    // cprobe must equal the exact probe for readout-cone rewires.
    const Ann decoupled = decoupled_ann(context, root);
    check(glyph::scorer::ann_shape(context, decoupled).coupled == 0,
          "decoupled ANN has no output in the control closure");
    const std::vector<std::uint32_t> cone_slots =
        glyph::scorer::readout_cone_slots(context, decoupled);
    check(!cone_slots.empty(), "readout cone exposes slots");
    std::vector<Move> cone_moves;
    for (std::size_t i = 0; i < cone_slots.size() && cone_moves.size() < 12; ++i) {
        const std::uint32_t slot = cone_slots[i];
        const std::uint32_t current = decoupled.neighbor[slot];
        cone_moves.push_back(Move{slot, static_cast<std::uint32_t>(
            (current + 1) % glyph::scorer::kPopulation)});
    }
    std::vector<std::uint32_t> cprobe_errors(cone_moves.size(), 0);
    std::vector<std::uint32_t> cprobe_shifts(cone_moves.size(), 0);
    check(glyph::scorer::cprobe_rewires(
              context, targets, kShiftLimit, decoupled, 0, cone_moves,
              cprobe_errors, cprobe_shifts) == ProbeStatus::Ok,
          "cprobe rates readout-cone rewires");
    for (std::size_t i = 0; i < cone_moves.size(); ++i) {
        std::uint32_t exact_error = 0;
        std::uint32_t exact_shift = 0;
        check(probe_one(context, targets, decoupled, 0, cone_moves[i], exact_error,
                        exact_shift),
              "probe_rewires rates the cprobe candidate");
        check(cprobe_errors[i] == exact_error && cprobe_shifts[i] == exact_shift,
              "cprobe matches the exact probe on the readout cone");
    }

    check(glyph::scorer::cprobe_rewires(
              context, targets, kShiftLimit, coupled_ann(context, root), 0,
              std::span<const Move>(cone_moves.data(), 1), cprobe_errors,
              cprobe_shifts) == ProbeStatus::Coupled,
          "cprobe rejects a coupled network");
}

// ---- C ABI wrappers --------------------------------------------------------

void test_abi(const Context& context) {
    char error[256] = {};
    const Ann root = glyph::scorer::derive_root_ann(
        context, glyph::scorer::fixtures::kProviderPublicKey);
    const auto targets = provider_targets();
    std::array<std::uint8_t, glyph::scorer::kAnnBytes> root_bytes{};
    glyph::scorer::encode_ann(root, root_bytes);

    check(glyph_scorer_init(glyph::scorer::fixtures::kProviderSpectrumDigest.data(), 32,
                            error, sizeof(error)) == GLYPH_SCORER_OK,
          "glyph_scorer_init derives the ABI context");

    // ann-shape wrapper agrees with the core shape.
    std::uint32_t core = 0, cone = 0, readers = 0, coupled_count = 0, free = 0;
    check(glyph_scorer_ann_shape(root_bytes.data(), root_bytes.size(), &core, &cone,
                                 &readers, &coupled_count, &free, error,
                                 sizeof(error)) == GLYPH_SCORER_OK,
          "glyph_scorer_ann_shape succeeds");
    const AnnShape shape = glyph::scorer::ann_shape(context, root);
    check(core == shape.core && cone == shape.cone && readers == shape.readers &&
              coupled_count == shape.coupled && free == shape.free,
          "glyph_scorer_ann_shape matches the core shape");

    // moves wrapper agrees with rate_moves and returns the child ANN.
    const Move move{1, static_cast<std::uint32_t>(
                           (root.neighbor[1] + 3) % glyph::scorer::kPopulation)};
    MoveResult direct;
    check(glyph::scorer::rate_moves(context, targets, kShiftLimit, root, 0,
                                    std::span<const Move>(&move, 1), direct),
          "rate_moves reference result");
    std::uint32_t abi_error = 0;
    std::uint32_t abi_shift = 0;
    std::array<std::uint8_t, glyph::scorer::kAnnBytes> child_bytes{};
    check(glyph_scorer_moves(targets.data(), targets.size(), kShiftLimit,
                             root_bytes.data(), root_bytes.size(), 0, &move.slot,
                             &move.target, 1, &abi_error, &abi_shift,
                             child_bytes.data(), child_bytes.size(), error,
                             sizeof(error)) == GLYPH_SCORER_OK,
          "glyph_scorer_moves succeeds");
    check(abi_error == direct.rating.error && abi_shift == direct.rating.shift,
          "glyph_scorer_moves matches rate_moves");
    Ann child;
    check(glyph::scorer::decode_ann(child_bytes, child) ==
              glyph::scorer::AnnError::None,
          "glyph_scorer_moves returns a canonical ANN");
    check(child.neighbor[move.slot] == move.target,
          "glyph_scorer_moves returns the rewired slot");

    // Out-of-range moves are rejected.
    const std::uint32_t bad_slot = 5000;
    check(glyph_scorer_moves(targets.data(), targets.size(), kShiftLimit,
                             root_bytes.data(), root_bytes.size(), 0, &bad_slot,
                             &move.target, 1, &abi_error, &abi_shift,
                             child_bytes.data(), child_bytes.size(), error,
                             sizeof(error)) == GLYPH_SCORER_ERR_ARGUMENT,
          "glyph_scorer_moves rejects out-of-range slots");

    // changes wrapper agrees with decode_changes.
    std::array<std::uint8_t, 32> nonce{};
    nonce[0] = 1;
    nonce[1] = 0x21;
    nonce[2] = 2;
    Changes changes;
    check(glyph::scorer::decode_changes(
              context, glyph::scorer::fixtures::kProviderPublicKey, nonce,
              glyph::scorer::fixtures::kProviderAnchorDigest, 255, 4, changes),
          "decode_changes reference result");
    const std::size_t capacity = 4 * 10;
    std::vector<std::uint32_t> slots(capacity, 0);
    std::vector<std::uint32_t> targets_neurons(capacity, 0);
    std::size_t count = 0;
    std::uint32_t per_step = 0;
    check(glyph_scorer_changes(
              glyph::scorer::fixtures::kProviderPublicKey.data(), nonce.data(),
              glyph::scorer::fixtures::kProviderAnchorDigest.data(), 255, 4,
              slots.data(), targets_neurons.data(), capacity, &count, &per_step,
              error, sizeof(error)) == GLYPH_SCORER_OK,
          "glyph_scorer_changes succeeds");
    check(per_step == changes.changes_per_step, "glyph_scorer_changes reports L");
    check(count == changes.changes.size(), "glyph_scorer_changes reports the count");
    for (std::size_t i = 0; i < count; ++i) {
        check(slots[i] == changes.changes[i].slot &&
                  targets_neurons[i] == changes.changes[i].target,
              "glyph_scorer_changes matches decode_changes");
    }
    nonce[1] = 0x02;  // mode 0: not a wiring walk
    check(glyph_scorer_changes(
              glyph::scorer::fixtures::kProviderPublicKey.data(), nonce.data(),
              glyph::scorer::fixtures::kProviderAnchorDigest.data(), 255, 1,
              slots.data(), targets_neurons.data(), capacity, &count, &per_step,
              error, sizeof(error)) == GLYPH_SCORER_ERR_NONCE,
          "glyph_scorer_changes rejects a non-wiring nonce");

    // cprobe wrapper agrees with the core cprobe and rejects coupled networks.
    const Ann decoupled = decoupled_ann(context, root);
    std::array<std::uint8_t, glyph::scorer::kAnnBytes> decoupled_bytes{};
    glyph::scorer::encode_ann(decoupled, decoupled_bytes);
    const std::vector<std::uint32_t> cone_slots =
        glyph::scorer::readout_cone_slots(context, decoupled);
    check(!cone_slots.empty(), "cprobe fixture has a readout cone");
    const std::uint32_t cslot = cone_slots.front();
    const std::uint32_t ctarget =
        (decoupled.neighbor[cslot] + 1) % glyph::scorer::kPopulation;
    check(glyph_scorer_cprobe(targets.data(), targets.size(), kShiftLimit,
                              decoupled_bytes.data(), decoupled_bytes.size(), 0,
                              &cslot, &ctarget, 1, &abi_error, &abi_shift, error,
                              sizeof(error)) == GLYPH_SCORER_OK,
          "glyph_scorer_cprobe succeeds decoupled");
    std::uint32_t exact_error = 0;
    std::uint32_t exact_shift = 0;
    check(probe_one(context, targets, decoupled, 0, Move{cslot, ctarget},
                    exact_error, exact_shift),
          "cprobe fixture reference probe");
    check(abi_error == exact_error && abi_shift == exact_shift,
          "glyph_scorer_cprobe matches the exact probe");

    const Ann coupled = coupled_ann(context, root);
    std::array<std::uint8_t, glyph::scorer::kAnnBytes> coupled_bytes{};
    glyph::scorer::encode_ann(coupled, coupled_bytes);
    check(glyph_scorer_cprobe(targets.data(), targets.size(), kShiftLimit,
                              coupled_bytes.data(), coupled_bytes.size(), 0,
                              &cslot, &ctarget, 1, &abi_error, &abi_shift, error,
                              sizeof(error)) == GLYPH_SCORER_ERR_COUPLED,
          "glyph_scorer_cprobe rejects coupled networks");

    // Active-context root derivation.
    std::array<std::uint8_t, glyph::scorer::kAnnBytes> derived{};
    check(glyph_scorer_derive_root_active(
              glyph::scorer::fixtures::kProviderPublicKey.data(), derived.data(),
              derived.size(), error, sizeof(error)) == GLYPH_SCORER_OK,
          "glyph_scorer_derive_root_active succeeds");
    check(std::memcmp(derived.data(), root_bytes.data(), derived.size()) == 0,
          "glyph_scorer_derive_root_active matches derive_root_ann");

    // Craft ABI: an invalid spec fails closed with no hits.
    std::uint64_t counters[4] = {};
    std::uint32_t hit_ks[4] = {};
    std::size_t hit_count = 99;
    std::uint64_t tries = 99;
    check(glyph_scorer_craft(
              glyph::scorer::fixtures::kProviderPublicKey.data(),
              glyph::scorer::fixtures::kProviderAnchorDigest.data(),
              root_bytes.data(), root_bytes.size(), 1, 0, "bogus", 5, 7, 1, 1, 1,
              5000, counters, hit_ks, 4, &hit_count, &tries, error,
              sizeof(error)) != GLYPH_SCORER_OK,
          "glyph_scorer_craft rejects an invalid spec");
    check(hit_count == 0, "glyph_scorer_craft reports no hits on failure");

    glyph_scorer_shutdown();
    check(glyph_scorer_ann_shape(root_bytes.data(), root_bytes.size(), &core, &cone,
                                 &readers, &coupled_count, &free, error,
                                 sizeof(error)) == GLYPH_SCORER_ERR_NO_CONTEXT,
          "neuron ABI requires an active context");
}

// ---- HTTP endpoints --------------------------------------------------------

void write_seed(glyph::scorer::msgpack::Writer& writer) {
    writer.str("mining_seed");
    writer.bin(glyph::scorer::fixtures::kProviderSpectrumDigest);
}

void test_http(const Context& context) {
    using glyph::scorer::http::ScoreService;
    using glyph::scorer::msgpack::Type;
    using glyph::scorer::msgpack::Value;
    using glyph::scorer::msgpack::Writer;

    const Ann root = glyph::scorer::derive_root_ann(
        context, glyph::scorer::fixtures::kProviderPublicKey);
    const auto targets = provider_targets();
    std::array<std::uint8_t, glyph::scorer::kAnnBytes> root_bytes{};
    glyph::scorer::encode_ann(root, root_bytes);
    const Ann decoupled = decoupled_ann(context, root);
    std::array<std::uint8_t, glyph::scorer::kAnnBytes> decoupled_bytes{};
    glyph::scorer::encode_ann(decoupled, decoupled_bytes);

    ScoreService service({});

    // ann-shape
    {
        std::vector<std::uint8_t> body;
        Writer writer(body);
        writer.map_header(4);
        writer.str("schema");
        writer.uint(1);
        writer.str("request_id");
        writer.str("shape-1");
        write_seed(writer);
        writer.str("ann");
        writer.bin(root_bytes);
        const auto response =
            service.handle_request("POST", "/v1/ann-shape", "application/x-msgpack", body);
        check(response.status == 200, "ann-shape returns 200");
        Value value;
        check(parse_response(response, value), "ann-shape body parses");
        check(string_field(value, "status") == "shaped", "ann-shape status");
        std::uint32_t core = 0, cone = 0, readers = 0, free = 0;
        check(uint_field(value, "core", core) && uint_field(value, "cone", cone) &&
                  uint_field(value, "readers", readers) &&
                  uint_field(value, "free", free),
              "ann-shape numbers present");
        const AnnShape shape = glyph::scorer::ann_shape(context, root);
        check(core == shape.core && cone == shape.cone && readers == shape.readers &&
                  free == shape.free,
              "ann-shape matches the core shape");
        std::uint32_t control = 0;
        std::uint32_t output = 0;
        check(uint_field(value, "control", control) &&
                  uint_field(value, "output", output) &&
                  control == context.control_index() && output == context.output_index(),
              "ann-shape reports control and output");
    }

    // derive-root
    {
        std::vector<std::uint8_t> body;
        Writer writer(body);
        writer.map_header(4);
        writer.str("schema");
        writer.uint(1);
        writer.str("request_id");
        writer.str("root-1");
        write_seed(writer);
        writer.str("public_key");
        writer.bin(glyph::scorer::fixtures::kProviderPublicKey);
        const auto response = service.handle_request(
            "POST", "/v1/derive-root", "application/x-msgpack", body);
        check(response.status == 200, "derive-root returns 200");
        Value value;
        check(parse_response(response, value), "derive-root body parses");
        check(string_field(value, "status") == "derived", "derive-root status");
        const auto* ann = field(value, "ann");
        check(ann != nullptr && ann->type == Type::Bin &&
                  ann->bin.size() == root_bytes.size(),
              "derive-root returns the canonical ANN");
        if (ann != nullptr && ann->type == Type::Bin &&
            ann->bin.size() == root_bytes.size()) {
            check(std::memcmp(ann->bin.data(), root_bytes.data(), root_bytes.size()) == 0,
                  "derive-root matches derive_root_ann");
        }
    }

    // changes
    {
        std::array<std::uint8_t, 32> nonce{};
        nonce[0] = 1;
        nonce[1] = 0x22;
        nonce[2] = 4;
        std::vector<std::uint8_t> body;
        Writer writer(body);
        writer.map_header(7);
        writer.str("schema");
        writer.uint(1);
        writer.str("request_id");
        writer.str("changes-1");
        write_seed(writer);
        writer.str("public_key");
        writer.bin(glyph::scorer::fixtures::kProviderPublicKey);
        writer.str("nonce");
        writer.bin(nonce);
        writer.str("anchor_tick_digest");
        writer.bin(glyph::scorer::fixtures::kProviderAnchorDigest);
        writer.str("steps");
        writer.uint(3);
        const auto response = service.handle_request(
            "POST", "/v1/changes", "application/x-msgpack", body);
        check(response.status == 200, "changes returns 200");
        Value value;
        check(parse_response(response, value), "changes body parses");
        check(string_field(value, "status") == "decoded", "changes status");
        std::uint32_t per_step = 0;
        check(uint_field(value, "changes_per_step", per_step) && per_step == 2,
              "changes reports L");
        const auto* list = field(value, "changes");
        check(list != nullptr && list->type == Type::Array && list->array.size() == 6,
              "changes emits steps * L");
        Changes expected;
        check(glyph::scorer::decode_changes(
                  context, glyph::scorer::fixtures::kProviderPublicKey, nonce,
                  glyph::scorer::fixtures::kProviderAnchorDigest, 255, 3, expected),
              "changes reference decode");
        if (list != nullptr && list->type == Type::Array &&
            list->array.size() == expected.changes.size()) {
            bool same = true;
            for (std::size_t i = 0; i < expected.changes.size(); ++i) {
                std::uint32_t slot = 0;
                std::uint32_t target = 0;
                same = same && uint_field(list->array[i], "slot", slot) &&
                       uint_field(list->array[i], "target", target) &&
                       slot == expected.changes[i].slot &&
                       target == expected.changes[i].target;
            }
            check(same, "changes matches decode_changes");
        }
    }

    // moves
    const Move move{2, static_cast<std::uint32_t>(
                           (root.neighbor[2] + 5) % glyph::scorer::kPopulation)};
    MoveResult expected_move;
    check(glyph::scorer::rate_moves(context, targets, kShiftLimit, root, 0,
                                    std::span<const Move>(&move, 1), expected_move),
          "moves reference rating");
    {
        std::vector<std::uint8_t> body;
        Writer writer(body);
        writer.map_header(7);
        writer.str("schema");
        writer.uint(1);
        writer.str("request_id");
        writer.str("moves-1");
        write_seed(writer);
        writer.str("shift_limit");
        writer.uint(kShiftLimit);
        writer.str("targets");
        writer.bin(targets);
        writer.str("parent");
        writer.map_header(2);
        writer.str("ann");
        writer.bin(root_bytes);
        writer.str("shift");
        writer.uint(0);
        writer.str("moves");
        writer.array_header(1);
        writer.map_header(2);
        writer.str("slot");
        writer.uint(move.slot);
        writer.str("target");
        writer.uint(move.target);
        const auto response =
            service.handle_request("POST", "/v1/moves", "application/x-msgpack", body);
        check(response.status == 200, "moves returns 200");
        Value value;
        check(parse_response(response, value), "moves body parses");
        check(string_field(value, "status") == "rated", "moves status");
        std::uint32_t error = 0;
        std::uint32_t shift = 0;
        check(uint_field(value, "error", error) && uint_field(value, "shift", shift),
              "moves numbers present");
        check(error == expected_move.rating.error && shift == expected_move.rating.shift,
              "moves matches rate_moves");
        const auto* ann = field(value, "ann");
        Ann child;
        check(ann != nullptr && ann->type == Type::Bin &&
                  glyph::scorer::decode_ann(ann->bin, child) ==
                      glyph::scorer::AnnError::None,
              "moves returns a canonical child ANN");
        if (ann != nullptr && ann->type == Type::Bin) {
            check(child.neighbor[move.slot] == move.target, "moves returns the child");
        }
    }

    // probe (explicit cone move) and cprobe (same candidate, readout-only).
    const std::vector<std::uint32_t> cone_slots =
        glyph::scorer::readout_cone_slots(context, decoupled);
    check(!cone_slots.empty(), "probe fixture has a readout cone");
    const std::uint32_t cslot = cone_slots.front();
    const std::uint32_t ctarget =
        (decoupled.neighbor[cslot] + 1) % glyph::scorer::kPopulation;
    std::uint32_t exact_error = 0;
    std::uint32_t exact_shift = 0;
    check(probe_one(context, targets, decoupled, 0, Move{cslot, ctarget}, exact_error,
                    exact_shift),
          "probe fixture reference rating");
    for (const char* path : {"/v1/probe", "/v1/cprobe"}) {
        std::vector<std::uint8_t> body;
        Writer writer(body);
        writer.map_header(7);
        writer.str("schema");
        writer.uint(1);
        writer.str("request_id");
        writer.str("probe-1");
        write_seed(writer);
        writer.str("shift_limit");
        writer.uint(kShiftLimit);
        writer.str("targets");
        writer.bin(targets);
        writer.str("parent");
        writer.map_header(2);
        writer.str("ann");
        writer.bin(decoupled_bytes);
        writer.str("shift");
        writer.uint(0);
        writer.str("moves");
        writer.array_header(1);
        writer.map_header(2);
        writer.str("slot");
        writer.uint(cslot);
        writer.str("target");
        writer.uint(ctarget);
        const auto response =
            service.handle_request("POST", path, "application/x-msgpack", body);
        check(response.status == 200, "probe returns 200");
        Value value;
        check(parse_response(response, value), "probe body parses");
        check(string_field(value, "status") == "probed", "probe status");
        const auto* results = field(value, "results");
        check(results != nullptr && results->type == Type::Array &&
                  results->array.size() == 1,
              "probe returns one result");
        if (results != nullptr && results->type == Type::Array &&
            results->array.size() == 1) {
            std::uint32_t error = 0;
            std::uint32_t shift = 0;
            check(uint_field(results->array[0], "error", error) &&
                      uint_field(results->array[0], "shift", shift),
                  "probe result numbers present");
            check(error == exact_error && shift == exact_shift,
                  "probe matches the reference rating");
        }
    }

    // Envelope failures are 400; field verdicts are 200.
    {
        std::vector<std::uint8_t> body;
        Writer writer(body);
        writer.map_header(3);
        writer.str("schema");
        writer.uint(1);
        writer.str("request_id");
        writer.str("bad-1");
        write_seed(writer);
        const auto response =
            service.handle_request("POST", "/v1/moves", "application/x-msgpack", body);
        check(response.status == 400, "moves without moves is 400");
    }
    {
        const std::uint32_t bad_slot = 9000;
        std::vector<std::uint8_t> body;
        Writer writer(body);
        writer.map_header(7);
        writer.str("schema");
        writer.uint(1);
        writer.str("request_id");
        writer.str("bad-2");
        write_seed(writer);
        writer.str("shift_limit");
        writer.uint(kShiftLimit);
        writer.str("targets");
        writer.bin(targets);
        writer.str("parent");
        writer.map_header(2);
        writer.str("ann");
        writer.bin(root_bytes);
        writer.str("shift");
        writer.uint(0);
        writer.str("moves");
        writer.array_header(1);
        writer.map_header(2);
        writer.str("slot");
        writer.uint(bad_slot);
        writer.str("target");
        writer.uint(0);
        const auto response =
            service.handle_request("POST", "/v1/moves", "application/x-msgpack", body);
        check(response.status == 200, "invalid move is a 200 verdict");
        Value value;
        check(parse_response(response, value), "invalid move body parses");
        check(string_field(value, "status") == "invalid_move", "invalid move status");
    }

    // Craft envelope: an invalid spec is a 400, a bounded run reports tries.
    {
        std::vector<std::uint8_t> body;
        Writer writer(body);
        writer.map_header(13);
        writer.str("schema");
        writer.uint(1);
        writer.str("request_id");
        writer.str("craft-bad");
        write_seed(writer);
        writer.str("public_key");
        writer.bin(glyph::scorer::fixtures::kProviderPublicKey);
        writer.str("anchor_tick_digest");
        writer.bin(glyph::scorer::fixtures::kProviderAnchorDigest);
        writer.str("ann");
        writer.bin(root_bytes);
        writer.str("l");
        writer.uint(1);
        writer.str("k");
        writer.uint(0);
        writer.str("spec");
        writer.str("bogus");
        writer.str("salt");
        writer.uint(7);
        writer.str("want");
        writer.uint(1);
        writer.str("max_tries");
        writer.uint(1);
        writer.str("threads");
        writer.uint(1);
        const auto response =
            service.handle_request("POST", "/v1/craft", "application/x-msgpack", body);
        check(response.status == 400, "craft with an invalid spec is 400");
    }
    {
        std::vector<std::uint8_t> body;
        Writer writer(body);
        writer.map_header(13);
        writer.str("schema");
        writer.uint(1);
        writer.str("request_id");
        writer.str("craft-1");
        write_seed(writer);
        writer.str("public_key");
        writer.bin(glyph::scorer::fixtures::kProviderPublicKey);
        writer.str("anchor_tick_digest");
        writer.bin(glyph::scorer::fixtures::kProviderAnchorDigest);
        writer.str("ann");
        writer.bin(root_bytes);
        writer.str("l");
        writer.uint(1);
        writer.str("k");
        writer.uint(0);
        writer.str("spec");
        writer.str("cut:1:0");
        writer.str("salt");
        writer.uint(7);
        writer.str("want");
        writer.uint(1);
        writer.str("max_tries");
        writer.uint(1);
        writer.str("threads");
        writer.uint(1);
        const auto response =
            service.handle_request("POST", "/v1/craft", "application/x-msgpack", body);
        check(response.status == 200, "craft returns 200");
        Value value;
        check(parse_response(response, value), "craft body parses");
        check(string_field(value, "status") == "crafted", "craft status");
        std::uint32_t tries = 0;
        check(uint_field(value, "tries", tries) && tries >= 1, "craft reports tries");
    }
}

}  // namespace

int test_neuron_endpoints(const glyph::scorer::Context& context) {
    test_kernels(context);
    test_abi(context);
    test_http(context);
    return g_failures;
}
