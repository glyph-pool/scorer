// CUDA device buffer cache policy.
//
// The policy here is device-agnostic: it decides power-of-two bucket sizes,
// keeps a process-wide byte budget across devices, and evicts least recently
// used free blocks. The CUDA translation unit supplies the allocate/free hooks;
// the unit tests supply a fake allocator, so the grow/shrink/pressure rules are
// testable without a GPU.
//
// Buckets only grow: a cached block is keyed by its power-of-two byte size, so
// a later smaller request reuses the larger block and a larger request takes
// the next bucket. Free blocks are never shrunk in place; they leave the cache
// only through LRU eviction, an explicit clear, or the device changing context.

#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <list>
#include <map>
#include <mutex>
#include <utility>

namespace glyph::scorer::cuda::detail {

inline constexpr std::size_t kMinCacheBucketBytes = 256;
inline constexpr std::uint64_t kDefaultCacheMegabytes = 512;

// Smallest power-of-two bucket that holds `required` bytes, with a 256-byte
// floor. Returns 0 when the request cannot be represented as a size_t bucket.
[[nodiscard]] inline std::size_t cache_bucket_bytes(std::size_t required) noexcept {
    if (required == 0) return 0;
    std::size_t bucket = kMinCacheBucketBytes;
    while (bucket < required) {
        if (bucket > (std::numeric_limits<std::size_t>::max() >> 1U)) return 0;
        bucket <<= 1U;
    }
    return bucket;
}

// GLYPH_SCORER_CUDA_CACHE_MB: a decimal megabyte count. An absent, empty or
// malformed value falls back to 512 MiB; an explicit 0 disables retention.
[[nodiscard]] inline std::uint64_t cache_budget_megabytes(const char* text) noexcept {
    if (text == nullptr || *text == '\0') return kDefaultCacheMegabytes;
    std::uint64_t value = 0;
    for (const char* cursor = text; *cursor != '\0'; ++cursor) {
        if (*cursor < '0' || *cursor > '9') return kDefaultCacheMegabytes;
        const std::uint64_t digit = static_cast<std::uint64_t>(*cursor - '0');
        if (value > (std::numeric_limits<std::uint64_t>::max() - digit) / 10U) {
            return kDefaultCacheMegabytes;
        }
        value = value * 10U + digit;
    }
    return value;
}

[[nodiscard]] inline std::size_t cache_budget_bytes(const char* text) noexcept {
    const std::uint64_t megabytes = cache_budget_megabytes(text);
    constexpr std::uint64_t kMaxMegabytes =
        std::numeric_limits<std::size_t>::max() >> 20U;
    if (megabytes > kMaxMegabytes) return std::numeric_limits<std::size_t>::max();
    return static_cast<std::size_t>(megabytes) << 20U;
}

// A process-wide free list of device blocks.
//
// Hooks must provide:
//   void* allocate(int device, std::size_t bytes);
//   void  free(int device, void* pointer);
// Both may be called while the cache mutex is held and must not re-enter the
// cache. `device` is opaque to the policy; generation numbers let the caller
// invalidate leases taken before a device context reset.
template <typename Hooks>
class CachedBlocks {
  public:
    struct Lease {
        void* pointer = nullptr;
        std::size_t bytes = 0;
        std::uint64_t generation = 0;
        int device = 0;
        bool cached = false;

        [[nodiscard]] explicit operator bool() const noexcept {
            return pointer != nullptr;
        }
    };

    explicit CachedBlocks(Hooks hooks) : hooks_(std::move(hooks)) {}

    CachedBlocks(const CachedBlocks&) = delete;
    CachedBlocks& operator=(const CachedBlocks&) = delete;

    // Total bytes the cache may own, free plus in-use. Zero disables retention.
    void set_limit(std::size_t bytes) {
        const std::lock_guard<std::mutex> lock(mutex_);
        limit_ = bytes;
        trim_locked();
    }

    [[nodiscard]] std::size_t limit() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return limit_;
    }

