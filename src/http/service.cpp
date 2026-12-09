#include "service.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <condition_variable>
#include <cstdarg>
#include <exception>
#include <mutex>
#include <sstream>
#include <unordered_set>

#include "glyph/scorer/backend.hpp"
#include "glyph/scorer/glyph_scorer.h"
#include "glyph/scorer/nonce.hpp"
#include "glyph/scorer/scorer.hpp"
#include "glyph/scorer/version.hpp"

namespace glyph::scorer::http {
namespace {

constexpr std::array<std::string_view, 8> kTaskKeys = {
    "task_id", "task_hash", "epoch", "mining_seed",
    "anchor_tick_digest", "shift_limit", "targets", "max_mutations"};

bool read_uint32(const msgpack::Value* value, std::uint32_t& out) noexcept {
    if (value == nullptr || value->type != msgpack::Type::UInt) return false;
    if (value->uint_value > 0xFFFFFFFFULL) return false;
    out = static_cast<std::uint32_t>(value->uint_value);
    return true;
}

bool read_bin32(const msgpack::Value* value, std::array<std::uint8_t, 32>& out) noexcept {
    if (value == nullptr || value->type != msgpack::Type::Bin ||
        value->bin.size() != 32) {
        return false;
    }
    std::memcpy(out.data(), value->bin.data(), out.size());
    return true;
}

const msgpack::Value* find_unique(const msgpack::Value& map, std::string_view key,
                                  bool& duplicate) noexcept {
    return msgpack::find(map, key, duplicate);
}

void set_error(std::string& code, std::string& message, const char* c, const char* m) {
    code = c;
    message = m;
}

void encode_status_error(std::vector<std::uint8_t>& out, std::string_view request_id,
                         std::string_view task_id, std::string_view status,
                         std::string_view code, std::string_view message) {
    msgpack::Writer writer(out);
    writer.map_header(5);
    writer.str("schema");
    writer.uint(kProtocolSchema);
    writer.str("request_id");
    writer.str(request_id);
    writer.str("task_id");
    writer.str(task_id);
    writer.str("status");
    writer.str(status);
    writer.str("error");
    writer.map_header(2);
    writer.str("code");
    writer.str(code);
    writer.str("message");
    writer.str(message);
}

void encode_scored(std::vector<std::uint8_t>& out, std::string_view request_id,
                   std::string_view task_id, const ScoreResult& result) {
    msgpack::Writer writer(out);
    writer.map_header(9);
    writer.str("schema");
    writer.uint(kProtocolSchema);
    writer.str("request_id");
    writer.str(request_id);
    writer.str("task_id");
    writer.str(task_id);
    writer.str("status");
    writer.str("scored");
    writer.str("score");
    writer.uint(result.score);
    writer.str("shift");
    writer.uint(result.shift);
    writer.str("ranking_key");
    writer.uint(result.ranking_key);
    writer.str("parent_error");
    writer.uint(result.parent_error);
    writer.str("parent_shift");
    writer.uint(result.parent_shift);
}

int http_status_for(ScoreStatus status) {
    switch (status) {
        case ScoreStatus::Scored:
        case ScoreStatus::InvalidNonce:
        case ScoreStatus::TaskHashMismatch:
        case ScoreStatus::InvalidTask:
        case ScoreStatus::InvalidAnn:
        case ScoreStatus::InvalidParentShift:
        case ScoreStatus::WalkTimeout:
            return 200;
        case ScoreStatus::DeadlineExceeded:
            return 504;
        case ScoreStatus::Internal:
            return 500;
    }
    return 500;
}

std::string_view status_for_parse_code(std::string_view code) {
    if (code == "invalid_nonce") return "invalid_nonce";
    if (code == "invalid_ann") return "invalid_ann";
    if (code == "invalid_parent_shift") return "invalid_parent_shift";
    if (code == "invalid_task") return "invalid_task";
    return "invalid_request";
}

std::string extract_request_id(const msgpack::Value& value) {
    if (value.type != msgpack::Type::Map) return {};
    bool duplicate = false;
    const msgpack::Value* id = find_unique(value, "request_id", duplicate);
    if (duplicate || id == nullptr || id->type != msgpack::Type::Str) return {};
    return std::string(id->str);
}

std::string extract_task_id(const msgpack::Value& value) {
    if (value.type != msgpack::Type::Map) return {};
    bool duplicate = false;
    const msgpack::Value* task = find_unique(value, "task", duplicate);
    if (duplicate || task == nullptr || task->type != msgpack::Type::Map) return {};
    const msgpack::Value* id = find_unique(*task, "task_id", duplicate);
    if (duplicate || id == nullptr || id->type != msgpack::Type::Str) return {};
    return std::string(id->str);
}


std::string json_escape(std::string_view value) {
    std::string out;
    for (char c : value) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out.push_back(c); break;
        }
    }
    return out;
}

