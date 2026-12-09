#include "msgpack.hpp"

#include <cstring>

namespace glyph::scorer::msgpack {
namespace {

class Reader {
  public:
    Reader(std::span<const std::uint8_t> data, std::size_t max_depth)
        : data_(data), max_depth_(max_depth) {}

    bool read_value(Value& out, std::size_t depth) {
        if (depth > max_depth_) {
            set_error(error_, "too_deep", "MessagePack nesting limit exceeded", offset_);
            return false;
        }
        std::uint8_t tag = 0;
        if (!read_byte(tag)) return false;

        if (tag <= 0x7F) {
            out.type = Type::UInt;
            out.uint_value = tag;
            return true;
        }
        if (tag >= 0xE0) {
            out.type = Type::Int;
            out.int_value = static_cast<std::int8_t>(tag);
            return true;
        }
        if ((tag & 0xF0) == 0x80) return read_map(out, tag & 0x0F, depth);
        if ((tag & 0xF0) == 0x90) return read_array(out, tag & 0x0F, depth);
        if ((tag & 0xE0) == 0xA0) return read_str(out, tag & 0x1F);

        switch (tag) {
            case 0xC0:
                out.type = Type::Nil;
                return true;
            case 0xC2:
                out.type = Type::Bool;
                out.boolean = false;
                return true;
            case 0xC3:
                out.type = Type::Bool;
                out.boolean = true;
                return true;
            case 0xC4: {
                std::uint8_t n = 0;
                if (!read_byte(n)) return false;
                return read_bin(out, n);
            }
            case 0xC5: {
                std::uint16_t n = 0;
                if (!read_u16(n)) return false;
                return read_bin(out, n);
            }
            case 0xC6: {
                std::uint32_t n = 0;
                if (!read_u32(n)) return false;
                return read_bin(out, n);
            }
            case 0xCC: {
                std::uint8_t v = 0;
                if (!read_byte(v)) return false;
                out.type = Type::UInt;
                out.uint_value = v;
                return true;
            }
            case 0xCD: {
                std::uint16_t v = 0;
                if (!read_u16(v)) return false;
                out.type = Type::UInt;
                out.uint_value = v;
                return true;
            }
            case 0xCE: {
                std::uint32_t v = 0;
                if (!read_u32(v)) return false;
                out.type = Type::UInt;
                out.uint_value = v;
                return true;
            }
            case 0xCF: {
                std::uint64_t v = 0;
                if (!read_u64(v)) return false;
                out.type = Type::UInt;
                out.uint_value = v;
                return true;
            }
            case 0xD0: {
                std::uint8_t v = 0;
                if (!read_byte(v)) return false;
                out.type = Type::Int;
                out.int_value = static_cast<std::int8_t>(v);
                return true;
            }
            case 0xD1: {
                std::uint16_t v = 0;
                if (!read_u16(v)) return false;
                out.type = Type::Int;
                out.int_value = static_cast<std::int16_t>(v);
                return true;
            }
            case 0xD2: {
                std::uint32_t v = 0;
                if (!read_u32(v)) return false;
                out.type = Type::Int;
                out.int_value = static_cast<std::int32_t>(v);
                return true;
            }
            case 0xD3: {
                std::uint64_t v = 0;
                if (!read_u64(v)) return false;
                out.type = Type::Int;
                out.int_value = static_cast<std::int64_t>(v);
                return true;
            }
            case 0xD9: {
                std::uint8_t n = 0;
                if (!read_byte(n)) return false;
                return read_str(out, n);
            }
            case 0xDA: {
                std::uint16_t n = 0;
                if (!read_u16(n)) return false;
                return read_str(out, n);
            }
            case 0xDB: {
                std::uint32_t n = 0;
                if (!read_u32(n)) return false;
                return read_str(out, n);
            }
            case 0xDC: {
                std::uint16_t n = 0;
                if (!read_u16(n)) return false;
                return read_array(out, n, depth);
            }
            case 0xDD: {
                std::uint32_t n = 0;
                if (!read_u32(n)) return false;
                return read_array(out, n, depth);
            }
            case 0xDE: {
                std::uint16_t n = 0;
                if (!read_u16(n)) return false;
                return read_map(out, n, depth);
            }
            case 0xDF: {
                std::uint32_t n = 0;
                if (!read_u32(n)) return false;
                return read_map(out, n, depth);
            }
            default:
                set_error(error_, "unsupported_type",
                          "unsupported MessagePack tag", offset_ - 1);
                return false;
        }
    }

