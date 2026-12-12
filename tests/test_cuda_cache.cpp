// CUDA buffer-cache tests.
//
// The policy half runs on every build with a fake allocator: grow-only
// power-of-two buckets, odd sizes, the process-wide cap, LRU eviction, pressure
// bypass, allocation failure, and generation invalidation after a context
// reset. The GPU half compares the cached path bit-for-bit with the retained
// allocate-per-call implementation and is skipped when no device is present.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <utility>
#include <vector>

#include "core/core_cuda_cache.hpp"

#if defined(GLYPH_SCORER_ENABLE_CUDA)
#include "core/core_cuda.hpp"
#include "glyph/scorer/ann.hpp"
#include "glyph/scorer/constants.hpp"
#include "glyph/scorer/context.hpp"
#include "glyph/scorer/scorer.hpp"
#include "provider_fixture.hpp"
#endif

namespace {

int g_checks = 0;
int g_failures = 0;

void failure(const char* file, int line, const char* expression) {
    ++g_failures;
    std::fprintf(stderr, "FAIL %s:%d: %s\n", file, line, expression);
}

#define CHECK(expression)                                             \
    do {                                                              \
        ++g_checks;                                                   \
        if (!(expression)) failure(__FILE__, __LINE__, #expression);  \
    } while (false)

#define CHECK_EQ(lhs, rhs)                                                  \
    do {                                                                    \
        ++g_checks;                                                         \
        const auto left = (lhs);                                            \
        const auto right = (rhs);                                           \
        if (!(left == right)) {                                             \
            std::fprintf(stderr, "FAIL %s:%d: %s == %s (%llu vs %llu)\n",   \
                         __FILE__, __LINE__, #lhs, #rhs,                    \
                         static_cast<unsigned long long>(left),             \
                         static_cast<unsigned long long>(right));           \
            ++g_failures;                                                   \
        }                                                                   \
    } while (false)

using glyph::scorer::cuda::detail::cache_bucket_bytes;
using glyph::scorer::cuda::detail::CachedBlocks;

struct FakeMemory {
    ~FakeMemory() {
        for (const auto& entry : blocks) std::free(entry.first);
    }

    std::size_t live = 0;
    std::size_t peak = 0;
    std::size_t allocations = 0;
    std::size_t frees = 0;
    std::size_t fail_after = std::numeric_limits<std::size_t>::max();
    std::map<void*, std::size_t> blocks;
    std::vector<void*> freed;
};

struct FakeHooks {
    std::shared_ptr<FakeMemory> memory;

    void* allocate(int /*device*/, std::size_t bytes) {
        if (memory->allocations >= memory->fail_after) return nullptr;
        void* pointer = std::malloc(bytes);
        if (pointer == nullptr) return nullptr;
        ++memory->allocations;
        memory->live += bytes;
        if (memory->live > memory->peak) memory->peak = memory->live;
        memory->blocks.emplace(pointer, bytes);
        return pointer;
    }

    void free(int /*device*/, void* pointer) {
        const auto it = memory->blocks.find(pointer);
        if (it == memory->blocks.end()) return;
        memory->live -= it->second;
        memory->blocks.erase(it);
        ++memory->frees;
        memory->freed.push_back(pointer);
        std::free(pointer);
    }
};

using Cache = CachedBlocks<FakeHooks>;

struct CacheFixture {
    std::shared_ptr<FakeMemory> memory = std::make_shared<FakeMemory>();
    Cache cache{FakeHooks{memory}};

    explicit CacheFixture(std::size_t limit) { cache.set_limit(limit); }
    ~CacheFixture() { cache.clear(); }
};

void test_bucket_sizes() {
    CHECK_EQ(cache_bucket_bytes(0), std::size_t{0});
    CHECK_EQ(cache_bucket_bytes(1), std::size_t{256});
    CHECK_EQ(cache_bucket_bytes(256), std::size_t{256});
    CHECK_EQ(cache_bucket_bytes(257), std::size_t{512});
    CHECK_EQ(cache_bucket_bytes(1024), std::size_t{1024});
    CHECK_EQ(cache_bucket_bytes(1025), std::size_t{2048});
    CHECK_EQ(cache_bucket_bytes(8766), std::size_t{16384});
    CHECK_EQ(cache_bucket_bytes(34816), std::size_t{65536});
    CHECK_EQ(cache_bucket_bytes(std::numeric_limits<std::size_t>::max()),
             std::size_t{0});
}

void test_budget_parsing() {
    using glyph::scorer::cuda::detail::cache_budget_bytes;
    const std::size_t default_bytes = static_cast<std::size_t>(512) << 20U;
    CHECK_EQ(cache_budget_bytes(nullptr), default_bytes);
    CHECK_EQ(cache_budget_bytes(""), default_bytes);
    CHECK_EQ(cache_budget_bytes("0"), std::size_t{0});
    CHECK_EQ(cache_budget_bytes("16"), static_cast<std::size_t>(16) << 20U);
    CHECK_EQ(cache_budget_bytes("512"), default_bytes);
    CHECK_EQ(cache_budget_bytes("1x"), default_bytes);
    CHECK_EQ(cache_budget_bytes(" 8"), default_bytes);
    CHECK_EQ(cache_budget_bytes("99999999999999999999999999"), default_bytes);
}

void test_grow_and_shrink() {
    CacheFixture fixture{static_cast<std::size_t>(16) << 20U};
    auto& memory = fixture.memory;
    auto& cache = fixture.cache;

    auto small = cache.acquire(0, 100, cache.generation(0));
    CHECK(static_cast<bool>(small));
    CHECK_EQ(small.bytes, std::size_t{256});
    CHECK(small.cached);
    void* const first = small.pointer;
    cache.release(small);

    // A smaller request reuses the larger block; the bucket does not shrink.
    auto reused = cache.acquire(0, 200, cache.generation(0));
    CHECK(reused.pointer == first);
    CHECK_EQ(memory->allocations, std::size_t{1});
    cache.release(reused);

    // A larger request takes the next power-of-two bucket.
    auto grown = cache.acquire(0, 300, cache.generation(0));
    CHECK(static_cast<bool>(grown));
    CHECK_EQ(grown.bytes, std::size_t{512});
    CHECK_EQ(memory->allocations, std::size_t{2});
    cache.release(grown);
    CHECK_EQ(cache.retained_bytes(), std::size_t{256 + 512});
    CHECK_EQ(memory->live, std::size_t{256 + 512});

    // Odd byte counts round up without wasting a larger class.
    auto odd = cache.acquire(0, 4097, cache.generation(0));
    CHECK_EQ(odd.bytes, std::size_t{8192});
    cache.release(odd);
}

void test_pressure_and_lru() {
    CacheFixture fixture{std::size_t{3072}};
    auto& memory = fixture.memory;
    auto& cache = fixture.cache;

    auto a = cache.acquire(0, 256, cache.generation(0));
    void* const a_pointer = a.pointer;
    cache.release(a);
    auto b = cache.acquire(0, 1024, cache.generation(0));
    void* const b_pointer = b.pointer;
    cache.release(b);
    CHECK_EQ(memory->live, std::size_t{1280});

    // Touch the smaller block so the larger one becomes least recently used.
    auto touched = cache.acquire(0, 256, cache.generation(0));
    CHECK(touched.pointer == a_pointer);
    CHECK_EQ(touched.bytes, std::size_t{256});
    cache.release(touched);

    // No free block holds 2048 bytes, so the cap must evict the 1024-byte
    // block while keeping the recently used 256-byte block.
    auto c = cache.acquire(0, 2048, cache.generation(0));
    CHECK(static_cast<bool>(c));
    CHECK_EQ(memory->frees, std::size_t{1});
    CHECK(memory->freed.front() == b_pointer);
    CHECK(memory->blocks.find(a_pointer) != memory->blocks.end());
    cache.release(c);
    CHECK_EQ(cache.retained_bytes(), std::size_t{256 + 2048});
}

void test_grow_only_reuse() {
    CacheFixture fixture{static_cast<std::size_t>(1) << 20U};
    auto& memory = fixture.memory;
    auto& cache = fixture.cache;

    auto grown = cache.acquire(0, 4096, cache.generation(0));
    void* const grown_pointer = grown.pointer;
    cache.release(grown);
    auto smaller = cache.acquire(0, 100, cache.generation(0));
    CHECK(smaller.pointer == grown_pointer);
    CHECK_EQ(smaller.bytes, std::size_t{4096});
    CHECK_EQ(memory->allocations, std::size_t{1});
    cache.release(smaller);
}

void test_pressure_bypass() {
    CacheFixture fixture{std::size_t{1024}};
    auto& memory = fixture.memory;
    auto& cache = fixture.cache;

    auto oversize = cache.acquire(0, 2048, cache.generation(0));
    CHECK(static_cast<bool>(oversize));
    CHECK(!oversize.cached);
    CHECK_EQ(oversize.bytes, std::size_t{2048});
    CHECK_EQ(memory->live, std::size_t{2048});
    CHECK_EQ(cache.retained_bytes(), std::size_t{0});
    CHECK_EQ(cache.live_bytes(), std::size_t{0});
    cache.release(oversize);
    CHECK_EQ(memory->live, std::size_t{0});
    CHECK_EQ(memory->frees, std::size_t{1});

    cache.set_limit(0);
    auto disabled = cache.acquire(0, 64, cache.generation(0));
    CHECK(static_cast<bool>(disabled));
    CHECK(!disabled.cached);
    cache.release(disabled);
    CHECK_EQ(cache.retained_bytes(), std::size_t{0});

    // A block leased before the limit drops is freed, not retained.
    CacheFixture shrinking{std::size_t{1024}};
    auto held = shrinking.cache.acquire(0, 1024, shrinking.cache.generation(0));
    CHECK(static_cast<bool>(held));
    CHECK(held.cached);
    shrinking.cache.set_limit(0);
    shrinking.cache.release(held);
    CHECK_EQ(shrinking.cache.retained_bytes(), std::size_t{0});
    CHECK_EQ(shrinking.memory->live, std::size_t{0});
}

void test_allocation_failure() {
    CacheFixture fixture{static_cast<std::size_t>(1) << 20U};
    auto& memory = fixture.memory;
    auto& cache = fixture.cache;

    memory->fail_after = 0;
    auto failed = cache.acquire(0, 256, cache.generation(0));
    CHECK(!failed);
    CHECK_EQ(memory->live, std::size_t{0});

    // First allocation succeeds, the next fails; the caller clears and retries.
    memory->fail_after = 1;
    auto first = cache.acquire(0, 256, cache.generation(0));
    CHECK(static_cast<bool>(first));
    auto second = cache.acquire(0, 512, cache.generation(0));
    CHECK(!second);
    cache.release(first);
    cache.clear();
    CHECK_EQ(memory->live, std::size_t{0});

    memory->fail_after = std::numeric_limits<std::size_t>::max();
    auto retried = cache.acquire(0, 512, cache.generation(0));
    CHECK(static_cast<bool>(retried));
    cache.release(retried);
}

void test_generation_invalidation() {
    CacheFixture fixture{static_cast<std::size_t>(1) << 20U};
    auto& memory = fixture.memory;
    auto& cache = fixture.cache;

    auto lease = cache.acquire(0, 100, cache.generation(0));
    CHECK(static_cast<bool>(lease));
    const std::uint64_t stale = lease.generation;
    CHECK_EQ(cache.bump_generation(0), stale + 1);
    cache.release(lease, true);
    CHECK_EQ(cache.retained_bytes(), std::size_t{0});
    CHECK_EQ(cache.live_bytes(), std::size_t{0});
    CHECK_EQ(memory->frees, std::size_t{1});
}

void test_clear_keeps_leased_accounting() {
    CacheFixture fixture{static_cast<std::size_t>(1) << 20U};
    auto& memory = fixture.memory;
    auto& cache = fixture.cache;

    auto held = cache.acquire(0, 256, cache.generation(0));
    CHECK(static_cast<bool>(held));
    auto returned = cache.acquire(0, 512, cache.generation(0));
    cache.release(returned);
    CHECK_EQ(cache.live_bytes(), std::size_t{768});
    cache.clear();
    CHECK_EQ(cache.live_bytes(), std::size_t{256});
    CHECK_EQ(cache.retained_bytes(), std::size_t{0});
    cache.release(held);
    CHECK_EQ(cache.live_bytes(), std::size_t{256});
    CHECK_EQ(cache.retained_bytes(), std::size_t{256});
    cache.clear();
    CHECK_EQ(cache.live_bytes(), std::size_t{0});
    CHECK_EQ(memory->live, std::size_t{0});
}

void test_cross_device_cap() {
    CacheFixture fixture{std::size_t{512}};
    auto& memory = fixture.memory;
    auto& cache = fixture.cache;

    auto first = cache.acquire(0, 256, cache.generation(0));
    cache.release(first);
    auto second = cache.acquire(1, 256, cache.generation(1));
    cache.release(second);
    CHECK_EQ(cache.retained_bytes(), std::size_t{512});

    auto third = cache.acquire(0, 512, cache.generation(0));
    CHECK(static_cast<bool>(third));
    CHECK_EQ(memory->frees, std::size_t{2});
    CHECK_EQ(cache.retained_bytes(0), std::size_t{0});
    CHECK_EQ(cache.retained_bytes(1), std::size_t{0});
    cache.release(third);
    CHECK_EQ(cache.retained_bytes(), std::size_t{512});

    cache.clear_device(0);
    CHECK_EQ(cache.retained_bytes(0), std::size_t{0});
    cache.clear();
    CHECK_EQ(cache.retained_blocks(), std::size_t{0});
    CHECK_EQ(memory->live, std::size_t{0});
}

#if defined(GLYPH_SCORER_ENABLE_CUDA)

struct Batch {
    std::vector<std::uint32_t> errors;
    std::vector<std::uint32_t> shifts;
};

constexpr std::uint32_t kShiftLimit = 6;

std::vector<std::uint8_t> provider_targets() {
    std::vector<std::uint8_t> targets;
    targets.reserve(glyph::scorer::fixtures::kProviderTargets.size());
    for (const char value : glyph::scorer::fixtures::kProviderTargets) {
        targets.push_back(value == '1' ? std::uint8_t{1} : std::uint8_t{0});
    }
    return targets;
}

std::vector<std::uint8_t> make_nonces(std::size_t count) {
    std::vector<std::uint8_t> nonces(count * 32, 0);
    std::uint64_t state = 0x9E3779B97F4A7C15ULL;
    for (std::size_t i = 0; i < count; ++i) {
        auto* nonce = nonces.data() + i * 32;
        for (std::size_t byte = 0; byte < 32; ++byte) {
            state ^= state << 13U;
            state ^= state >> 7U;
            state ^= state << 17U;
            nonce[byte] = static_cast<std::uint8_t>(state & 0xFFU);
        }
        nonce[0] = 1;
        nonce[1] = static_cast<std::uint8_t>(0x20U | (1U + (i % 10U)));
        nonce[2] = static_cast<std::uint8_t>(i % 4U);
    }
    return nonces;
}

bool run_batch(const glyph::scorer::Context& context,
               const std::vector<std::uint8_t>& ann,
               const std::vector<std::uint8_t>& targets,
               const std::vector<std::uint8_t>& nonces, std::size_t count,
               bool cached, Batch& out) {
    out.errors.assign(count, 0);
    out.shifts.assign(count, 0);
    const auto score = cached ? glyph::scorer::cuda::score_batch
                              : glyph::scorer::cuda::score_batch_uncached;
    return score(ann.data(), targets.data(), targets.size(), kShiftLimit, 0,
                 glyph::scorer::fixtures::kProviderPublicKey.data(), nonces.data(),
                 count, glyph::scorer::fixtures::kProviderAnchorDigest.data(),
                 context.pool(), context.control_index(), context.output_index(),
                 out.errors.data(), out.shifts.data());
}

bool same(const std::vector<std::uint32_t>& left,
          const std::vector<std::uint32_t>& right) {
    return left.size() == right.size() &&
           std::memcmp(left.data(), right.data(),
                       left.size() * sizeof(std::uint32_t)) == 0;
}

void check_equivalent(const glyph::scorer::Context& context,
                      const std::vector<std::uint8_t>& ann,
                      const std::vector<std::uint8_t>& targets, std::size_t count,
                      const char* label) {
    const auto nonces = make_nonces(count);
    Batch cached;
    Batch reference;
    CHECK(run_batch(context, ann, targets, nonces, count, true, cached));
    CHECK(run_batch(context, ann, targets, nonces, count, false, reference));
    if (!same(cached.errors, reference.errors) ||
        !same(cached.shifts, reference.shifts)) {
        std::fprintf(stderr, "FAIL cuda cache equivalence (%s, count=%zu)\n", label,
                     count);
        ++g_failures;
    }
    ++g_checks;
}

void test_cuda_equivalence() {
    if (!glyph::scorer::cuda::available()) {
        std::fprintf(stderr, "skip CUDA cache equivalence (no device)\n");
        return;
    }
    const auto context =
        glyph::scorer::Context::create(glyph::scorer::fixtures::kProviderSpectrumDigest.data());
    CHECK(context != nullptr);
    if (!context) return;
    const glyph::scorer::Ann root = glyph::scorer::derive_root_ann(
        *context, glyph::scorer::fixtures::kProviderPublicKey);
    std::vector<std::uint8_t> ann(glyph::scorer::kAnnBytes);
    glyph::scorer::encode_ann(root, ann);
    const std::vector<std::uint8_t> targets = provider_targets();

    glyph::scorer::cuda::set_cache_limit(static_cast<std::size_t>(256) << 20U);
    check_equivalent(*context, ann, targets, 1, "grow baseline");
    check_equivalent(*context, ann, targets, 2, "grow baseline");
    check_equivalent(*context, ann, targets, 3, "odd size");

    // Grow the seed/nonce buckets with four nonces, then shrink to one: the
    // larger cached blocks must produce the same result for the shorter tail.
    check_equivalent(*context, ann, targets, 4, "grow");
    check_equivalent(*context, ann, targets, 1, "shrink after grow");

    // Pressure: seeds alone exceed the limit, so those blocks bypass the cache
    // while parent/targets stay cached. Both paths must agree.
    glyph::scorer::cuda::set_cache_limit(static_cast<std::size_t>(64) << 10U);
    check_equivalent(*context, ann, targets, 2, "pressure");
    glyph::scorer::cuda::set_cache_limit(0);
    check_equivalent(*context, ann, targets, 2, "cache disabled");

    // Recoverable allocation failure: two forced failures make the cached
    // acquisition clear the cache and fall back to allocate-per-call once.
    glyph::scorer::cuda::set_cache_limit(static_cast<std::size_t>(256) << 20U);
    glyph::scorer::cuda::set_cache_allocation_failures(2);
    check_equivalent(*context, ann, targets, 2, "allocation fallback");
    glyph::scorer::cuda::set_cache_allocation_failures(0);

    // The cached parent-rating path must match the pinned fixture.
    std::uint32_t parent_error = 0;
    std::uint32_t parent_shift = 0;
    CHECK(glyph::scorer::cuda::parent_rating(
        ann.data(), targets.data(), targets.size(), kShiftLimit, 0,
        context->control_index(), context->output_index(), &parent_error,
        &parent_shift, 0));
    CHECK_EQ(parent_error, 5884U);
    CHECK_EQ(parent_shift, 0U);
}

#else

void test_cuda_equivalence() {}

#endif

}  // namespace

int test_cuda_cache_policy() {
    test_bucket_sizes();
    test_budget_parsing();
    test_grow_and_shrink();
    test_pressure_and_lru();
    test_grow_only_reuse();
    test_pressure_bypass();
    test_allocation_failure();
    test_generation_invalidation();
    test_clear_keeps_leased_accounting();
    test_cross_device_cap();
    return g_failures;
}

int test_cuda_cache_equivalence() {
    test_cuda_equivalence();
    return g_failures;
}
