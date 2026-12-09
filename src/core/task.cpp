#include "glyph/scorer/task.hpp"

#include <algorithm>
#include <cstring>
#include <span>
#include <utility>
#include <vector>

#include "glyph/scorer/sha256.hpp"

namespace glyph::scorer {
namespace {

void append_uint(std::vector<std::uint8_t>& out, std::uint64_t value) {
    if (value <= 0x7F) {
        out.push_back(static_cast<std::uint8_t>(value));
    } else if (value <= 0xFF) {
        out.push_back(0xCC);
        out.push_back(static_cast<std::uint8_t>(value));
    } else if (value <= 0xFFFF) {
        out.push_back(0xCD);
        out.push_back(static_cast<std::uint8_t>(value >> 8));
        out.push_back(static_cast<std::uint8_t>(value));
    } else if (value <= 0xFFFFFFFFULL) {
        out.push_back(0xCE);
        for (int shift = 24; shift >= 0; shift -= 8) {
            out.push_back(static_cast<std::uint8_t>(value >> shift));
        }
    } else {
        out.push_back(0xCF);
        for (int shift = 56; shift >= 0; shift -= 8) {
            out.push_back(static_cast<std::uint8_t>(value >> shift));
        }
    }
}

void append_str(std::vector<std::uint8_t>& out, std::string_view value) {
    const std::size_t n = value.size();
    if (n <= 31) {
        out.push_back(static_cast<std::uint8_t>(0xA0 | n));
    } else if (n <= 0xFF) {
        out.push_back(0xD9);
        out.push_back(static_cast<std::uint8_t>(n));
    } else if (n <= 0xFFFF) {
        out.push_back(0xDA);
        out.push_back(static_cast<std::uint8_t>(n >> 8));
        out.push_back(static_cast<std::uint8_t>(n));
    } else {
        out.push_back(0xDB);
        out.push_back(static_cast<std::uint8_t>(n >> 24));
        out.push_back(static_cast<std::uint8_t>(n >> 16));
        out.push_back(static_cast<std::uint8_t>(n >> 8));
        out.push_back(static_cast<std::uint8_t>(n));
    }
    out.insert(out.end(), value.begin(), value.end());
}

void append_bin(std::vector<std::uint8_t>& out, std::span<const std::uint8_t> value) {
    const std::size_t n = value.size();
    if (n <= 0xFF) {
        out.push_back(0xC4);
        out.push_back(static_cast<std::uint8_t>(n));
    } else if (n <= 0xFFFF) {
        out.push_back(0xC5);
        out.push_back(static_cast<std::uint8_t>(n >> 8));
        out.push_back(static_cast<std::uint8_t>(n));
    } else {
        out.push_back(0xC6);
        out.push_back(static_cast<std::uint8_t>(n >> 24));
        out.push_back(static_cast<std::uint8_t>(n >> 16));
        out.push_back(static_cast<std::uint8_t>(n >> 8));
        out.push_back(static_cast<std::uint8_t>(n));
    }
    out.insert(out.end(), value.begin(), value.end());
}

struct Entry {
    std::vector<std::uint8_t> key;
    std::vector<std::uint8_t> value;
};

void add_str_entry(std::vector<Entry>& entries, std::string_view key,
                   std::string_view value) {
    Entry e;
    append_str(e.key, key);
    append_str(e.value, value);
    entries.push_back(std::move(e));
}

void add_uint_entry(std::vector<Entry>& entries, std::string_view key, std::uint64_t value) {
    Entry e;
    append_str(e.key, key);
    append_uint(e.value, value);
    entries.push_back(std::move(e));
}

void add_bin_entry(std::vector<Entry>& entries, std::string_view key,
                   std::span<const std::uint8_t> value) {
    Entry e;
    append_str(e.key, key);
    append_bin(e.value, value);
    entries.push_back(std::move(e));
}

}  // namespace

const char* task_error_message(TaskError error) noexcept {
    switch (error) {
        case TaskError::None: return "ok";
        case TaskError::TaskIdLength: return "task_id must be 1..128 bytes";
        case TaskError::MiningSeedLength: return "mining_seed must be 32 bytes";
        case TaskError::AnchorLength: return "anchor_tick_digest must be 32 bytes";
        case TaskError::ShiftLimit: return "shift_limit must be 0..168";
        case TaskError::MaxMutations:
            return "max_mutations must be 0..255 (provider nonceRules.kMax)";
        case TaskError::TargetsLength:
            return "targets must be exactly windowWidth + shift_limit bytes";
        case TaskError::TargetsTritRange: return "targets contains a byte above 2";
    }
    return "invalid task";
}

TaskError validate_task(const TaskDescriptor& task) noexcept {
    if (task.task_id.empty() || task.task_id.size() > kMaxTaskIdBytes) {
        return TaskError::TaskIdLength;
    }
    if (task.shift_limit > kShiftCap) return TaskError::ShiftLimit;
    if (task.max_mutations > kProviderMaxMutations) return TaskError::MaxMutations;
    if (task.targets.size() != kWindowWidth + task.shift_limit) {
        return TaskError::TargetsLength;
    }
    for (std::uint8_t v : task.targets) {
        if (v > 2) return TaskError::TargetsTritRange;
    }
    return TaskError::None;
}

void canonical_task_encoding(const TaskDescriptor& task, std::vector<std::uint8_t>& out) {
    std::vector<Entry> entries;
    entries.reserve(7);
    add_uint_entry(entries, "epoch", task.epoch);
    add_uint_entry(entries, "max_mutations", task.max_mutations);
    add_uint_entry(entries, "shift_limit", task.shift_limit);
    add_str_entry(entries, "task_id", task.task_id);
    add_bin_entry(entries, "mining_seed", task.mining_seed);
    add_bin_entry(entries, "anchor_tick_digest", task.anchor_tick_digest);
    add_bin_entry(entries, "targets", task.targets);

    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
        const std::size_t common = std::min(a.key.size(), b.key.size());
        if (common != 0) {
            const int cmp = std::memcmp(a.key.data(), b.key.data(), common);
            if (cmp != 0) return cmp < 0;
        }
        return a.key.size() < b.key.size();
    });

    out.clear();
    if (entries.size() <= 15) {
        out.push_back(static_cast<std::uint8_t>(0x80 | entries.size()));
    } else if (entries.size() <= 0xFFFF) {
        out.push_back(0xDE);
        out.push_back(static_cast<std::uint8_t>(entries.size() >> 8));
        out.push_back(static_cast<std::uint8_t>(entries.size()));
    } else {
        out.push_back(0xDF);
        for (int shift = 24; shift >= 0; shift -= 8) {
            out.push_back(static_cast<std::uint8_t>(entries.size() >> shift));
        }
    }
    for (const Entry& e : entries) {
        out.insert(out.end(), e.key.begin(), e.key.end());
        out.insert(out.end(), e.value.begin(), e.value.end());
    }
}

std::array<std::uint8_t, 32> compute_task_hash(const TaskDescriptor& task) {
    std::vector<std::uint8_t> encoded;
    canonical_task_encoding(task, encoded);
    return sha256(encoded);
}

bool constant_time_equal(const std::uint8_t* a, const std::uint8_t* b,
                         std::size_t size) noexcept {
    if (a == nullptr || b == nullptr) return false;
    std::uint8_t diff = 0;
    for (std::size_t i = 0; i < size; ++i) diff |= static_cast<std::uint8_t>(a[i] ^ b[i]);
    return diff == 0;
}

}  // namespace glyph::scorer