void append_metrics_label(std::string& out, std::string_view name,
                          std::string_view value) {
    out += name;
    out += "=\"";
    out += json_escape(value);
    out += "\"";
}

}  // namespace

struct ScoreService::PoolCache {
    std::mutex mutex;
    std::condition_variable cv;
    std::shared_ptr<const Context> current;
    bool deriving = false;
    std::array<std::uint8_t, 32> deriving_seed{};
    std::atomic<std::uint64_t> derivations{0};
};

struct ScoreService::Metrics {
    std::mutex mutex;
    std::map<std::pair<std::string, std::string>, std::uint64_t> requests;
    std::map<std::string, std::pair<std::uint64_t, double>> durations;
    std::map<std::string, std::uint64_t> errors;
    std::atomic<std::uint64_t> batch_count{0};
    std::atomic<std::uint64_t> batch_items{0};
};

ScoreService::ScoreService(ServiceConfig config)
    : config_(std::move(config)),
      pool_cache_(std::make_unique<PoolCache>()),
      metrics_(std::make_unique<Metrics>()) {}

ScoreService::~ScoreService() = default;

std::shared_ptr<const Context> ScoreService::acquire_context(
    const std::array<std::uint8_t, 32>& seed, const Deadline& deadline, bool& busy) {
    busy = false;
    std::unique_lock<std::mutex> lock(pool_cache_->mutex);
    for (;;) {
        if (pool_cache_->current &&
            std::memcmp(pool_cache_->current->mining_seed().data(), seed.data(),
                        seed.size()) == 0) {
            return pool_cache_->current;
        }
        if (!pool_cache_->deriving) break;

        if (deadline.enabled()) {
            const std::uint32_t remaining = deadline.remaining_ms();
            if (remaining == 0) {
                busy = true;
                return nullptr;
            }
            pool_cache_->cv.wait_for(lock, std::chrono::milliseconds(
                                               std::min<std::uint32_t>(remaining, 100)));
            if (deadline.expired() && pool_cache_->deriving) {
                busy = true;
                return nullptr;
            }
        } else {
            pool_cache_->cv.wait(lock, [&] { return !pool_cache_->deriving; });
        }
    }

    pool_cache_->deriving = true;
    pool_cache_->deriving_seed = seed;
    lock.unlock();

    std::shared_ptr<const Context> next;
    try {
        next = Context::create(seed.data());
    } catch (...) {
        lock.lock();
        pool_cache_->deriving = false;
        pool_cache_->cv.notify_all();
        throw;
    }

    lock.lock();
    pool_cache_->current = next;
    pool_cache_->deriving = false;
    pool_cache_->derivations.fetch_add(1, std::memory_order_relaxed);
    pool_cache_->cv.notify_all();
    return next;
}

