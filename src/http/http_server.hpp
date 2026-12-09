#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "service.hpp"

namespace glyph::scorer::http {

struct HttpServerConfig {
    std::string listen = "0.0.0.0:4100";
    std::size_t workers = 4;
    std::size_t queue_depth = 8;
    std::size_t max_body_bytes = 8 * 1024 * 1024;
    std::string log_level = "info";
};

// Minimal HTTP/1.1 server: one request per connection, bounded admission
// queue, no keep-alive, no chunked bodies. The scorer is internal-only; this is
// deliberately small rather than a general-purpose framework.
class HttpServer {
  public:
    HttpServer(ScoreService& service, HttpServerConfig config);
    ~HttpServer();

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    [[nodiscard]] bool start(std::string& error);
    void stop();

    [[nodiscard]] const std::string& listen_address() const noexcept { return config_.listen; }

  private:
    void accept_loop();
    void worker_loop();
    void handle_connection(int fd);
    void log(const char* level, const std::string& message) const;

    ScoreService& service_;
    HttpServerConfig config_;
    int listen_fd_ = -1;
    std::atomic<bool> stopping_{false};
    std::atomic<std::uint64_t> inflight_{0};

    std::thread accept_thread_;
    std::vector<std::thread> workers_;
    std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::deque<int> queue_;
    mutable std::mutex log_mutex_;
};

}  // namespace glyph::scorer::http