    [[nodiscard]] bool done() const noexcept { return offset_ == data_.size(); }
    [[nodiscard]] std::size_t offset() const noexcept { return offset_; }
    [[nodiscard]] const ParseError& error() const noexcept { return error_; }
    ParseError& error() noexcept { return error_; }

  private:
    bool read_byte(std::uint8_t& out) {
        if (offset_ >= data_.size()) {
            set_error(error_, "truncated", "truncated MessagePack value", offset_);
            return false;
        }
        out = data_[offset_++];
        return true;
    }
    bool read_u16(std::uint16_t& out) {
        std::uint8_t a = 0, b = 0;
        if (!read_byte(a) || !read_byte(b)) return false;
        out = static_cast<std::uint16_t>((static_cast<std::uint16_t>(a) << 8) | b);
        return true;
    }
    bool read_u32(std::uint32_t& out) {
        std::uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            std::uint8_t b = 0;
            if (!read_byte(b)) return false;
            v = (v << 8) | b;
        }
        out = v;
        return true;
    }
    bool read_u64(std::uint64_t& out) {
        std::uint64_t v = 0;
        for (int i = 0; i < 8; ++i) {
            std::uint8_t b = 0;
            if (!read_byte(b)) return false;
            v = (v << 8) | b;
        }
        out = v;
        return true;
    }
    bool read_str(Value& out, std::size_t n) {
        if (offset_ + n > data_.size()) {
            set_error(error_, "truncated", "truncated MessagePack string", offset_);
            return false;
        }
        out.type = Type::Str;
        out.str = std::string_view(
            reinterpret_cast<const char*>(data_.data() + offset_), n);
        offset_ += n;
        return true;
    }
    bool read_bin(Value& out, std::size_t n) {
        if (offset_ + n > data_.size()) {
            set_error(error_, "truncated", "truncated MessagePack bin", offset_);
            return false;
        }
        out.type = Type::Bin;
        out.bin = data_.subspan(offset_, n);
        offset_ += n;
        return true;
    }
    bool read_array(Value& out, std::size_t n, std::size_t depth) {
        out.type = Type::Array;
        if (n > 1'000'000) {
            set_error(error_, "too_large", "MessagePack array too large", offset_);
            return false;
        }
        out.array.resize(n);
        for (std::size_t i = 0; i < n; ++i) {
            if (!read_value(out.array[i], depth + 1)) return false;
        }
        return true;
    }
    bool read_map(Value& out, std::size_t n, std::size_t depth) {
        out.type = Type::Map;
        if (n > 1'000'000) {
            set_error(error_, "too_large", "MessagePack map too large", offset_);
            return false;
        }
        out.map.resize(n);
        for (std::size_t i = 0; i < n; ++i) {
            if (!read_value(out.map[i].first, depth + 1)) return false;
            if (!read_value(out.map[i].second, depth + 1)) return false;
        }
        return true;
    }

    std::span<const std::uint8_t> data_;
    std::size_t offset_ = 0;
    std::size_t max_depth_;
    ParseError error_;
};


}  // namespace

void set_error(ParseError& error, std::string code, std::string message,
               std::size_t offset) {
    error.code = std::move(code);
    error.message = std::move(message);
    error.offset = offset;
}

bool parse(std::span<const std::uint8_t> data, Value& out, ParseError& error,
           std::size_t max_depth) {
    Reader reader(data, max_depth);
    if (!reader.read_value(out, 0)) {
        error = reader.error();
        return false;
    }
    if (!reader.done()) {
        set_error(error, "trailing_bytes", "trailing bytes after MessagePack value",
                  reader.offset());
        return false;
    }
    error = ParseError{};
    return true;
}