bool parse_task_map(const msgpack::Value& value, TaskDescriptor& out,
                    std::array<std::uint8_t, 32>& task_hash, std::string& code,
                    std::string& message) {
    if (value.type != msgpack::Type::Map) {
        set_error(code, message, "invalid_task", "task must be a map");
        return false;
    }

    bool seen[8] = {};
    for (const auto& entry : value.map) {
        if (entry.first.type != msgpack::Type::Str) {
            set_error(code, message, "invalid_task", "task keys must be strings");
            return false;
        }
        bool allowed = false;
        for (std::size_t i = 0; i < kTaskKeys.size(); ++i) {
            if (entry.first.str == kTaskKeys[i]) {
                if (seen[i]) {
                    set_error(code, message, "invalid_task", "duplicate task key");
                    return false;
                }
                seen[i] = true;
                allowed = true;
                break;
            }
        }
        if (!allowed) {
            set_error(code, message, "invalid_task", "unknown task key");
            return false;
        }
    }

    bool duplicate = false;
    const msgpack::Value* task_id = find_unique(value, "task_id", duplicate);
    if (duplicate || task_id == nullptr || task_id->type != msgpack::Type::Str) {
        set_error(code, message, "invalid_task", "task_id must be a string");
        return false;
    }
    const msgpack::Value* hash = find_unique(value, "task_hash", duplicate);
    if (duplicate || hash == nullptr || hash->type != msgpack::Type::Bin ||
        hash->bin.size() != 32) {
        set_error(code, message, "invalid_task", "task_hash must be bin(32)");
        return false;
    }
    std::memcpy(task_hash.data(), hash->bin.data(), task_hash.size());

    const msgpack::Value* epoch = find_unique(value, "epoch", duplicate);
    if (duplicate || !read_uint32(epoch, out.epoch)) {
        set_error(code, message, "invalid_task", "epoch must be uint32");
        return false;
    }
    const msgpack::Value* mining_seed = find_unique(value, "mining_seed", duplicate);
    if (duplicate || !read_bin32(mining_seed, out.mining_seed)) {
        set_error(code, message, "invalid_task", "mining_seed must be bin(32)");
        return false;
    }
    const msgpack::Value* anchor = find_unique(value, "anchor_tick_digest", duplicate);
    if (duplicate || !read_bin32(anchor, out.anchor_tick_digest)) {
        set_error(code, message, "invalid_task", "anchor_tick_digest must be bin(32)");
        return false;
    }
    const msgpack::Value* shift_limit = find_unique(value, "shift_limit", duplicate);
    if (duplicate || !read_uint32(shift_limit, out.shift_limit)) {
        set_error(code, message, "invalid_task", "shift_limit must be uint32");
        return false;
    }
    const msgpack::Value* max_mutations = find_unique(value, "max_mutations", duplicate);
    if (duplicate || !read_uint32(max_mutations, out.max_mutations)) {
        set_error(code, message, "invalid_task", "max_mutations must be uint32");
        return false;
    }
    const msgpack::Value* targets = find_unique(value, "targets", duplicate);
    if (duplicate || targets == nullptr || targets->type != msgpack::Type::Bin) {
        set_error(code, message, "invalid_task", "targets must be bin");
        return false;
    }
    out.task_id = task_id->str;
    out.targets = targets->bin;

    const TaskError task_error = validate_task(out);
    if (task_error != TaskError::None) {
        code = "invalid_task";
        message = task_error_message(task_error);
        return false;
    }
    return true;
}

bool parse_score_value(const msgpack::Value& root, ParsedScoreRequest& out,
                       std::string& code, std::string& message) {
    if (root.type != msgpack::Type::Map) {
        set_error(code, message, "invalid_request", "request must be a map");
        return false;
    }

    bool duplicate = false;
    const msgpack::Value* schema = find_unique(root, "schema", duplicate);
    std::uint32_t schema_value = 0;
    if (duplicate || !read_uint32(schema, schema_value) || schema_value != kProtocolSchema) {
        set_error(code, message, "invalid_request", "schema must be 1");
        return false;
    }

    const msgpack::Value* request_id = find_unique(root, "request_id", duplicate);
    if (duplicate || request_id == nullptr || request_id->type != msgpack::Type::Str ||
        request_id->str.empty() || request_id->str.size() > kMaxRequestIdBytes) {
        set_error(code, message, "invalid_request", "request_id must be 1..64 bytes");
        return false;
    }
    out.request_id = std::string(request_id->str);

    const msgpack::Value* algorithm = find_unique(root, "algorithm", duplicate);
    if (duplicate || algorithm == nullptr || algorithm->type != msgpack::Type::Str ||
        algorithm->str != "bpp9000") {
        set_error(code, message, "invalid_request", "algorithm must be bpp9000");
        return false;
    }

    const msgpack::Value* task = find_unique(root, "task", duplicate);
    if (duplicate || task == nullptr || task->type != msgpack::Type::Map) {
        set_error(code, message, "invalid_task", "task must be a map");
        return false;
    }
    if (!parse_task_map(*task, out.task, out.task_hash, code, message)) return false;

    const msgpack::Value* parent = find_unique(root, "parent", duplicate);
    if (duplicate || parent == nullptr || parent->type != msgpack::Type::Map) {
        set_error(code, message, "invalid_request", "parent must be a map");
        return false;
    }
    const msgpack::Value* ann = find_unique(*parent, "ann", duplicate);
    if (duplicate || ann == nullptr || ann->type != msgpack::Type::Bin) {
        set_error(code, message, "invalid_ann", "parent.ann must be bin");
        return false;
    }
    const AnnError ann_error = decode_ann(ann->bin, out.parent);
    if (ann_error != AnnError::None) {
        code = "invalid_ann";
        message = ann_error_message(ann_error);
        return false;
    }
    const msgpack::Value* shift = find_unique(*parent, "shift", duplicate);
    if (duplicate || !read_uint32(shift, out.parent_shift)) {
        set_error(code, message, "invalid_parent_shift", "parent.shift must be uint32");
        return false;
    }
    if (out.parent_shift > kShiftCap) {
        set_error(code, message, "invalid_parent_shift", "parent shift must be 0..168");
        return false;
    }

    const msgpack::Value* public_key = find_unique(root, "public_key", duplicate);
    if (duplicate || !read_bin32(public_key, out.public_key)) {
        set_error(code, message, "invalid_request", "public_key must be bin(32)");
        return false;
    }
    const msgpack::Value* nonce = find_unique(root, "nonce", duplicate);
    if (duplicate || nonce == nullptr || nonce->type != msgpack::Type::Bin ||
        nonce->bin.size() != 32) {
        set_error(code, message, "invalid_request", "nonce must be bin(32)");
        return false;
    }
    std::memcpy(out.nonce.data(), nonce->bin.data(), out.nonce.size());

    const msgpack::Value* deadline = find_unique(root, "deadline_ms", duplicate);
    if (duplicate) {
        set_error(code, message, "invalid_request", "duplicate deadline_ms");
        return false;
    }
    if (deadline != nullptr && deadline->type != msgpack::Type::Nil) {
        std::uint32_t ms = 0;
        if (!read_uint32(deadline, ms) || ms == 0 || ms > 30000) {
            set_error(code, message, "invalid_request", "deadline_ms must be 1..30000");
            return false;
        }
        out.deadline_ms = ms;
    }

    return true;
}

