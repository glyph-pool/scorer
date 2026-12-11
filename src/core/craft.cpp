#include "glyph/scorer/craft.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <span>
#include <random>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "glyph/scorer/keccak.hpp"
#include "glyph/scorer/random_pool.hpp"

namespace glyph::scorer {
namespace {

constexpr std::uint32_t kLinks =
    static_cast<std::uint32_t>(kPopulation * kNeighborsPerNeuron);
constexpr std::uint32_t kStride = static_cast<std::uint32_t>(kMaxChangesPerStep);
constexpr std::uint32_t kSteps = static_cast<std::uint32_t>(kNumberOfMutations);
constexpr std::uint64_t kCounterMask = (1ULL << 44) - 1;
constexpr std::uint64_t kStartMask = (1ULL << 40) - 1;
constexpr std::uint32_t kMaxThreads = 256;
constexpr std::size_t kLcgCount = kSteps * kStride / 8 + 2;

// Core expands the walk from eight digest words: change i reads the pool at the
// LCG state word[i % 8] after i / 8 iterations of x -> x * 1664525 + 1013904223.
struct LcgTables {
    std::array<std::uint32_t, kLcgCount> a{};
    std::array<std::uint32_t, kLcgCount> c{};
};

constexpr LcgTables make_lcg_tables() noexcept {
    LcgTables tables{};
    tables.a[0] = 1;
    for (std::size_t j = 1; j < kLcgCount; ++j) {
        tables.a[j] = tables.a[j - 1] * 1664525U;
        tables.c[j] = tables.c[j - 1] * 1664525U + 1013904223U;
    }
    return tables;
}

constexpr LcgTables kLcg = make_lcg_tables();

// qscore's craft spec grammar:
//   at:S:s:t,s:t        every listed change among the active changes of steps 0..S-1
//   cut:S:s,s           every listed slot rewired (to anything) within steps 0..S-1
//   seq:W:Kmax:s:t,s:t  the changes in order within steps 0..W-1 of an L=1 walk
enum class CraftSpecKind : std::uint8_t {
    At = 0,
    Cut = 1,
    Seq = 2,
};

struct CraftSpec {
    CraftSpecKind kind = CraftSpecKind::At;
    std::uint32_t steps = 1;             // at/cut: S, seq: W
    std::uint32_t first_step_limit = 0;  // seq: Kmax (0 = unconstrained)
    std::vector<std::pair<std::uint32_t, std::uint32_t>> moves;  // at/seq
    std::vector<std::uint32_t> slots;                            // cut
};

inline std::uint64_t load_u64(const std::uint8_t* p) noexcept {
    std::uint64_t value;
    std::memcpy(&value, p, sizeof(value));
    return value;
}

// The 64 bits of the pool at bit offset x (core's poolAt).
inline std::uint64_t pool_at(const std::uint8_t* pool, std::uint32_t x) noexcept {
    const std::size_t base = x >> 6;
    const unsigned offset = x & 63;
    const std::uint64_t low = load_u64(pool + base * 8);
    if (offset == 0) return low;
    const std::uint64_t high = load_u64(pool + (base + 1) * 8);
    return (low >> offset) | (high << (64 - offset));
}

inline std::uint32_t word_at(const std::uint32_t* words, unsigned i) noexcept {
    const unsigned step = i / 8;
    return kLcg.a[step] * words[i & 7] + kLcg.c[step];
}

// A wiring change v rewires slot v % kLinks to (v / kLinks) % kPopulation,
// moved on by one if that is the slot's current source.
inline bool makes_change(std::uint64_t value, const Ann& parent, std::uint32_t slot,
                         std::uint32_t target) noexcept {
    if (value % kLinks != slot) return false;
    const auto raw_target =
        static_cast<std::uint32_t>((value / kLinks) % kPopulation);
    const std::uint32_t current = parent.neighbor[slot];
    return raw_target == target ||
           (raw_target == current && (raw_target + 1) % kPopulation == target);
}

void craft_nonce_bytes(std::uint8_t nonce[kNonceBytes], std::uint32_t changes_per_step,
                       std::uint32_t mutation_budget, std::uint64_t counter,
                       std::uint64_t salt) noexcept {
    std::memset(nonce, 0, kNonceBytes);
    nonce[0] = 1;
    nonce[1] = static_cast<std::uint8_t>((kModeWiring << 4) |
                                         (changes_per_step & 0xF));
    nonce[2] = static_cast<std::uint8_t>(mutation_budget);
    for (int b = 0; b < 8; ++b) {
        nonce[8 + b] = static_cast<std::uint8_t>(counter >> (8 * b));
        nonce[16 + b] = static_cast<std::uint8_t>(salt >> (8 * b));
    }
}

void stream_words(const std::uint8_t* public_key, const std::uint8_t* nonce,
                  const std::uint8_t* anchor_tick_digest,
                  std::uint32_t words[8]) noexcept {
    std::uint8_t input[96];
    std::memcpy(input, public_key, kPublicKeyBytes);
    std::memcpy(input + 32, nonce, kNonceBytes);
    input[32] = 0;
    input[33] = 0;
    input[34] = 0;
    std::memcpy(input + 64, anchor_tick_digest, kDigestBytes);
    std::uint8_t digest[kDigestBytes];
    kangaroo_twelve_32(input, sizeof(input), digest);
    std::memcpy(words, digest, sizeof(digest));
}

std::uint64_t random_start() noexcept {
    std::random_device device;
    const auto high = static_cast<std::uint64_t>(device()) << 32;
    return (high ^ static_cast<std::uint64_t>(device())) & kStartMask;
}

std::vector<std::string_view> split(std::string_view text, char separator) {
    std::vector<std::string_view> parts;
    std::size_t begin = 0;
    for (std::size_t i = 0; i <= text.size(); ++i) {
        if (i == text.size() || text[i] == separator) {
            parts.push_back(text.substr(begin, i - begin));
            begin = i + 1;
        }
    }
    return parts;
}

bool parse_u32(std::string_view text, std::uint32_t& out) noexcept {
    if (text.empty()) return false;
    std::uint64_t value = 0;
    for (char ch : text) {
        if (ch < '0' || ch > '9') return false;
        value = value * 10 + static_cast<unsigned>(ch - '0');
        if (value > 0xFFFFFFFFULL) return false;
    }
    out = static_cast<std::uint32_t>(value);
    return true;
}

bool parse_moves(std::string_view text,
                 std::vector<std::pair<std::uint32_t, std::uint32_t>>& out) {
    out.clear();
    if (text.empty() || text == "-") return false;
    for (const auto token : split(text, ',')) {
        const auto fields = split(token, ':');
        std::uint32_t slot = 0;
        std::uint32_t target = 0;
        if (fields.size() != 2 || !parse_u32(fields[0], slot) ||
            !parse_u32(fields[1], target)) {
            return false;
        }
        out.emplace_back(slot, target);
    }
    return true;
}

std::string join(std::span<const std::string_view> parts, std::size_t from) {
    std::string text;
    for (std::size_t i = from; i < parts.size(); ++i) {
        if (i > from) text.push_back(':');
        text.append(parts[i]);
    }
    return text;
}

bool moves_in_range(const CraftSpec& spec) noexcept {
    for (const auto& move : spec.moves) {
        if (move.first >= kLinks || move.second >= kPopulation) return false;
    }
    return true;
}

bool parse_craft_spec(std::string_view text, CraftSpec& out, std::string& error) {
    out = CraftSpec{};
    error.clear();
    const auto parts = split(text, ':');
    if (parts.size() < 2) {
        error = "invalid spec";
        return false;
    }
    const std::string_view kind = parts[0];
    if (kind == "at") {
        out.kind = CraftSpecKind::At;
        if (parts.size() < 3 || !parse_u32(parts[1], out.steps) ||
            !parse_moves(join(parts, 2), out.moves)) {
            error = "invalid spec";
            return false;
        }
        if (out.steps < 1 || out.steps > kSteps || out.moves.empty() ||
            !moves_in_range(out)) {
            error = "spec out of range";
            return false;
        }
        return true;
    }
    if (kind == "cut") {
        out.kind = CraftSpecKind::Cut;
        if (parts.size() != 3 || !parse_u32(parts[1], out.steps)) {
            error = "invalid spec";
            return false;
        }
        for (const auto token : split(parts[2], ',')) {
            std::uint32_t slot = 0;
            if (!parse_u32(token, slot)) {
                error = "invalid spec";
                return false;
            }
            out.slots.push_back(slot);
        }
        if (out.steps < 1 || out.steps > kSteps || out.slots.empty()) {
            error = "spec out of range";
            return false;
        }
        for (const auto slot : out.slots) {
            if (slot >= kLinks) {
                error = "spec out of range";
                return false;
            }
        }
        return true;
    }
    if (kind == "seq") {
        out.kind = CraftSpecKind::Seq;
        if (parts.size() < 4 || !parse_u32(parts[1], out.steps) ||
            !parse_u32(parts[2], out.first_step_limit) ||
            !parse_moves(join(parts, 3), out.moves)) {
            error = "invalid spec";
            return false;
        }
        if (out.steps < 1 || out.steps > kSteps || out.moves.empty() ||
            !moves_in_range(out)) {
            error = "spec out of range";
            return false;
        }
        return true;
    }
    error = "invalid spec";
    return false;
}

}  // namespace

CraftResult craft_nonce(const Context& context,
                        const std::array<std::uint8_t, 32>& public_key,
                        const std::array<std::uint8_t, 32>& anchor_tick_digest,
                        const Ann& parent, const CraftRequest& request) {
    CraftResult result;
    auto fail = [&result](const char* message) -> CraftResult {
        result.ok = false;
        result.error = message;
        return result;
    };

    const std::uint32_t changes_per_step = request.changes_per_step;
    if (changes_per_step < 1 || changes_per_step > kMaxChangesPerStep) {
        return fail("invalid changes_per_step");
    }
    if (request.mutation_budget > 255) return fail("invalid mutation_budget");
    if (request.want == 0 || request.want > 256) return fail("invalid want");
    const std::uint64_t max_tries =
        request.max_tries == 0 ? 0xFFFFFFFFFFFFFFFFULL : request.max_tries;
    if (validate_ann(parent) != AnnError::None) return fail("invalid parent ann");

    unsigned threads = request.threads;
    if (threads == 0) threads = std::max(1U, std::thread::hardware_concurrency());
    if (threads > kMaxThreads) return fail("invalid threads");

    CraftSpec spec;
    if (!parse_craft_spec(request.spec, spec, result.error)) {
        result.ok = false;
        return result;
    }
    if (spec.kind == CraftSpecKind::Seq && changes_per_step != 1) {
        return fail("seq spec requires changes_per_step 1");
    }
    if (request.deadline.expired()) {
        result.deadline_hit = true;
        return fail("deadline_exceeded");
    }

    const std::uint8_t* pool = context.pool().bytes();

    // seq: every LCG state whose pool value makes one of the wanted changes, so
    // a candidate is compared against the small hot set instead of the pool.
    // Precomputing costs one pass over all 2^32 states; for a try budget that
    // cannot reach that many pool reads the direct per-step test is cheaper and
    // yields the same hits for the same counter sequence.
    const bool use_hot =
        spec.kind == CraftSpecKind::Seq &&
        (max_tries == 0xFFFFFFFFFFFFFFFFULL ||
         max_tries > ((1ULL << 32) / spec.steps));
    std::unordered_set<std::uint32_t> hot;
    if (use_hot) {
        std::atomic<bool> aborted{false};
        std::mutex hot_mutex;
        std::vector<std::thread> scanners;
        scanners.reserve(threads);
        const std::uint64_t span = (1ULL << 32) / threads + 1;
        for (unsigned t = 0; t < threads; ++t) {
            scanners.emplace_back([&, t]() {
                std::vector<std::uint32_t> local;
                const std::uint64_t begin = t * span;
                const std::uint64_t end =
                    std::min<std::uint64_t>(1ULL << 32, begin + span);
                for (std::uint64_t x = begin; x < end; ++x) {
                    if (request.deadline.enabled() &&
                        ((x - begin) & ((1ULL << 20) - 1)) == 0 &&
                        request.deadline.expired()) {
                        aborted.store(true, std::memory_order_relaxed);
                        break;
                    }
                    const std::uint64_t value =
                        pool_at(pool, static_cast<std::uint32_t>(x));
                    const auto slot = static_cast<std::uint32_t>(value % kLinks);
                    for (const auto& move : spec.moves) {
                        if (move.first == slot &&
                            makes_change(value, parent, move.first, move.second)) {
                            local.push_back(static_cast<std::uint32_t>(x));
                            break;
                        }
                    }
                }
                if (!local.empty()) {
                    std::lock_guard<std::mutex> lock(hot_mutex);
                    hot.insert(local.begin(), local.end());
                }
            });
        }
        for (auto& scanner : scanners) scanner.join();
        if (aborted.load(std::memory_order_relaxed)) {
            result.deadline_hit = true;
            return fail("deadline_exceeded");
        }
    }

    const std::uint64_t start = request.counter_start
                                    ? (*request.counter_start & kStartMask)
                                    : random_start();
    std::atomic<std::uint64_t> tries{0};
    std::atomic<std::uint32_t> found{0};
    std::atomic<bool> aborted{false};
    std::mutex hits_mutex;
    std::vector<CraftHit> hits;
    hits.reserve(request.want);

    std::vector<std::thread> workers;
    workers.reserve(threads);
    for (unsigned t = 0; t < threads; ++t) {
        workers.emplace_back([&, t]() {
            std::uint8_t nonce[kNonceBytes];
            std::uint32_t words[8];
            unsigned since_deadline_check = 0;
            for (std::uint64_t k = t;; k += threads) {
                if (found.load(std::memory_order_relaxed) >= request.want ||
                    tries.load(std::memory_order_relaxed) >= max_tries) {
                    return;
                }
                if (request.deadline.enabled() &&
                    ++since_deadline_check >= 1024) {
                    since_deadline_check = 0;
                    if (request.deadline.expired()) {
                        aborted.store(true, std::memory_order_relaxed);
                        return;
                    }
                }
                tries.fetch_add(1, std::memory_order_relaxed);
                const std::uint64_t counter = (start + k) & kCounterMask;
                craft_nonce_bytes(nonce, changes_per_step, request.mutation_budget,
                                  counter, request.salt);
                stream_words(public_key.data(), nonce, anchor_tick_digest.data(),
                             words);

                std::uint32_t hit_k = request.mutation_budget;
                bool ok = true;
                if (spec.kind == CraftSpecKind::At) {
                    for (const auto& move : spec.moves) {
                        bool any = false;
                        for (std::uint32_t s = 0; s < spec.steps && !any; ++s) {
                            for (std::uint32_t i = 0;
                                 i < changes_per_step && !any; ++i) {
                                any = makes_change(
                                    pool_at(pool, word_at(words, s * kStride + i)),
                                    parent, move.first, move.second);
                            }
                        }
                        if (!any) {
                            ok = false;
                            break;
                        }
                    }
                } else if (spec.kind == CraftSpecKind::Cut) {
                    for (const auto slot : spec.slots) {
                        bool any = false;
                        for (std::uint32_t s = 0; s < spec.steps && !any; ++s) {
                            for (std::uint32_t i = 0;
                                 i < changes_per_step && !any; ++i) {
                                any = pool_at(pool, word_at(words, s * kStride + i)) %
                                          kLinks ==
                                      slot;
                            }
                        }
                        if (!any) {
                            ok = false;
                            break;
                        }
                    }
                } else {  // seq, changes_per_step == 1
                    std::size_t next = 0;
                    std::uint32_t first = 0;
                    for (std::uint32_t s = 0;
                         s < spec.steps && next < spec.moves.size(); ++s) {
                        const std::uint32_t x = word_at(words, s * kStride);
                        if (use_hot && hot.find(x) == hot.end()) continue;
                        const auto& move = spec.moves[next];
                        if (makes_change(pool_at(pool, x), parent, move.first,
                                         move.second)) {
                            if (next == 0) {
                                first = s;
                                if (spec.first_step_limit != 0 &&
                                    s >= spec.first_step_limit) {
                                    break;
                                }
                            }
                            ++next;
                        }
                    }
                    ok = next == spec.moves.size();
                    if (ok && spec.first_step_limit != 0) hit_k = first + 1;
                }
                if (!ok) continue;
                if (found.fetch_add(1, std::memory_order_relaxed) >=
                    request.want) {
                    return;
                }
                std::lock_guard<std::mutex> lock(hits_mutex);
                hits.push_back(CraftHit{counter, hit_k});
            }
        });
    }
    for (auto& worker : workers) worker.join();

    result.tries = tries.load(std::memory_order_relaxed);
    result.hits = std::move(hits);
    if (aborted.load(std::memory_order_relaxed)) {
        result.deadline_hit = true;
        return fail("deadline_exceeded");
    }
    result.ok = true;
    return result;
}

}  // namespace glyph::scorer