const Value* find(const Value& map, std::string_view key, bool& duplicate) noexcept {
    duplicate = false;
    const Value* found = nullptr;
    if (map.type != Type::Map) return nullptr;
    for (const auto& entry : map.map) {
        if (entry.first.type == Type::Str && entry.first.str == key) {
            if (found != nullptr) {
                duplicate = true;
            } else {
                found = &entry.second;
            }
        }
    }
    return found;
}

void Writer::nil() { out_.push_back(0xC0); }

void Writer::boolean(bool value) { out_.push_back(value ? 0xC3 : 0xC2); }

void Writer::uint(std::uint64_t value) {
    if (value <= 0x7F) {
        out_.push_back(static_cast<std::uint8_t>(value));
    } else if (value <= 0xFF) {
        out_.push_back(0xCC);
        out_.push_back(static_cast<std::uint8_t>(value));
    } else if (value <= 0xFFFF) {
        out_.push_back(0xCD);
        out_.push_back(static_cast<std::uint8_t>(value >> 8));
        out_.push_back(static_cast<std::uint8_t>(value));
    } else if (value <= 0xFFFFFFFFULL) {
        out_.push_back(0xCE);
        for (int shift = 24; shift >= 0; shift -= 8) {
            out_.push_back(static_cast<std::uint8_t>(value >> shift));
        }
    } else {
        out_.push_back(0xCF);
        for (int shift = 56; shift >= 0; shift -= 8) {
            out_.push_back(static_cast<std::uint8_t>(value >> shift));
        }
    }
}

void Writer::str(std::string_view value) {
    const std::size_t n = value.size();
    if (n <= 31) {
        out_.push_back(static_cast<std::uint8_t>(0xA0 | n));
    } else if (n <= 0xFF) {
        out_.push_back(0xD9);
        out_.push_back(static_cast<std::uint8_t>(n));
    } else if (n <= 0xFFFF) {
        out_.push_back(0xDA);
        out_.push_back(static_cast<std::uint8_t>(n >> 8));
        out_.push_back(static_cast<std::uint8_t>(n));
    } else {
        out_.push_back(0xDB);
        for (int shift = 24; shift >= 0; shift -= 8) {
            out_.push_back(static_cast<std::uint8_t>(n >> shift));
        }
    }
    out_.insert(out_.end(), value.begin(), value.end());
}

void Writer::bin(std::span<const std::uint8_t> value) {
    const std::size_t n = value.size();
    if (n <= 0xFF) {
        out_.push_back(0xC4);
        out_.push_back(static_cast<std::uint8_t>(n));
    } else if (n <= 0xFFFF) {
        out_.push_back(0xC5);
        out_.push_back(static_cast<std::uint8_t>(n >> 8));
        out_.push_back(static_cast<std::uint8_t>(n));
    } else {
        out_.push_back(0xC6);
        for (int shift = 24; shift >= 0; shift -= 8) {
            out_.push_back(static_cast<std::uint8_t>(n >> shift));
        }
    }
    out_.insert(out_.end(), value.begin(), value.end());
}

void Writer::map_header(std::size_t count) {
    if (count <= 15) {
        out_.push_back(static_cast<std::uint8_t>(0x80 | count));
    } else if (count <= 0xFFFF) {
        out_.push_back(0xDE);
        out_.push_back(static_cast<std::uint8_t>(count >> 8));
        out_.push_back(static_cast<std::uint8_t>(count));
    } else {
        out_.push_back(0xDF);
        for (int shift = 24; shift >= 0; shift -= 8) {
            out_.push_back(static_cast<std::uint8_t>(count >> shift));
        }
    }
}

void Writer::array_header(std::size_t count) {
    if (count <= 15) {
        out_.push_back(static_cast<std::uint8_t>(0x90 | count));
    } else if (count <= 0xFFFF) {
        out_.push_back(0xDC);
        out_.push_back(static_cast<std::uint8_t>(count >> 8));
        out_.push_back(static_cast<std::uint8_t>(count));
    } else {
        out_.push_back(0xDD);
        for (int shift = 24; shift >= 0; shift -= 8) {
            out_.push_back(static_cast<std::uint8_t>(count >> shift));
        }
    }
}

}  // namespace glyph::scorer::msgpack