bool parse_score_request(std::span<const std::uint8_t> body,
                         ParsedScoreRequest& out, std::string& code,
                         std::string& message) {
    msgpack::Value root;
    msgpack::ParseError parse_error;
    if (!msgpack::parse(body, root, parse_error)) {
        code = "invalid_request";
        message = parse_error.message;
        return false;
    }
    return parse_score_value(root, out, code, message);
}

HttpResponse ScoreService::handle_request(std::string_view method, std::string_view path,
                                          std::string_view content_type,
                                          std::span<const std::uint8_t> body) {
    const auto started = std::chrono::steady_clock::now();
    HttpResponse response;

    if (method == "GET" && path == "/healthz") {
        response = healthz();
    } else if (method == "GET" && path == "/readyz") {
        response = readyz();
    } else if (method == "GET" && path == "/metrics") {
        response = metrics();
    } else if (method == "POST" && path == "/v1/score") {
        if (content_type.find("application/x-msgpack") == std::string_view::npos) {
            response.status = 415;
            response.content_type = "application/json";
            const std::string text = "{\"status\":\"error\",\"error\":{\"code\":\"unsupported_media_type\"}}";
            response.body.assign(text.begin(), text.end());
            return response;
        }
        response = handle_score(body);
    } else if (method == "POST" && path == "/v1/score-batch") {
        if (content_type.find("application/x-msgpack") == std::string_view::npos) {
            response.status = 415;
            response.content_type = "application/json";
            const std::string text = "{\"status\":\"error\",\"error\":{\"code\":\"unsupported_media_type\"}}";
            response.body.assign(text.begin(), text.end());
            return response;
        }
        response = handle_batch(body);
    } else if (method == "POST" && path == "/v1/validate-nonce") {
        if (content_type.find("application/x-msgpack") == std::string_view::npos) {
            response.status = 415;
            response.content_type = "application/json";
            const std::string text = "{\"status\":\"error\",\"error\":{\"code\":\"unsupported_media_type\"}}";
            response.body.assign(text.begin(), text.end());
            return response;
        }
        response = handle_validate_nonce(body);
    } else {
        response.status = 404;
        response.content_type = "application/json";
        const std::string text = "{\"status\":\"error\",\"error\":{\"code\":\"not_found\"}}";
        response.body.assign(text.begin(), text.end());
    }

    const auto finished = std::chrono::steady_clock::now();
    const double seconds =
        std::chrono::duration_cast<std::chrono::duration<double>>(finished - started).count();
    std::string endpoint(path);
    std::string status = (response.status == 200) ? "ok" : std::to_string(response.status);
    {
        std::lock_guard<std::mutex> lock(metrics_->mutex);
        metrics_->requests[{endpoint, status}] += 1;
        auto& duration = metrics_->durations[endpoint];
        duration.first += 1;
        duration.second += seconds;
    }
    return response;
}

