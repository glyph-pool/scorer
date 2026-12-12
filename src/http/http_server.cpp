#include "http_server.hpp"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <chrono>
#include <cstring>
#include <sstream>
#include <span>
#include <string_view>

#include "glyph/scorer/version.hpp"

namespace glyph::scorer::http {
namespace {

constexpr std::size_t kMaxHeaderBytes = 64 * 1024;
constexpr int kIoTimeoutSeconds = 15;
#if defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

struct RequestHead {
    std::string method;
    std::string target;
    std::string version;
    std::string content_type;
    std::size_t content_length = 0;
    bool has_content_length = false;
    bool has_transfer_encoding = false;
};

std::string lower_ascii(std::string value) {
    for (char& c : value) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return value;
}

std::string trim(std::string value) {
    std::size_t begin = 0;
    while (begin < value.size() &&
           (value[begin] == ' ' || value[begin] == '\t' || value[begin] == '\r')) {
        ++begin;
    }
    std::size_t end = value.size();
    while (end > begin &&
           (value[end - 1] == ' ' || value[end - 1] == '\t' || value[end - 1] == '\r')) {
        --end;
    }
    return value.substr(begin, end - begin);
}

bool parse_request_head(const std::string& head, RequestHead& out) {
    const std::size_t first_line_end = head.find("\r\n");
    if (first_line_end == std::string::npos) return false;
    const std::string line = head.substr(0, first_line_end);
    const std::size_t sp1 = line.find(' ');
    if (sp1 == std::string::npos) return false;
    const std::size_t sp2 = line.find(' ', sp1 + 1);
    if (sp2 == std::string::npos) return false;
    out.method = line.substr(0, sp1);
    out.target = line.substr(sp1 + 1, sp2 - sp1 - 1);
    out.version = line.substr(sp2 + 1);
    const std::size_t query = out.target.find('?');
    if (query != std::string::npos) out.target.resize(query);
    if (out.version != "HTTP/1.1" && out.version != "HTTP/1.0") return false;

    std::size_t pos = first_line_end + 2;
    while (pos < head.size()) {
        const std::size_t end = head.find("\r\n", pos);
        if (end == std::string::npos) break;
        if (end == pos) break;
        const std::string header = head.substr(pos, end - pos);
        pos = end + 2;
        const std::size_t colon = header.find(':');
        if (colon == std::string::npos) return false;
        const std::string name = lower_ascii(trim(header.substr(0, colon)));
        const std::string value = trim(header.substr(colon + 1));
        if (name == "content-type") {
            out.content_type = value;
        } else if (name == "content-length") {
            try {
                std::size_t consumed = 0;
                const unsigned long long parsed = std::stoull(value, &consumed);
                if (consumed != value.size()) return false;
                if (parsed > 0xFFFFFFFFULL) return false;
                out.content_length = static_cast<std::size_t>(parsed);
                out.has_content_length = true;
            } catch (...) {
                return false;
            }
        } else if (name == "transfer-encoding") {
            out.has_transfer_encoding = true;
        }
    }
    return true;
}

bool send_all(int fd, const void* data, std::size_t size) {
    const auto* bytes = static_cast<const char*>(data);
    std::size_t sent = 0;
    while (sent < size) {
        const ssize_t n = ::send(fd, bytes + sent, size - sent, kSendFlags);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<std::size_t>(n);
    }
    return true;
}

void send_simple(int fd, int status, std::string_view content_type,
                 std::string_view body, std::string_view retry_after = {}) {
    const char* reason = "Internal Server Error";
    switch (status) {
        case 200: reason = "OK"; break;
        case 400: reason = "Bad Request"; break;
        case 404: reason = "Not Found"; break;
        case 413: reason = "Payload Too Large"; break;
        case 415: reason = "Unsupported Media Type"; break;
        case 500: reason = "Internal Server Error"; break;
        case 503: reason = "Service Unavailable"; break;
        case 504: reason = "Gateway Timeout"; break;
        default: break;
    }
    std::ostringstream head;
    head << "HTTP/1.1 " << status << ' ' << reason << "\r\n";
    head << "Content-Type: " << content_type << "\r\n";
    head << "Content-Length: " << body.size() << "\r\n";
    head << "X-Scorer-Version: " << GLYPH_SCORER_VERSION_STRING << "\r\n";
    if (!retry_after.empty()) head << "Retry-After: " << retry_after << "\r\n";
    head << "Connection: close\r\n\r\n";
    const std::string header = head.str();
    if (!send_all(fd, header.data(), header.size())) return;
    if (!body.empty()) send_all(fd, body.data(), body.size());
}

}  // namespace

HttpServer::HttpServer(ScoreService& service, HttpServerConfig config)
    : service_(service), config_(std::move(config)) {}

HttpServer::~HttpServer() { stop(); }

bool HttpServer::start(std::string& error) {
    std::string host = "0.0.0.0";
    std::string port = "4100";
    const std::string& listen = config_.listen;
    if (!listen.empty() && listen[0] == '[') {
        const std::size_t close = listen.find(']');
        if (close == std::string::npos || close + 1 >= listen.size() ||
            listen[close + 1] != ':') {
            error = "invalid listen address: " + listen;
            return false;
        }
        host = listen.substr(1, close - 1);
        port = listen.substr(close + 2);
    } else {
        const std::size_t colon = listen.rfind(':');
        if (colon == std::string::npos) {
            error = "invalid listen address: " + listen;
            return false;
        }
        host = listen.substr(0, colon);
        port = listen.substr(colon + 1);
        if (host.empty()) host = "0.0.0.0";
    }

    struct addrinfo hints {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    struct addrinfo* result = nullptr;
    const int gai = ::getaddrinfo(host.c_str(), port.c_str(), &hints, &result);
    if (gai != 0) {
        error = std::string("getaddrinfo failed: ") + gai_strerror(gai);
        return false;
    }

    for (struct addrinfo* it = result; it != nullptr; it = it->ai_next) {
        const int fd = ::socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (fd < 0) continue;
        int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (::bind(fd, it->ai_addr, it->ai_addrlen) == 0 &&
            ::listen(fd, 128) == 0) {
            listen_fd_ = fd;
            break;
        }
        ::close(fd);
    }
    ::freeaddrinfo(result);
    if (listen_fd_ < 0) {
        error = "failed to bind " + config_.listen + ": " + std::strerror(errno);
        return false;
    }

    accept_thread_ = std::thread(&HttpServer::accept_loop, this);
    workers_.reserve(config_.workers);
    for (std::size_t i = 0; i < config_.workers; ++i) {
        workers_.emplace_back(&HttpServer::worker_loop, this);
    }
    log("info", "listening on " + config_.listen);
    return true;
}

void HttpServer::stop() {
    if (stopping_.exchange(true)) return;
    if (listen_fd_ >= 0) {
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    queue_cv_.notify_all();
    if (accept_thread_.joinable()) accept_thread_.join();
    for (std::thread& worker : workers_) {
        if (worker.joinable()) worker.join();
    }
    workers_.clear();

    std::lock_guard<std::mutex> lock(queue_mutex_);
    for (int fd : queue_) {
        ::close(fd);
    }
    queue_.clear();
}

void HttpServer::accept_loop() {
    while (!stopping_.load()) {
        struct sockaddr_storage address {};
        socklen_t address_length = sizeof(address);
        const int fd = ::accept(listen_fd_, reinterpret_cast<struct sockaddr*>(&address),
                                &address_length);
        if (fd < 0) {
            if (stopping_.load()) break;
            if (errno == EINTR) continue;
            log("error", std::string("accept failed: ") + std::strerror(errno));
            continue;
        }

        struct timeval timeout {};
        timeout.tv_sec = kIoTimeoutSeconds;
        timeout.tv_usec = 0;
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
#if defined(SO_NOSIGPIPE)
        int no_sigpipe = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe));
#endif

        // Health probes must not sit behind a full scoring queue: the pool
        // gates share acceptance on readiness, so a busy worker batch would
        // otherwise make a healthy scorer look unavailable.
        {
            char peek[256];
            const ssize_t n = ::recv(fd, peek, sizeof(peek) - 1, MSG_PEEK);
            if (n > 0) {
                const std::string head(peek, static_cast<std::size_t>(n));
                const std::size_t line_end = head.find("\r\n");
                const std::string request_line = head.substr(0, line_end);
                const std::size_t sp1 = request_line.find(' ');
                const std::size_t sp2 = sp1 == std::string::npos ? std::string::npos
                                                                 : request_line.find(' ', sp1 + 1);
                std::string target = sp2 == std::string::npos ? std::string()
                    : request_line.substr(sp1 + 1, sp2 - sp1 - 1);
                const std::size_t query = target.find('?');
                if (query != std::string::npos) target.resize(query);
                if (target == "/readyz" || target == "/healthz") {
                    const HttpResponse response =
                        target == "/readyz" ? service_.readyz() : service_.healthz();
                    send_simple(fd, response.status, response.content_type,
                                std::string_view(reinterpret_cast<const char*>(response.body.data()),
                                                 response.body.size()));
                    ::close(fd);
                    continue;
                }
            }
        }
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            if (queue_.size() >= config_.queue_depth) {
                service_.set_queue_depth(queue_.size());
                send_simple(fd, 503, "application/json",
                            "{\"status\":\"error\",\"error\":{\"code\":\"queue_full\"}}",
                            "1");
                ::close(fd);
                continue;
            }
            queue_.push_back(fd);
            service_.set_queue_depth(queue_.size());
        }
        queue_cv_.notify_one();
    }
}

