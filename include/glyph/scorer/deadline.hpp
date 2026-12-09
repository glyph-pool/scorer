#pragma once

#include <chrono>
#include <cstdint>

namespace glyph::scorer {

// Cooperative deadline for a walk. A completed walk never depends on the clock;
// only an aborted walk does. Checking is intentionally coarse: per mutation
// step and periodically inside a single advance, so a deadline cannot change a
// result that would otherwise complete.
class Deadline {
  public:
    [[nodiscard]] static Deadline none() noexcept { return Deadline{}; }
    [[nodiscard]] static Deadline after_ms(std::uint32_t ms) noexcept {
        Deadline d;
        d.enabled_ = true;
        d.at_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        return d;
    }
    [[nodiscard]] bool enabled() const noexcept { return enabled_; }
    [[nodiscard]] bool expired() const noexcept {
        return enabled_ && std::chrono::steady_clock::now() >= at_;
    }
    // Remaining budget in milliseconds, clamped to 0.
    [[nodiscard]] std::uint32_t remaining_ms() const noexcept {
        if (!enabled_) return 0xFFFFFFFFU;
        const auto now = std::chrono::steady_clock::now();
        if (now >= at_) return 0;
        return static_cast<std::uint32_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(at_ - now).count());
    }

  private:
    bool enabled_ = false;
    std::chrono::steady_clock::time_point at_{};
};

}  // namespace glyph::scorer