HttpResponse ScoreService::handle_score(std::span<const std::uint8_t> body) {
    HttpResponse response;
    response.content_type = "application/x-msgpack";

    ParsedScoreRequest request;
    std::string code;
    std::string message;
    if (!parse_score_request(body, request, code, message)) {
        const std::string_view status = status_for_parse_code(code);
        encode_status_error(response.body, {}, {}, status, code, message);
        response.status = (status == "invalid_request")
                              ? 400
                              : http_status_for(ScoreStatus::InvalidTask);
        if (response.status == 400) {
            std::lock_guard<std::mutex> lock(metrics_->mutex);
            metrics_->errors[code] += 1;
        }
        return response;
    }

    const auto actual_hash = compute_task_hash(request.task);
    if (!constant_time_equal(actual_hash.data(), request.task_hash.data(),
                             actual_hash.size())) {
        encode_status_error(response.body, request.request_id, request.task.task_id,
                            "task_hash_mismatch", "task_hash_mismatch",
                            "task_hash does not match the canonical descriptor encoding");
        response.status = 200;
        return response;
    }

    std::uint32_t budget = config_.deadline_ms;
    if (request.deadline_ms != 0 && request.deadline_ms < budget) {
        budget = request.deadline_ms;
    }
    if (budget > 30000) budget = 30000;
    const Deadline deadline = Deadline::after_ms(budget);

    bool busy = false;
    const auto context = acquire_context(request.task.mining_seed, deadline, busy);
    if (!context) {
        response.status = busy ? 503 : 500;
        response.retry_after = "1";
        encode_status_error(response.body, request.request_id, request.task.task_id,
                            "not_ready", "not_ready",
                            busy ? "random pool derivation is in progress"
                                 : "random pool unavailable");
        return response;
    }

    ScoreRequest score_request;
    score_request.task = request.task;
    score_request.parent = request.parent;
    score_request.public_key = request.public_key;
    score_request.nonce = request.nonce;
    score_request.anchor_tick_digest = request.task.anchor_tick_digest;
    score_request.expected_task_hash = request.task_hash;
    score_request.parent_shift = request.parent_shift;
    score_request.deadline = deadline;

    const ScoreResult result = score_ant(*context, score_request);
    if (result.status == ScoreStatus::Scored) {
        encode_scored(response.body, request.request_id, request.task.task_id, result);
        response.status = 200;
    } else {
        encode_status_error(response.body, request.request_id, request.task.task_id,
                            score_status_name(result.status),
                            score_status_name(result.status), result.message);
        response.status = http_status_for(result.status);
        std::lock_guard<std::mutex> lock(metrics_->mutex);
        metrics_->errors[score_status_name(result.status)] += 1;
    }
    return response;
}