void HttpServer::worker_loop() {
    for (;;) {
        int fd = -1;
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            queue_cv_.wait(lock, [&] { return stopping_.load() || !queue_.empty(); });
            if (queue_.empty()) {
                if (stopping_.load()) return;
                continue;
            }
            fd = queue_.front();
            queue_.pop_front();
            service_.set_queue_depth(queue_.size());
        }
        const std::uint64_t now =
            inflight_.fetch_add(1, std::memory_order_relaxed) + 1;
        service_.set_inflight(now);
        handle_connection(fd);
        const std::uint64_t after =
            inflight_.fetch_sub(1, std::memory_order_relaxed) - 1;
        service_.set_inflight(after);
    }
}

void HttpServer::handle_connection(int fd) {
    std::string buffer;
    char chunk[4096];
    std::size_t header_end = std::string::npos;

    while (header_end == std::string::npos) {
        if (buffer.size() > kMaxHeaderBytes) {
            send_simple(fd, 400, "application/json",
                        "{\"status\":\"error\",\"error\":{\"code\":\"header_too_large\"}}");
            ::close(fd);
            return;
        }
        const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
        if (n <= 0) {
            ::close(fd);
            return;
        }
        buffer.append(chunk, static_cast<std::size_t>(n));
        header_end = buffer.find("\r\n\r\n");
    }

    const std::string head = buffer.substr(0, header_end + 2);
    std::string body = buffer.substr(header_end + 4);

    RequestHead request;
    if (!parse_request_head(head, request)) {
        send_simple(fd, 400, "application/json",
                    "{\"status\":\"error\",\"error\":{\"code\":\"malformed_request\"}}");
        ::close(fd);
        return;
    }

    if (request.method == "POST") {
        if (request.has_transfer_encoding || !request.has_content_length) {
            send_simple(fd, 400, "application/json",
                        "{\"status\":\"error\",\"error\":{\"code\":\"content_length_required\"}}");
            ::close(fd);
            return;
        }
        if (request.content_length > config_.max_body_bytes) {
            send_simple(fd, 413, "application/json",
                        "{\"status\":\"error\",\"error\":{\"code\":\"body_too_large\"}}");
            ::close(fd);
            return;
        }
        while (body.size() < request.content_length) {
            const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
            if (n <= 0) {
                ::close(fd);
                return;
            }
            body.append(chunk, static_cast<std::size_t>(n));
        }
        if (body.size() > request.content_length) body.resize(request.content_length);
    } else {
        body.clear();
    }

    const HttpResponse response = service_.handle_request(
        request.method, request.target, request.content_type,
        std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t*>(body.data()), body.size()));

    send_simple(fd, response.status, response.content_type,
                std::string_view(reinterpret_cast<const char*>(response.body.data()),
                                 response.body.size()),
                response.retry_after);
    ::close(fd);
}

void HttpServer::log(const char* level, const std::string& message) const {
    if (config_.log_level == "error" && std::string_view(level) != "error") return;
    if (config_.log_level == "warn" && std::string_view(level) == "debug") return;
    std::lock_guard<std::mutex> lock(log_mutex_);
    std::fprintf(stderr, "[glyph-scorer] %s: %s\n", level, message.c_str());
}

}  // namespace glyph::scorer::http