    // Bytes currently owned by the cache, whether free or leased out.
    [[nodiscard]] std::size_t live_bytes() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return live_;
    }

    // Bytes retained in the free list, per device or in total.
    [[nodiscard]] std::size_t retained_bytes() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return retained_bytes_locked();
    }

    [[nodiscard]] std::size_t retained_bytes(int device) const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return retained_bytes_locked(device);
    }

    [[nodiscard]] std::size_t retained_blocks() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return blocks_.size();
    }

    [[nodiscard]] std::uint64_t generation(int device) const {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto it = generations_.find(device);
        return it == generations_.end() ? 0 : it->second;
    }

    // Invalidate every lease and cached block for a device whose CUDA context
    // was reset or destroyed. Leases released afterwards are freed, not cached.
    std::uint64_t bump_generation(int device) {
        const std::lock_guard<std::mutex> lock(mutex_);
        std::uint64_t& value = generations_[device];
        ++value;
        return value;
    }

    // Acquire a block of at least `required` bytes for `device`. Returns a
    // cached lease when the block becomes part of the cache, an uncached lease
    // when the budget cannot hold it, and an empty lease when allocation fails.
    [[nodiscard]] Lease acquire(int device, std::size_t required,
                                std::uint64_t generation) {
        if (required == 0) return {};
        const std::size_t bucket = cache_bucket_bytes(required);
        if (bucket == 0) return {};
        const std::lock_guard<std::mutex> lock(mutex_);

        if (limit_ != 0 && bucket <= limit_) {
            // Grow-only reuse: take the smallest free block that still holds
            // the request, so a bucket that grew keeps serving smaller calls.
            auto best = blocks_.end();
            for (auto it = blocks_.begin(); it != blocks_.end(); ++it) {
                if (it->device != device || it->bytes < bucket) continue;
                if (best == blocks_.end() || it->bytes < best->bytes) best = it;
            }
            if (best != blocks_.end()) {
                const Block block = *best;
                blocks_.erase(best);
                return Lease{block.pointer, block.bytes, generation, device, true};
            }
            while ((live_ > limit_ || bucket > limit_ - live_) && evict_locked()) {
            }
            if (live_ <= limit_ && bucket <= limit_ - live_) {
                void* pointer = hooks_.allocate(device, bucket);
                if (pointer == nullptr) return {};
                live_ += bucket;
                return Lease{pointer, bucket, generation, device, true};
            }
        }

        // Budget pressure or a disabled cache: use the block for this call only.
        void* pointer = hooks_.allocate(device, bucket);
        if (pointer == nullptr) return {};
        return Lease{pointer, bucket, generation, device, false};
    }

    // Return a lease to the cache. A cached lease is retained unless the
    // caller says otherwise or the device generation changed (context reset).
    void release(const Lease& lease, bool retain = true) {
        if (lease.pointer == nullptr) return;
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto it = generations_.find(lease.device);
        const bool current_generation =
            it == generations_.end() ? lease.generation == 0
                                     : it->second == lease.generation;
        if (lease.cached && retain && current_generation && limit_ != 0 &&
            lease.bytes <= limit_) {
            blocks_.push_front(Block{lease.pointer, lease.bytes, lease.device});
            // A lowered limit may only become satisfiable once this lease is
            // returned; trim keeps retention within the new cap.
            trim_locked();
            return;
        }
        hooks_.free(lease.device, lease.pointer);
        if (lease.cached && live_ >= lease.bytes) live_ -= lease.bytes;
    }

    // Free every retained block for one device. Leased blocks are unaffected.
    void clear_device(int device) {
        const std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = blocks_.begin(); it != blocks_.end();) {
            if (it->device == device) {
                const Block block = *it;
                it = blocks_.erase(it);
                live_ -= block.bytes;
                hooks_.free(block.device, block.pointer);
            } else {
                ++it;
            }
        }
    }

    // Free every retained block on every device. Leased blocks are unaffected
    // and stay accounted until they are released.
    void clear() {
        const std::lock_guard<std::mutex> lock(mutex_);
        for (const Block& block : blocks_) {
            hooks_.free(block.device, block.pointer);
            live_ -= block.bytes;
        }
        blocks_.clear();
    }

  private:
    struct Block {
        void* pointer;
        std::size_t bytes;
        int device;
    };

    [[nodiscard]] std::size_t retained_bytes_locked(int device) const {
        std::size_t total = 0;
        for (const Block& block : blocks_) {
            if (block.device == device) total += block.bytes;
        }
        return total;
    }

    [[nodiscard]] std::size_t retained_bytes_locked() const {
        std::size_t total = 0;
        for (const Block& block : blocks_) total += block.bytes;
        return total;
    }

    bool evict_locked() {
        if (blocks_.empty()) return false;
        const Block block = blocks_.back();
        blocks_.pop_back();
        live_ -= block.bytes;
        hooks_.free(block.device, block.pointer);
        return true;
    }

    // Keep `live_` within a newly lowered limit by dropping least recently used
    // free blocks. Blocks leased to callers cannot be reclaimed here.
    void trim_locked() {
        while (live_ > limit_ && evict_locked()) {
        }
    }

    mutable std::mutex mutex_;
    Hooks hooks_;
    std::size_t limit_ = static_cast<std::size_t>(kDefaultCacheMegabytes) << 20U;
    std::size_t live_ = 0;
    std::map<int, std::uint64_t> generations_;
    // Front is most recently released; eviction takes from the back.
    std::list<Block> blocks_;
};

}  // namespace glyph::scorer::cuda::detail
