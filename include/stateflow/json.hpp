// SPDX-License-Identifier: Apache-2.0
// Minimal JSON value, parser and serializer (no external dependency).
#pragma once

#include <map>
#include <optional>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace stateflow::json {

class Value;
using Array = std::vector<Value>;
/// Objects preserve key order (insertion order) for stable, readable output.
using Object = std::vector<std::pair<std::string, Value>>;

class ParseError : public std::runtime_error {
public:
    ParseError(const std::string& msg, std::size_t offset)
        : std::runtime_error(msg + " at offset " + std::to_string(offset)), offset_(offset) {}
    [[nodiscard]] std::size_t offset() const { return offset_; }

private:
    std::size_t offset_;
};

class Value {
public:
    enum class Kind { Null, Bool, Int, Double, String, List, Map };

    Value() = default;
    Value(std::nullptr_t) {}
    Value(bool b) : v_(b) {}
    template <class T>
        requires(std::is_integral_v<T> && !std::is_same_v<T, bool>)
    Value(T i) : v_(static_cast<int64_t>(i)) {}
    Value(double d) : v_(d) {}
    Value(const char* s) : v_(std::string(s)) {}
    Value(std::string s) : v_(std::move(s)) {}
    Value(std::string_view s) : v_(std::string(s)) {}
    Value(Array a) : v_(std::make_shared<Array>(std::move(a))) {}
    Value(Object o) : v_(std::make_shared<Object>(std::move(o))) {}

    [[nodiscard]] Kind kind() const;
    [[nodiscard]] bool is_null() const { return kind() == Kind::Null; }
    [[nodiscard]] bool is_bool() const { return kind() == Kind::Bool; }
    [[nodiscard]] bool is_number() const { return kind() == Kind::Int || kind() == Kind::Double; }
    [[nodiscard]] bool is_string() const { return kind() == Kind::String; }
    [[nodiscard]] bool is_array() const { return kind() == Kind::List; }
    [[nodiscard]] bool is_object() const { return kind() == Kind::Map; }

    [[nodiscard]] bool as_bool() const;
    [[nodiscard]] int64_t as_int() const;
    [[nodiscard]] double as_double() const;
    [[nodiscard]] const std::string& as_string() const;
    [[nodiscard]] const Array& as_array() const;
    [[nodiscard]] Array& as_array();
    [[nodiscard]] const Object& as_object() const;
    [[nodiscard]] Object& as_object();

    /// Object member lookup; returns nullptr if absent or not an object.
    [[nodiscard]] const Value* find(std::string_view key) const;
    Value* find_mut(std::string_view key);
    /// Insert or replace an object member (converts null into an object).
    Value& set(std::string_view key, Value v);
    void push_back(Value v);

    [[nodiscard]] std::string get_string(std::string_view key, std::string def = {}) const;
    [[nodiscard]] int64_t get_int(std::string_view key, int64_t def = 0) const;
    [[nodiscard]] double get_double(std::string_view key, double def = 0.0) const;
    [[nodiscard]] bool get_bool(std::string_view key, bool def = false) const;

    /// Deep copy (objects/arrays are shared by default for cheap copies).
    [[nodiscard]] Value clone() const;

    [[nodiscard]] std::string dump(int indent = -1) const;

private:
    void dump_to(std::string& out, int indent, int depth) const;
    std::variant<std::monostate, bool, int64_t, double, std::string, std::shared_ptr<Array>,
                 std::shared_ptr<Object>>
        v_;
};

Value parse(std::string_view text);
Value parse_file(const std::string& path);
void write_file(const std::string& path, const Value& v, int indent = 2);
std::string escape(std::string_view s);

/// Set a value at a dotted path such as "scheduler.policy" or "memory_tiers.0.capacity_bytes".
/// The value text is parsed as JSON when possible, otherwise used as a string.
void set_path(Value& root, std::string_view dotted_path, std::string_view value_text);

}  // namespace stateflow::json