HttpResponse ScoreService::handle_batch(std::span<const std::uint8_t> body) {
    HttpResponse response;
    response.content_type = "application/x-msgpack";

    msgpack::Value root;
    msgpack::ParseError parse_error;
    if (!msgpack::parse(body, root, parse_error) || root.type != msgpack::Type::Map) {
        response.status = 400;
        encode_status_error(response.body, {}, {}, "invalid_request", "invalid_request",
                            "batch envelope must be a MessagePack map");
        return response;
    }

    bool duplicate = false;
    const msgpack::Value* schema = find_unique(root, "schema", duplicate);
    std::uint32_t schema_value = 0;
    if (duplicate || !read_uint32(schema, schema_value) || schema_value != kProtocolSchema) {
        response.status = 400;
        encode_status_error(response.body, {}, {}, "invalid_request", "invalid_request",
                            "schema must be 1");
        return response;
    }
    const msgpack::Value* requests = find_unique(root, "requests", duplicate);
    if (duplicate || requests == nullptr || requests->type != msgpack::Type::Array ||
        requests->array.empty() || requests->array.size() > config_.batch_max) {
        response.status = 400;
        encode_status_error(response.body, {}, {}, "invalid_request", "invalid_request",
                            "requests must be an array of 1..batch_max items");
        return response;
    }

    struct Item {
        bool parsed = false;
        ParsedScoreRequest request;
        std::string request_id;
        std::string task_id;
        std::string code;
        std::string message;
    };
    std::vector<Item> items;
    items.reserve(requests->array.size());
    std::unordered_set<std::string> ids;

    for (const msgpack::Value& value : requests->array) {
        Item item;
        item.request_id = extract_request_id(value);
        item.task_id = extract_task_id(value);
        if (value.type != msgpack::Type::Map) {
            item.code = "invalid_request";
            item.message = "batch item must be a map";
            items.push_back(std::move(item));
            continue;
        }
        if (parse_score_value(value, item.request, item.code, item.message)) {
            item.parsed = true;
            item.request_id = item.request.request_id;
            item.task_id = std::string(item.request.task.task_id);
            if (!ids.insert(item.request_id).second) {
                response.status = 400;
                encode_status_error(response.body, {}, {}, "invalid_request",
                                    "invalid_request",
                                    "duplicate request_id within batch");
                return response;
            }
        }
        items.push_back(std::move(item));
    }

    std::uint32_t budget = config_.deadline_ms;
    if (budget > 30000) budget = 30000;
    const Deadline batch_deadline = Deadline::after_ms(budget);

    std::vector<std::shared_ptr<const Context>> contexts(items.size());
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (!items[i].parsed) continue;
        const auto actual_hash = compute_task_hash(items[i].request.task);
        if (!constant_time_equal(actual_hash.data(),
                                 items[i].request.task_hash.data(),
                                 actual_hash.size())) {
            continue;  // handled during scoring
        }
        bool busy = false;
        contexts[i] = acquire_context(items[i].request.task.mining_seed,
                                      batch_deadline, busy);
        if (!contexts[i]) {
            response.status = busy ? 503 : 500;
            response.retry_after = "1";
            encode_status_error(response.body, {}, {}, "not_ready", "not_ready",
                                busy ? "random pool derivation is in progress"
                                     : "random pool unavailable");
            return response;
        }
    }

    std::vector<std::vector<std::uint8_t>> results;
    results.reserve(items.size());
    for (std::size_t i = 0; i < items.size(); ++i) {
        Item& item = items[i];
        std::vector<std::uint8_t> result;
        if (!item.parsed) {
            encode_status_error(result, item.request_id, item.task_id,
                                status_for_parse_code(item.code), item.code, item.message);
            results.push_back(std::move(result));
            continue;
        }

        const auto actual_hash = compute_task_hash(item.request.task);
        if (!constant_time_equal(actual_hash.data(), item.request.task_hash.data(),
                                 actual_hash.size())) {
            encode_status_error(result, item.request_id, item.task_id,
                                "task_hash_mismatch", "task_hash_mismatch",
                                "task_hash does not match the canonical descriptor encoding");
            results.push_back(std::move(result));
            continue;
        }

        ScoreRequest score_request;
        score_request.task = item.request.task;
        score_request.parent = item.request.parent;
        score_request.public_key = item.request.public_key;
        score_request.nonce = item.request.nonce;
        score_request.anchor_tick_digest = item.request.task.anchor_tick_digest;
        score_request.expected_task_hash = item.request.task_hash;
        score_request.parent_shift = item.request.parent_shift;
        std::uint32_t item_budget = batch_deadline.remaining_ms();
        if (item.request.deadline_ms != 0 &&
            item.request.deadline_ms < item_budget) {
            item_budget = item.request.deadline_ms;
        }
        score_request.deadline = Deadline::after_ms(item_budget);

        const ScoreResult score_result = score_ant(*contexts[i], score_request);
        if (score_result.status == ScoreStatus::Scored) {
            encode_scored(result, item.request_id, item.task_id, score_result);
        } else {
            encode_status_error(result, item.request_id, item.task_id,
                                score_status_name(score_result.status),
                                score_status_name(score_result.status),
                                score_result.message);
        }
        results.push_back(std::move(result));
    }

    msgpack::Writer writer(response.body);
    writer.map_header(2);
    writer.str("schema");
    writer.uint(kProtocolSchema);
    writer.str("results");
    writer.array_header(results.size());
    for (const auto& result : results) {
        response.body.insert(response.body.end(), result.begin(), result.end());
    }
    response.status = 200;

    metrics_->batch_count.fetch_add(1, std::memory_order_relaxed);
    metrics_->batch_items.fetch_add(items.size(), std::memory_order_relaxed);
    return response;
}

