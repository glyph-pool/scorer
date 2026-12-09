#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "glyph/scorer/version.hpp"
#include "http/http_server.hpp"
#include "http/msgpack.hpp"
#include "http/service.hpp"

namespace {

volatile sig_atomic_t g_signal = 0;

void signal_handler(int) { g_signal = 1; }

void install_signal_handlers() {
    struct sigaction action {};
    action.sa_handler = signal_handler;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);
    signal(SIGPIPE, SIG_IGN);
}

std::string getenv_or(const char* name, const std::string& fallback) {
    const char* value = std::getenv(name);
    return (value != nullptr && *value != '\0') ? std::string(value) : fallback;
}

bool parse_u64(const std::string& text, std::uint64_t& out) {
    if (text.empty()) return false;
    try {
        std::size_t consumed = 0;
        const unsigned long long value = std::stoull(text, &consumed);
        if (consumed != text.size()) return false;
        out = value;
        return true;
    } catch (...) {
        return false;
    }
}

std::vector<std::uint8_t> read_all(std::istream& in) {
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(in),
                                     std::istreambuf_iterator<char>());
}

bool read_input(const std::string& path, std::vector<std::uint8_t>& out,
                std::string& error) {
    if (path == "-") {
        out = read_all(std::cin);
        return true;
    }
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        error = "cannot open " + path;
        return false;
    }
    out = read_all(file);
    return true;
}

int write_stdout(const std::vector<std::uint8_t>& data) {
    if (!data.empty() &&
        std::fwrite(data.data(), 1, data.size(), stdout) != data.size()) {
        return 1;
    }
    return std::fflush(stdout) == 0 ? 0 : 1;
}

void usage() {
    std::printf(
        "glyph-scorer %s\n"
        "\n"
        "Usage: glyph-scorer <command> [options]\n"
        "\n"
        "Commands:\n"
        "  serve                 Run the HTTP/MessagePack scoring service\n"
        "  score                 Score one /v1/score MessagePack request from stdin\n"
        "  task-hash             Print the canonical task hash for a task map\n"
        "  healthcheck           Probe a running scorer (GET /healthz)\n"
        "  --version             Print the build identifier and exit\n"
        "  --help                Show this help\n"
        "\n"
        "serve options:\n"
        "  --listen <host:port>      default 0.0.0.0:4100\n"
        "  --workers <n>             scoring workers\n"
        "  --queue-depth <n>         bounded admission queue\n"
        "  --max-body-bytes <n>      default 8388608\n"
        "  --batch-max <n>           default 64\n"
        "  --deadline-ms <n>         server ceiling, default 30000\n"
        "  --log-level <level>       error, warn, info, debug\n"
        "\n"
        "Environment defaults: GLYPH_SCORER_LISTEN, GLYPH_SCORER_WORKERS,\n"
        "GLYPH_SCORER_QUEUE_DEPTH, GLYPH_SCORER_MAX_BODY_BYTES,\n"
        "GLYPH_SCORER_BATCH_MAX, GLYPH_SCORER_DEADLINE_MS,\n"
        "GLYPH_SCORER_LOG_LEVEL.\n"
        "\n"
        "The scorer is an internal service. It has no authentication and no\n"
        "outbound network access; do not publish its port on a public interface.\n",
        GLYPH_SCORER_VERSION_STRING);
}

glyph::scorer::http::ServiceConfig default_service_config() {
    glyph::scorer::http::ServiceConfig config;
    const std::uint64_t cpus = std::thread::hardware_concurrency();
    config.workers = cpus > 1 ? static_cast<std::size_t>(cpus - 1) : 1;
    config.queue_depth = config.workers * 2;
    config.max_body_bytes = 8 * 1024 * 1024;
    config.batch_max = 64;
    config.deadline_ms = 30000;
    config.log_level = "info";

    std::uint64_t value = 0;
    if (parse_u64(getenv_or("GLYPH_SCORER_WORKERS", ""), value) && value > 0) {
        config.workers = static_cast<std::size_t>(value);
    }
    if (parse_u64(getenv_or("GLYPH_SCORER_QUEUE_DEPTH", ""), value) && value > 0) {
        config.queue_depth = static_cast<std::size_t>(value);
    }
    if (parse_u64(getenv_or("GLYPH_SCORER_MAX_BODY_BYTES", ""), value) && value > 0) {
        config.max_body_bytes = static_cast<std::size_t>(value);
    }
    if (parse_u64(getenv_or("GLYPH_SCORER_BATCH_MAX", ""), value) && value > 0) {
        config.batch_max = static_cast<std::size_t>(value);
    }
    if (parse_u64(getenv_or("GLYPH_SCORER_DEADLINE_MS", ""), value) && value > 0) {
        config.deadline_ms = static_cast<std::uint32_t>(value);
    }
    config.log_level = getenv_or("GLYPH_SCORER_LOG_LEVEL", config.log_level);
    return config;
}

