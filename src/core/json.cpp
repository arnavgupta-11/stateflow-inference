// SPDX-License-Identifier: Apache-2.0
#include "stateflow/json.hpp"

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <ios>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace stateflow::json {

Value::Kind Value::kind() const {
    switch (v_.index()) {
        case 0: return Kind::Null;
        case 1: return Kind::Bool;
        case 2: return Kind::Int;
        case 3: return Kind::Double;
        case 4: return Kind::String;
        case 5: return Kind::List;
        default: return Kind::Map;
    }
}

bool Value::as_bool() const {
    if (auto* b = std::get_if<bool>(&v_)) return *b;
    throw std::runtime_error("json: value is not a bool");
}

int64_t Value::as_int() const {
    if (auto* i = std::get_if<int64_t>(&v_)) return *i;
    if (auto* d = std::get_if<double>(&v_)) return static_cast<int64_t>(std::llround(*d));
    throw std::runtime_error("json: value is not a number");
}

double Value::as_double() const {
    if (auto* d = std::get_if<double>(&v_)) return *d;
    if (auto* i = std::get_if<int64_t>(&v_)) return static_cast<double>(*i);
    throw std::runtime_error("json: value is not a number");
}

const std::string& Value::as_string() const {
    if (auto* s = std::get_if<std::string>(&v_)) return *s;
    throw std::runtime_error("json: value is not a string");
}

const Array& Value::as_array() const {
    if (auto* a = std::get_if<std::shared_ptr<Array>>(&v_)) return **a;
    throw std::runtime_error("json: value is not an array");
}

Array& Value::as_array() {
    if (auto* a = std::get_if<std::shared_ptr<Array>>(&v_)) return **a;
    throw std::runtime_error("json: value is not an array");
}

const Object& Value::as_object() const {
    if (auto* o = std::get_if<std::shared_ptr<Object>>(&v_)) return **o;
    throw std::runtime_error("json: value is not an object");
}

Object& Value::as_object() {
    if (auto* o = std::get_if<std::shared_ptr<Object>>(&v_)) return **o;
    throw std::runtime_error("json: value is not an object");
}

const Value* Value::find(std::string_view key) const {
    auto* o = std::get_if<std::shared_ptr<Object>>(&v_);
    if (!o) return nullptr;
    for (const auto& [k, v] : **o)
        if (k == key) return &v;
    return nullptr;
}

Value* Value::find_mut(std::string_view key) {
    auto* o = std::get_if<std::shared_ptr<Object>>(&v_);
    if (!o) return nullptr;
    for (auto& [k, v] : **o)
        if (k == key) return &v;
    return nullptr;
}

Value& Value::set(std::string_view key, Value v) {
    if (is_null()) v_ = std::make_shared<Object>();
    auto& obj = as_object();
    for (auto& [k, existing] : obj) {
        if (k == key) {
            existing = std::move(v);
            return existing;
        }
    }
    obj.emplace_back(std::string(key), std::move(v));
    return obj.back().second;
}

void Value::push_back(Value v) {
    if (is_null()) v_ = std::make_shared<Array>();
    as_array().push_back(std::move(v));
}

std::string Value::get_string(std::string_view key, std::string def) const {
    const Value* v = find(key);
    return (v && v->is_string()) ? v->as_string() : def;
}
int64_t Value::get_int(std::string_view key, int64_t def) const {
    const Value* v = find(key);
    return (v && v->is_number()) ? v->as_int() : def;
}
double Value::get_double(std::string_view key, double def) const {
    const Value* v = find(key);
    return (v && v->is_number()) ? v->as_double() : def;
}
bool Value::get_bool(std::string_view key, bool def) const {
    const Value* v = find(key);
    return (v && v->is_bool()) ? v->as_bool() : def;
}

Value Value::clone() const {
    switch (kind()) {
        case Kind::List: {
            Array a;
            for (const auto& e : as_array()) a.push_back(e.clone());
            return Value(std::move(a));
        }
        case Kind::Map: {
            Object o;
            for (const auto& [k, e] : as_object()) o.emplace_back(k, e.clone());
            return Value(std::move(o));
        }
        default: return *this;
    }
}

std::string escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 2);
    for (char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", c);
                    out += buf;
                } else {
                    out += c;
                }
        }
    }
    return out;
}

