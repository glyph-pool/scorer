#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "glyph/scorer/ann.hpp"
#include "glyph/scorer/context.hpp"
#include "glyph/scorer/deadline.hpp"
#include "glyph/scorer/task.hpp"
#include "msgpack.hpp"

namespace glyph::scorer::http {

struct ServiceConfig {
    std::size_t workers = 4;
    std::size_t queue_depth = 8;
    std::size_t max_body_bytes = 8 * 1024 * 1024;
    std::size_t batch_max = 64;
    std::uint32_t deadline_ms = 30000;
    std::string log_level = "info";
};

struct HttpResponse {
    int status = 500;
    std::string content_type = "application/x-msgpack";
    std::vector<std::uint8_t> body;
    std::string retry_after;
};

struct ParsedScoreRequest {
    std::string request_id;
    TaskDescriptor task;
    std::array<std::uint8_t, 32> task_hash{};
    Ann parent;
    std::uint32_t parent_shift = 0;
    std::array<std::uint8_t, 32> public_key{};
    std::array<std::uint8_t, 32> nonce{};
    std::uint32_t deadline_ms = 0;  // 0 = use the server budget
};

// Parses one /v1/score body. Returns false with a stable code/message on any
// envelope or field-type failure. Unknown top-level and parent fields are
// ignored; unknown or duplicate task keys are rejected.
[[nodiscard]] bool parse_score_request(std::span<const std::uint8_t> body,
                                       ParsedScoreRequest& out, std::string& code,
                                       std::string& message);

// Parses the hash-sensitive task map only (used by the CLI task-hash mode).
[[nodiscard]] bool parse_task_map(const msgpack::Value& value, TaskDescriptor& out,
                                  std::array<std::uint8_t, 32>& task_hash,
                                  std::string& code, std::string& message);

class ScoreService {
  public:
    explicit ScoreService(ServiceConfig config);
    ~ScoreService();

    [[nodiscard]] HttpResponse handle_request(std::string_view method,
                                              std::string_view path,
                                              std::string_view content_type,
                                              std::span<const std::uint8_t> body);

    [[nodiscard]] HttpResponse healthz() const;
    [[nodiscard]] HttpResponse readyz() const;
    [[nodiscard]] HttpResponse metrics() const;

    void set_queue_depth(std::uint64_t depth) noexcept { queue_depth_.store(depth); }
    void set_inflight(std::uint64_t inflight) noexcept { inflight_.store(inflight); }

    [[nodiscard]] const ServiceConfig& config() const noexcept { return config_; }

  private:
    struct PoolCache;
    struct Metrics;

    [[nodiscard]] HttpResponse handle_score(std::span<const std::uint8_t> body);
    [[nodiscard]] HttpResponse handle_batch(std::span<const std::uint8_t> body);
    [[nodiscard]] HttpResponse handle_validate_nonce(std::span<const std::uint8_t> body);
    [[nodiscard]] HttpResponse handle_task_hash(std::span<const std::uint8_t> body);
    [[nodiscard]] HttpResponse handle_ann_shape(std::span<const std::uint8_t> body);
    [[nodiscard]] HttpResponse handle_probe(std::span<const std::uint8_t> body);
    [[nodiscard]] HttpResponse handle_cprobe(std::span<const std::uint8_t> body);
    [[nodiscard]] HttpResponse handle_probe_impl(std::span<const std::uint8_t> body,
                                                 bool readout_only);
    [[nodiscard]] HttpResponse handle_moves(std::span<const std::uint8_t> body);
    [[nodiscard]] HttpResponse handle_derive_root(std::span<const std::uint8_t> body);
    [[nodiscard]] HttpResponse handle_changes(std::span<const std::uint8_t> body);
    [[nodiscard]] HttpResponse handle_craft(std::span<const std::uint8_t> body);

    [[nodiscard]] std::shared_ptr<const Context> acquire_context(
        const std::array<std::uint8_t, 32>& seed, const Deadline& deadline, bool& busy);

    ServiceConfig config_;
    std::unique_ptr<PoolCache> pool_cache_;
    std::unique_ptr<Metrics> metrics_;
    std::atomic<std::uint64_t> queue_depth_{0};
    std::atomic<std::uint64_t> inflight_{0};
};

}  // namespace glyph::scorer::http