int command_serve(int argc, char** argv) {
    auto config = default_service_config();
    glyph::scorer::http::HttpServerConfig server_config;
    server_config.listen = getenv_or("GLYPH_SCORER_LISTEN", "0.0.0.0:4100");

    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        auto next = [&](std::uint64_t& value) -> bool {
            if (i + 1 >= argc) return false;
            if (!parse_u64(argv[++i], value)) return false;
            return true;
        };
        std::uint64_t value = 0;
        if (arg == "--listen" && i + 1 < argc) {
            server_config.listen = argv[++i];
        } else if (arg == "--workers" && next(value) && value > 0) {
            config.workers = static_cast<std::size_t>(value);
        } else if (arg == "--queue-depth" && next(value) && value > 0) {
            config.queue_depth = static_cast<std::size_t>(value);
        } else if (arg == "--max-body-bytes" && next(value) && value > 0) {
            config.max_body_bytes = static_cast<std::size_t>(value);
        } else if (arg == "--batch-max" && next(value) && value >= 1 && value <= 64) {
            config.batch_max = static_cast<std::size_t>(value);
        } else if (arg == "--deadline-ms" && next(value) && value > 0) {
            config.deadline_ms = static_cast<std::uint32_t>(value);
        } else if (arg == "--log-level" && i + 1 < argc) {
            config.log_level = argv[++i];
        } else {
            std::fprintf(stderr, "glyph-scorer: unknown or invalid option: %s\n",
                         arg.c_str());
            return 2;
        }
    }

    server_config.workers = config.workers;
    server_config.queue_depth = config.queue_depth;
    server_config.max_body_bytes = config.max_body_bytes;
    server_config.log_level = config.log_level;

    install_signal_handlers();
    glyph::scorer::http::ScoreService service(config);
    glyph::scorer::http::HttpServer server(service, server_config);
    std::string error;
    if (!server.start(error)) {
        std::fprintf(stderr, "glyph-scorer: %s\n", error.c_str());
        return 1;
    }

    while (!g_signal) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    server.stop();
    return 0;
}

int command_score(int argc, char** argv) {
    std::string path = "-";
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--request" && i + 1 < argc) {
            path = argv[++i];
        } else {
            std::fprintf(stderr, "glyph-scorer: unknown option: %s\n", arg.c_str());
            return 2;
        }
    }
    std::vector<std::uint8_t> body;
    std::string error;
    if (!read_input(path, body, error)) {
        std::fprintf(stderr, "glyph-scorer: %s\n", error.c_str());
        return 2;
    }
    auto config = default_service_config();
    config.workers = 1;
    glyph::scorer::http::ScoreService service(config);
    const auto response = service.handle_request(
        "POST", "/v1/score", "application/x-msgpack", body);
    if (write_stdout(response.body) != 0) return 1;
    if (response.status >= 500) return 1;
    if (response.status >= 400) return 2;
    return 0;
}

int command_task_hash(int argc, char** argv) {
    std::string path = "-";
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--request" && i + 1 < argc) {
            path = argv[++i];
        } else {
            std::fprintf(stderr, "glyph-scorer: unknown option: %s\n", arg.c_str());
            return 2;
        }
    }
    std::vector<std::uint8_t> body;
    std::string error;
    if (!read_input(path, body, error)) {
        std::fprintf(stderr, "glyph-scorer: %s\n", error.c_str());
        return 2;
    }
    glyph::scorer::msgpack::Value root;
    glyph::scorer::msgpack::ParseError parse_error;
    if (!glyph::scorer::msgpack::parse(body, root, parse_error) ||
        root.type != glyph::scorer::msgpack::Type::Map) {
        std::fprintf(stderr, "glyph-scorer: invalid task map: %s\n",
                     parse_error.message.c_str());
        return 2;
    }
    bool duplicate = false;
    const auto* task =
        glyph::scorer::msgpack::find(root, "task", duplicate);
    const glyph::scorer::msgpack::Value* task_map = task;
    if (duplicate) {
        std::fprintf(stderr, "glyph-scorer: duplicate task key\n");
        return 2;
    }
    if (task_map == nullptr) task_map = &root;
    if (task_map->type != glyph::scorer::msgpack::Type::Map) {
        std::fprintf(stderr, "glyph-scorer: task must be a map\n");
        return 2;
    }
    glyph::scorer::TaskDescriptor descriptor;
    std::array<std::uint8_t, 32> hash{};
    std::string code;
    std::string message;
    if (!glyph::scorer::http::parse_task_map(*task_map, descriptor, hash, code,
                                             message)) {
        std::fprintf(stderr, "glyph-scorer: %s: %s\n", code.c_str(), message.c_str());
        return 2;
    }
    const auto computed = glyph::scorer::compute_task_hash(descriptor);
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(64);
    for (std::uint8_t byte : computed) {
        hex.push_back(kDigits[byte >> 4]);
        hex.push_back(kDigits[byte & 0x0F]);
    }
    std::printf("%s\n", hex.c_str());
    return 0;
}