HttpResponse ScoreService::handle_validate_nonce(std::span<const std::uint8_t> body) {
    HttpResponse response;
    response.content_type = "application/x-msgpack";

    msgpack::Value root;
    msgpack::ParseError parse_error;
    if (!msgpack::parse(body, root, parse_error) || root.type != msgpack::Type::Map) {
        response.status = 400;
        encode_status_error(response.body, {}, {}, "invalid_request", "invalid_request",
                            "request must be a MessagePack map");
        return response;
    }

    bool duplicate = false;
    const msgpack::Value* schema = find_unique(root, "schema", duplicate);
    std::uint32_t schema_value = 0;
    if (duplicate || !read_uint32(schema, schema_value) || schema_value != kProtocolSchema) {
        response.status = 400;
        encode_status_error(response.body, {}, {}, "invalid_request", "invalid_request",
                            "schema must be 1");
        return response;
    }
    const msgpack::Value* request_id = find_unique(root, "request_id", duplicate);
    if (duplicate || request_id == nullptr || request_id->type != msgpack::Type::Str ||
        request_id->str.empty() || request_id->str.size() > kMaxRequestIdBytes) {
        response.status = 400;
        encode_status_error(response.body, {}, {}, "invalid_request", "invalid_request",
                            "request_id must be 1..64 bytes");
        return response;
    }
    const msgpack::Value* nonce = find_unique(root, "nonce", duplicate);
    if (duplicate || nonce == nullptr || nonce->type != msgpack::Type::Bin ||
        nonce->bin.size() != 32) {
        response.status = 400;
        encode_status_error(response.body, std::string(request_id->str), {},
                            "invalid_request", "invalid_request",
                            "nonce must be bin(32)");
        return response;
    }
    const msgpack::Value* mode = find_unique(root, "mode", duplicate);
    if (duplicate || mode == nullptr || mode->type != msgpack::Type::Str) {
        response.status = 400;
        encode_status_error(response.body, std::string(request_id->str), {},
                            "invalid_request", "invalid_request",
                            "mode must be standalone or ant");
        return response;
    }
    const bool ant = mode->str == "ant";
    if (!ant && mode->str != "standalone") {
        response.status = 400;
        encode_status_error(response.body, std::string(request_id->str), {},
                            "invalid_request", "invalid_request",
                            "mode must be standalone or ant");
        return response;
    }
    std::uint32_t max_mutations = kProviderMaxMutations;
    const msgpack::Value* max = find_unique(root, "max_mutations", duplicate);
    if (duplicate) {
        response.status = 400;
        encode_status_error(response.body, std::string(request_id->str), {},
                            "invalid_request", "invalid_request",
                            "duplicate max_mutations");
        return response;
    }
    if (max != nullptr && !read_uint32(max, max_mutations)) {
        response.status = 400;
        encode_status_error(response.body, std::string(request_id->str), {},
                            "invalid_request", "invalid_request",
                            "max_mutations must be uint32");
        return response;
    }
    if (max_mutations > kProviderMaxMutations) {
        response.status = 400;
        encode_status_error(response.body, std::string(request_id->str), {},
                            "invalid_request", "invalid_request",
                            "max_mutations must be 0..255");
        return response;
    }

    NonceInfo info{};
    const NonceError nonce_error =
        validate_nonce(nonce->bin.data(), nonce->bin.size(),
                       ant ? NonceMode::Ant : NonceMode::Standalone, max_mutations, &info);
    const bool valid = nonce_error == NonceError::None;

    msgpack::Writer writer(response.body);
    writer.map_header(valid ? (ant ? 6 : 5) : 5);
    writer.str("schema");
    writer.uint(kProtocolSchema);
    writer.str("request_id");
    writer.str(request_id->str);
    writer.str("valid");
    writer.boolean(valid);
    writer.str("algorithm");
    writer.str("bpp9000");
    if (valid) {
        writer.str("changes_per_step");
        writer.uint(info.changes_per_step);
        if (ant) {
            writer.str("mutation_budget");
            writer.uint(info.mutation_budget);
        }
    } else {
        writer.str("reason");
        writer.str(nonce_error_message(nonce_error));
    }
    response.status = 200;
    return response;
}