void Value::dump_to(std::string& out, int indent, int depth) const {
    auto newline = [&](int d) {
        if (indent < 0) return;
        out += '\n';
        out.append(static_cast<std::size_t>(indent * d), ' ');
    };
    switch (kind()) {
        case Kind::Null: out += "null"; break;
        case Kind::Bool: out += as_bool() ? "true" : "false"; break;
        case Kind::Int: out += std::to_string(std::get<int64_t>(v_)); break;
        case Kind::Double: {
            double d = std::get<double>(v_);
            if (!std::isfinite(d)) {
                out += "null";
                break;
            }
            char buf[32];
            std::snprintf(buf, sizeof buf, "%.10g", d);
            out += buf;
            break;
        }
        case Kind::String:
            out += '"';
            out += escape(as_string());
            out += '"';
            break;
        case Kind::List: {
            const auto& a = as_array();
            if (a.empty()) {
                out += "[]";
                break;
            }
            bool scalar = true;
            for (const auto& e : a) scalar = scalar && !e.is_array() && !e.is_object();
            out += '[';
            for (std::size_t i = 0; i < a.size(); ++i) {
                if (i) out += (scalar || indent < 0) ? (indent < 0 ? "," : ", ") : ",";
                if (!scalar) newline(depth + 1);
                a[i].dump_to(out, indent, depth + 1);
            }
            if (!scalar) newline(depth);
            out += ']';
            break;
        }
        case Kind::Map: {
            const auto& o = as_object();
            if (o.empty()) {
                out += "{}";
                break;
            }
            out += '{';
            for (std::size_t i = 0; i < o.size(); ++i) {
                if (i) out += ',';
                newline(depth + 1);
                out += '"';
                out += escape(o[i].first);
                out += indent < 0 ? "\":" : "\": ";
                o[i].second.dump_to(out, indent, depth + 1);
            }
            newline(depth);
            out += '}';
            break;
        }
    }
}

std::string Value::dump(int indent) const {
    std::string out;
    dump_to(out, indent, 0);
    return out;
}

namespace {

class Parser {
public:
    explicit Parser(std::string_view t) : t_(t) {}

    Value parse_document() {
        Value v = parse_value(0);
        skip_ws();
        if (pos_ != t_.size()) fail("trailing characters");
        return v;
    }

private:
    [[noreturn]] void fail(const std::string& msg) const { throw ParseError("json: " + msg, pos_); }

    void skip_ws() {
        while (pos_ < t_.size()) {
            char c = t_[pos_];
            if (c == ' ' || c == '\n' || c == '\r' || c == '\t')
                ++pos_;
            else
                break;
        }
    }

    bool consume(std::string_view lit) {
        if (t_.substr(pos_, lit.size()) == lit) {
            pos_ += lit.size();
            return true;
        }
        return false;
    }

    Value parse_value(int depth) {
        if (depth > 256) fail("nesting too deep");
        skip_ws();
        if (pos_ >= t_.size()) fail("unexpected end of input");
        char c = t_[pos_];
        if (c == '{') return parse_object(depth);
        if (c == '[') return parse_array(depth);
        if (c == '"') return Value(parse_string());
        if (consume("true")) return Value(true);
        if (consume("false")) return Value(false);
        if (consume("null")) return Value(nullptr);
        if (c == '-' || (c >= '0' && c <= '9')) return parse_number();
        fail(std::string("unexpected character '") + c + "'");
    }