int command_healthcheck(int argc, char** argv) {
    std::string url = "http://127.0.0.1:4100/healthz";
    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--url" && i + 1 < argc) {
            url = argv[++i];
        } else {
            std::fprintf(stderr, "glyph-scorer: unknown option: %s\n", arg.c_str());
            return 2;
        }
    }
    constexpr std::string_view scheme = "http://";
    if (url.rfind(scheme, 0) != 0) {
        std::fprintf(stderr, "glyph-scorer: only http:// healthcheck URLs are supported\n");
        return 2;
    }
    std::string rest = url.substr(scheme.size());
    std::string host;
    std::string port = "80";
    std::string path = "/";
    const std::size_t slash = rest.find('/');
    if (slash != std::string::npos) {
        path = rest.substr(slash);
        rest.resize(slash);
    }
    const std::size_t colon = rest.rfind(':');
    if (colon != std::string::npos) {
        host = rest.substr(0, colon);
        port = rest.substr(colon + 1);
    } else {
        host = rest;
    }
    if (host.empty()) {
        std::fprintf(stderr, "glyph-scorer: empty healthcheck host\n");
        return 2;
    }

    struct addrinfo hints {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* result = nullptr;
    const int gai = ::getaddrinfo(host.c_str(), port.c_str(), &hints, &result);
    if (gai != 0) {
        std::fprintf(stderr, "glyph-scorer: %s\n", gai_strerror(gai));
        return 1;
    }
    int fd = -1;
    for (struct addrinfo* it = result; it != nullptr; it = it->ai_next) {
        fd = ::socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (fd < 0) continue;
        if (::connect(fd, it->ai_addr, it->ai_addrlen) == 0) break;
        ::close(fd);
        fd = -1;
    }
    ::freeaddrinfo(result);
    if (fd < 0) {
        std::fprintf(stderr, "glyph-scorer: cannot connect to %s:%s\n", host.c_str(),
                     port.c_str());
        return 1;
    }

    const std::string request =
        "GET " + path + " HTTP/1.1\r\nHost: " + host +
        "\r\nConnection: close\r\n\r\n";
#if defined(MSG_NOSIGNAL)
    constexpr int kSendFlags = MSG_NOSIGNAL;
#else
    constexpr int kSendFlags = 0;
#endif
    if (::send(fd, request.data(), request.size(), kSendFlags) < 0) {
        ::close(fd);
        return 1;
    }
    char buffer[4096];
    const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
    ::close(fd);
    if (n <= 0) return 1;
    const std::string response(buffer, static_cast<std::size_t>(n));
    if (response.rfind("HTTP/1.", 0) != 0) return 1;
    const std::size_t space = response.find(' ');
    if (space == std::string::npos || space + 3 >= response.size()) return 1;
    const int status = std::atoi(response.c_str() + space + 1);
    return status == 200 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        usage();
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    const std::string command = argv[1];
    if (command == "--version" || command == "-v") {
        std::printf("glyph-scorer %s\n", GLYPH_SCORER_VERSION_STRING);
        return 0;
    }
    if (command == "--help" || command == "-h" || command == "help") {
        usage();
        return 0;
    }
    if (command == "serve") return command_serve(argc, argv);
    if (command == "score") return command_score(argc, argv);
    if (command == "task-hash") return command_task_hash(argc, argv);
    if (command == "healthcheck") return command_healthcheck(argc, argv);

    std::fprintf(stderr, "glyph-scorer: unknown command: %s\n", command.c_str());
    usage();
    return 2;
}