HttpResponse ScoreService::healthz() const {
    HttpResponse response;
    response.status = 200;
    response.content_type = "application/json";
    const std::string json =
        std::string("{\"status\":\"ok\",\"scorer_version\":\"") +
        GLYPH_SCORER_VERSION_STRING + "\",\"backend\":\"" +
        glyph::scorer::backend_name(glyph::scorer::active_backend()) + "\"}";
    response.body.assign(json.begin(), json.end());
    return response;
}

HttpResponse ScoreService::readyz() const {
    HttpResponse response;
    response.content_type = "application/json";
    bool deriving = false;
    {
        std::lock_guard<std::mutex> lock(pool_cache_->mutex);
        deriving = pool_cache_->deriving;
    }
    if (deriving) {
        response.status = 503;
        const std::string json = "{\"status\":\"not_ready\",\"reason\":\"pool_derivation\"}";
        response.body.assign(json.begin(), json.end());
        return response;
    }
    response.status = 200;
    const std::string json =
        std::string("{\"status\":\"ready\",\"scorer_version\":\"") +
        GLYPH_SCORER_VERSION_STRING + "\",\"backend\":\"" +
        glyph::scorer::backend_name(glyph::scorer::active_backend()) +
        "\",\"algorithms\":[\"bpp9000\"],\"workers\":" +
        std::to_string(config_.workers) + "}";
    response.body.assign(json.begin(), json.end());
    return response;
}

HttpResponse ScoreService::metrics() const {
    HttpResponse response;
    response.status = 200;
    response.content_type = "text/plain; version=0.0.4";
    std::string text;
    text += "# HELP scorer_requests_total Requests by endpoint and result status.\n";
    text += "# TYPE scorer_requests_total counter\n";
    {
        std::lock_guard<std::mutex> lock(metrics_->mutex);
        for (const auto& [key, count] : metrics_->requests) {
            text += "scorer_requests_total{";
            append_metrics_label(text, "endpoint", key.first);
            text += ",";
            append_metrics_label(text, "status", key.second);
            text += "} " + std::to_string(count) + "\n";
        }
        text += "# HELP scorer_request_duration_seconds Request duration.\n";
        text += "# TYPE scorer_request_duration_seconds summary\n";
        for (const auto& [endpoint, data] : metrics_->durations) {
            text += "scorer_request_duration_seconds_count{";
            append_metrics_label(text, "endpoint", endpoint);
            text += "} " + std::to_string(data.first) + "\n";
            text += "scorer_request_duration_seconds_sum{";
            append_metrics_label(text, "endpoint", endpoint);
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.6f", data.second);
            text += "} ";
            text += buf;
            text += "\n";
        }
        text += "# HELP scorer_errors_total Validation and engine errors.\n";
        text += "# TYPE scorer_errors_total counter\n";
        for (const auto& [code, count] : metrics_->errors) {
            text += "scorer_errors_total{";
            append_metrics_label(text, "code", code);
            text += "} " + std::to_string(count) + "\n";
        }
    }
    text += "# HELP scorer_batch_size Items in accepted batches.\n";
    text += "# TYPE scorer_batch_size summary\n";
    text += "scorer_batch_size_count " +
            std::to_string(metrics_->batch_count.load(std::memory_order_relaxed)) + "\n";
    text += "scorer_batch_size_sum " +
            std::to_string(metrics_->batch_items.load(std::memory_order_relaxed)) + "\n";
    text += "# TYPE scorer_queue_depth gauge\n";
    text += "scorer_queue_depth " +
            std::to_string(queue_depth_.load(std::memory_order_relaxed)) + "\n";
    text += "# TYPE scorer_inflight_requests gauge\n";
    text += "scorer_inflight_requests " +
            std::to_string(inflight_.load(std::memory_order_relaxed)) + "\n";
    text += "# TYPE scorer_random_pool_derivations_total counter\n";
    text += "scorer_random_pool_derivations_total " +
            std::to_string(pool_cache_->derivations.load(std::memory_order_relaxed)) + "\n";
    text += "# TYPE scorer_build_info gauge\n";
    text += "scorer_build_info{";
    append_metrics_label(text, "version", GLYPH_SCORER_VERSION_STRING);
    text += ",";
    append_metrics_label(text, "algorithm", "bpp9000");
    text += ",";
    append_metrics_label(text, "backend",
                         glyph::scorer::backend_name(glyph::scorer::active_backend()));
    text += "} 1\n";
    response.body.assign(text.begin(), text.end());
    return response;
}

}  // namespace glyph::scorer::http
