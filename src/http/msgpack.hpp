#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace glyph::scorer::msgpack {

enum class Type {
    Nil,
    Bool,
    UInt,
    Int,
    Str,
    Bin,
    Array,
    Map,
};

struct Value {
    Type type = Type::Nil;
    bool boolean = false;
    std::uint64_t uint_value = 0;
    std::int64_t int_value = 0;
    std::string_view str{};
    std::span<const std::uint8_t> bin{};
    std::vector<Value> array;
    std::vector<std::pair<Value, Value>> map;

    [[nodiscard]] bool is_uint() const noexcept { return type == Type::UInt; }
    [[nodiscard]] bool is_str() const noexcept { return type == Type::Str; }
    [[nodiscard]] bool is_bin() const noexcept { return type == Type::Bin; }
    [[nodiscard]] bool is_map() const noexcept { return type == Type::Map; }
    [[nodiscard]] bool is_array() const noexcept { return type == Type::Array; }
};

struct ParseError {
    std::string code;
    std::string message;
    std::size_t offset = 0;

    [[nodiscard]] explicit operator bool() const noexcept { return !code.empty(); }
};

// Parses exactly one MessagePack value and requires the whole input to be
// consumed. Strings and bins are views into `data`; the caller keeps it alive.
[[nodiscard]] bool parse(std::span<const std::uint8_t> data, Value& out,
                         ParseError& error, std::size_t max_depth = 32);

// Returns the value for a string key, or nullptr. Sets duplicate=true if the
// key appears more than once (all occurrences are still reachable via map).
[[nodiscard]] const Value* find(const Value& map, std::string_view key,
                                bool& duplicate) noexcept;

void set_error(ParseError& error, std::string code, std::string message,
               std::size_t offset = 0);

class Writer {
  public:
    explicit Writer(std::vector<std::uint8_t>& out) : out_(out) {}

    void nil();
    void boolean(bool value);
    void uint(std::uint64_t value);
    void str(std::string_view value);
    void bin(std::span<const std::uint8_t> value);
    void map_header(std::size_t count);
    void array_header(std::size_t count);

  private:
    std::vector<std::uint8_t>& out_;
};

}  // namespace glyph::scorer::msgpack