    Value parse_object(int depth) {
        ++pos_;
        Object obj;
        skip_ws();
        if (pos_ < t_.size() && t_[pos_] == '}') {
            ++pos_;
            return Value(std::move(obj));
        }
        while (true) {
            skip_ws();
            if (pos_ >= t_.size() || t_[pos_] != '"') fail("expected object key");
            std::string key = parse_string();
            skip_ws();
            if (pos_ >= t_.size() || t_[pos_] != ':') fail("expected ':'");
            ++pos_;
            obj.emplace_back(std::move(key), parse_value(depth + 1));
            skip_ws();
            if (pos_ < t_.size() && t_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (pos_ < t_.size() && t_[pos_] == '}') {
                ++pos_;
                break;
            }
            fail("expected ',' or '}'");
        }
        return Value(std::move(obj));
    }

    Value parse_array(int depth) {
        ++pos_;
        Array arr;
        skip_ws();
        if (pos_ < t_.size() && t_[pos_] == ']') {
            ++pos_;
            return Value(std::move(arr));
        }
        while (true) {
            arr.push_back(parse_value(depth + 1));
            skip_ws();
            if (pos_ < t_.size() && t_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (pos_ < t_.size() && t_[pos_] == ']') {
                ++pos_;
                break;
            }
            fail("expected ',' or ']'");
        }
        return Value(std::move(arr));
    }

    static void append_utf8(std::string& out, uint32_t cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    uint32_t parse_hex4() {
        if (pos_ + 4 > t_.size()) fail("truncated \\u escape");
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            char c = t_[pos_++];
            v <<= 4;
            if (c >= '0' && c <= '9')
                v |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f')
                v |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F')
                v |= static_cast<uint32_t>(c - 'A' + 10);
            else
                fail("bad \\u escape");
        }
        return v;
    }

    std::string parse_string() {
        ++pos_;  // opening quote
        std::string out;
        while (true) {
            if (pos_ >= t_.size()) fail("unterminated string");
            char c = t_[pos_++];
            if (c == '"') break;
            if (static_cast<unsigned char>(c) < 0x20) fail("control character in string");
            if (c != '\\') {
                out += c;
                continue;
            }
            if (pos_ >= t_.size()) fail("unterminated escape");
            char e = t_[pos_++];
            switch (e) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    uint32_t cp = parse_hex4();
                    if (cp >= 0xD800 && cp <= 0xDBFF && consume("\\u")) {
                        uint32_t lo = parse_hex4();
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    }
                    append_utf8(out, cp);
                    break;
                }
                default: fail("bad escape");
            }
        }
        return out;
    }

    Value parse_number() {
        std::size_t start = pos_;
        bool is_double = false;
        if (t_[pos_] == '-') ++pos_;
        while (pos_ < t_.size()) {
            char c = t_[pos_];
            if (c >= '0' && c <= '9') {
                ++pos_;
            } else if (c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-') {
                is_double = true;
                ++pos_;
            } else {
                break;
            }
        }
        std::string num(t_.substr(start, pos_ - start));
        if (num == "-") fail("bad number");
        char* end = nullptr;
        if (!is_double) {
            errno = 0;
            long long v = std::strtoll(num.c_str(), &end, 10);
            if (errno == 0 && end && *end == '\0') return Value(static_cast<int64_t>(v));
        }
        double d = std::strtod(num.c_str(), &end);
        if (!end || *end != '\0') fail("bad number");
        return Value(d);
    }

    std::string_view t_;
    std::size_t pos_ = 0;
};

}  // namespace

Value parse(std::string_view text) {
    return Parser(text).parse_document();
}

Value parse_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open " + path);
    std::stringstream ss;
    ss << in.rdbuf();
    return parse(ss.str());
}

void write_file(const std::string& path, const Value& v, int indent) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) throw std::runtime_error("cannot write " + path);
    out << v.dump(indent) << '\n';
}

void set_path(Value& root, std::string_view dotted_path, std::string_view value_text) {
    Value parsed;
    try {
        parsed = parse(value_text);
    } catch (const ParseError&) {
        parsed = Value(std::string(value_text));
    }
    Value* cur = &root;
    std::size_t start = 0;
    while (true) {
        std::size_t dot = dotted_path.find('.', start);
        std::string_view key =
            dotted_path.substr(start, dot == std::string_view::npos ? std::string_view::npos : dot - start);
        bool last = dot == std::string_view::npos;
        if (cur->is_array()) {
            std::size_t idx = static_cast<std::size_t>(std::strtoull(std::string(key).c_str(), nullptr, 10));
            auto& arr = cur->as_array();
            if (idx >= arr.size()) throw std::runtime_error("set_path: index out of range: " + std::string(key));
            if (last) {
                arr[idx] = parsed;
                return;
            }
            cur = &arr[idx];
        } else {
            if (last) {
                cur->set(key, parsed);
                return;
            }
            Value* next = cur->find_mut(key);
            if (!next) next = &cur->set(key, Value(Object{}));
            cur = next;
        }
        start = dot + 1;
    }
}

}  // namespace stateflow::json
