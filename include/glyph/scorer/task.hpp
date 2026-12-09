#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "glyph/scorer/ann.hpp"
#include "glyph/scorer/constants.hpp"

namespace glyph::scorer {

// Canonical task descriptor. `targets` is the provider's first-frame target
// sequence plus the shift window: exactly kWindowWidth + shift_limit bytes. The
// live provider (epoch 243) supplies 8766 bytes for shift_limit 6, not the full
// 8928-byte sequence.
//
// `task_hash` binds the descriptor: SHA-256 of the deterministic MessagePack
// encoding (RFC 8949 canonical) of the task map with `task_hash` omitted. The
// canonical map has exactly these keys:
//   anchor_tick_digest, epoch, max_mutations, mining_seed, shift_limit,
//   targets, task_id
struct TaskDescriptor {
    std::string_view task_id;
    std::array<std::uint8_t, 32> mining_seed{};
    std::array<std::uint8_t, 32> anchor_tick_digest{};
    std::uint32_t epoch = 0;
    std::uint32_t shift_limit = 0;
    std::uint32_t max_mutations = kProviderMaxMutations;
    std::span<const std::uint8_t> targets;
};

enum class TaskError {
    None = 0,
    TaskIdLength,
    MiningSeedLength,
    AnchorLength,
    ShiftLimit,
    MaxMutations,
    TargetsLength,
    TargetsTritRange,
};

[[nodiscard]] const char* task_error_message(TaskError error) noexcept;

// Validates descriptor field ranges and target trits. Does not compute hashes.
[[nodiscard]] TaskError validate_task(const TaskDescriptor& task) noexcept;

// Writes the canonical MessagePack map (task_hash omitted) for the descriptor.
void canonical_task_encoding(const TaskDescriptor& task, std::vector<std::uint8_t>& out);

// SHA-256 of canonical_task_encoding(task).
[[nodiscard]] std::array<std::uint8_t, 32> compute_task_hash(const TaskDescriptor& task);

// Constant-time comparison for fixed-size digests.
[[nodiscard]] bool constant_time_equal(const std::uint8_t* a, const std::uint8_t* b,
                                       std::size_t size) noexcept;

}  // namespace glyph::scorer
