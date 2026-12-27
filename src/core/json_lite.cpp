#include "core/json_lite.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace mikavistation::core {

namespace {

void append_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
        return;
    }
    if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        return;
    }
    if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        return;
    }
    if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

class Parser {
public:
    explicit Parser(std::string_view input) : src_(input) {
        if (src_.size() >= 3 &&
            static_cast<uint8_t>(src_[0]) == 0xEF &&
            static_cast<uint8_t>(src_[1]) == 0xBB &&
            static_cast<uint8_t>(src_[2]) == 0xBF) {
            pos_ = 3;
        }
    }

    JsonParseResult run() {
        JsonParseResult res;
        skip_ws();
        if (!parse_value(res.value, 0)) {
            res.ok = false;
            res.error = error_;
            res.line = line_;
            res.column = col_;
            return res;
        }
        skip_ws();
        if (pos_ != src_.size()) {
            fail("trailing characters");
            res.ok = false;
            res.error = error_;
            res.line = line_;
            res.column = col_;
            return res;
        }
        res.ok = true;
        return res;
    }

private:
    static constexpr int kMaxDepth = 64;

    bool eof() const noexcept { return pos_ >= src_.size(); }
    char peek() const noexcept { return eof() ? '\0' : src_[pos_]; }

    char advance() noexcept {
        char c = src_[pos_++];
        if (c == '\n') {
            ++line_;
            col_ = 1;
        } else {
            ++col_;
        }
        return c;
    }

    void fail(std::string msg) {
        if (error_.empty()) {
            error_ = std::move(msg);
        }
    }

    void skip_ws() noexcept {
        while (!eof()) {
            char c = peek();
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                advance();
                continue;
            }
            break;
        }
    }

    bool parse_value(JsonValue& out, int depth) {
        if (depth > kMaxDepth) {
            fail("max nesting depth exceeded");
            return false;
        }
        skip_ws();
        if (eof()) {
            fail("unexpected end of input");
            return false;
        }
        char c = peek();
        if (c == '{') return parse_object(out, depth + 1);
        if (c == '[') return parse_array(out, depth + 1);
        if (c == '"') {
            out.type = JsonValue::Type::String;
            return parse_string(out.str_val);
        }
        if (c == 't') return parse_literal("true", JsonValue::make_bool(true), out);
        if (c == 'f') return parse_literal("false", JsonValue::make_bool(false), out);
        if (c == 'n') return parse_literal("null", JsonValue::make_null(), out);
        if (c == '-' || (c >= '0' && c <= '9')) return parse_number(out);
        fail("unexpected character");
        return false;
    }

    bool parse_literal(std::string_view lit, JsonValue val, JsonValue& out) {
        if (src_.substr(pos_, lit.size()) != lit) {
            fail("invalid literal");
            return false;
        }
        for (size_t i = 0; i < lit.size(); ++i) {
            advance();
        }
        out = std::move(val);
        return true;
    }

    bool parse_hex4(uint32_t& out) {
        if (pos_ + 4 > src_.size()) {
            fail("truncated unicode escape");
            return false;
        }
        uint32_t val = 0;
        for (int i = 0; i < 4; ++i) {
            char c = advance();
            uint32_t d = 0;
            if (c >= '0' && c <= '9') d = static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') d = static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') d = static_cast<uint32_t>(c - 'A' + 10);
            else {
                fail("invalid hex digit");
                return false;
            }
            val = (val << 4) | d;
        }
        out = val;
        return true;
    }

    bool parse_string(std::string& out) {
        if (advance() != '"') {
            fail("expected quote");
            return false;
        }
        out.clear();
        while (!eof()) {
            char c = advance();
            if (c == '"') return true;
            if (static_cast<uint8_t>(c) < 0x20u) {
                fail("unescaped control character");
                return false;
            }
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (eof()) {
                fail("unterminated escape");
                return false;
            }
            char e = advance();
            switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!parse_hex4(cp)) return false;
                    if (cp >= 0xD800u && cp <= 0xDBFFu) {
                        if (pos_ + 2 > src_.size() || src_[pos_] != '\\' || src_[pos_ + 1] != 'u') {
                            fail("missing low surrogate");
                            return false;
                        }
                        advance();
                        advance();
                        uint32_t low = 0;
                        if (!parse_hex4(low)) return false;
                        if (low < 0xDC00u || low > 0xDFFFu) {
                            fail("invalid low surrogate");
                            return false;
                        }
                        cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
                    } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                        fail("unexpected low surrogate");
                        return false;
                    }
                    append_utf8(out, cp);
                    break;
                }
                default:
                    fail("invalid escape sequence");
                    return false;
            }
        }
        fail("unterminated string");
        return false;
    }

    bool parse_number(JsonValue& out) {
        size_t start = pos_;
        if (peek() == '-') advance();
        if (eof()) {
            fail("invalid number");
            return false;
        }
        if (peek() == '0') {
            advance();
        } else if (peek() >= '1' && peek() <= '9') {
            while (!eof() && peek() >= '0' && peek() <= '9') advance();
        } else {
            fail("invalid number");
            return false;
        }
        if (!eof() && peek() == '.') {
            advance();
            if (eof() || peek() < '0' || peek() > '9') {
                fail("invalid fraction");
                return false;
            }
            while (!eof() && peek() >= '0' && peek() <= '9') advance();
        }
        if (!eof() && (peek() == 'e' || peek() == 'E')) {
            advance();
            if (!eof() && (peek() == '+' || peek() == '-')) advance();
            if (eof() || peek() < '0' || peek() > '9') {
                fail("invalid exponent");
                return false;
            }
            while (!eof() && peek() >= '0' && peek() <= '9') advance();
        }
        std::string tmp(src_.substr(start, pos_ - start));
        char* end_ptr = nullptr;
        double val = std::strtod(tmp.c_str(), &end_ptr);
        if (end_ptr != tmp.c_str() + tmp.size() || !std::isfinite(val)) {
            fail("number out of range");
            return false;
        }
        out.type = JsonValue::Type::Number;
        out.num_val = val;
        return true;
    }

    bool parse_array(JsonValue& out, int depth) {
        advance();
        out.type = JsonValue::Type::Array;
        out.arr_val.clear();
        skip_ws();
        if (!eof() && peek() == ']') {
            advance();
            return true;
        }
        while (true) {
            JsonValue elem;
            if (!parse_value(elem, depth)) return false;
            out.arr_val.push_back(std::move(elem));
            skip_ws();
            if (eof()) {
                fail("unterminated array");
                return false;
            }
            char c = advance();
            if (c == ']') return true;
            if (c != ',') {
                fail("expected comma or ]");
                return false;
            }
        }
    }

    bool parse_object(JsonValue& out, int depth) {
        advance();
        out.type = JsonValue::Type::Object;
        out.obj_val.clear();
        skip_ws();
        if (!eof() && peek() == '}') {
            advance();
            return true;
        }
        while (true) {
            skip_ws();
            if (eof() || peek() != '"') {
                fail("expected object key");
                return false;
            }
            std::string key;
            if (!parse_string(key)) return false;
            skip_ws();
            if (eof() || advance() != ':') {
                fail("expected colon");
                return false;
            }
            JsonValue val;
            if (!parse_value(val, depth)) return false;
            bool replaced = false;
            for (auto& kv : out.obj_val) {
                if (kv.first == key) {
                    kv.second = std::move(val);
                    replaced = true;
                    break;
                }
            }
            if (!replaced) {
                out.obj_val.emplace_back(std::move(key), std::move(val));
            }
            skip_ws();
            if (eof()) {
                fail("unterminated object");
                return false;
            }
            char c = advance();
            if (c == '}') return true;
            if (c != ',') {
                fail("expected comma or }");
                return false;
            }
        }
    }

    std::string_view src_;
    size_t pos_ = 0;
    size_t line_ = 1;
    size_t col_ = 1;
    std::string error_;
};

void write_escaped(std::string& out, std::string_view s) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20u) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
}

void stringify_impl(const JsonValue& v, std::string& out, int indent, int depth) {
    auto write_indent = [&](int d) {
        if (indent <= 0) return;
        out.append(static_cast<size_t>(d * indent), ' ');
    };
    switch (v.type) {
        case JsonValue::Type::Null:
            out += "null";
            return;
        case JsonValue::Type::Bool:
            out += v.bool_val ? "true" : "false";
            return;
        case JsonValue::Type::Number: {
            char buf[64];
            if (std::isfinite(v.num_val) && std::floor(v.num_val) == v.num_val &&
                std::fabs(v.num_val) < 9007199254740992.0) {
                std::snprintf(buf, sizeof(buf), "%.0f", v.num_val);
            } else {
                std::snprintf(buf, sizeof(buf), "%.3f", v.num_val);
            }
            out += buf;
            return;
        }
        case JsonValue::Type::String:
            write_escaped(out, v.str_val);
            return;
        case JsonValue::Type::Array:
            if (v.arr_val.empty()) {
                out += "[]";
                return;
            }
            out.push_back('[');
            if (indent > 0) out.push_back('\n');
            for (size_t i = 0; i < v.arr_val.size(); ++i) {
                write_indent(depth + 1);
                stringify_impl(v.arr_val[i], out, indent, depth + 1);
                if (i + 1 < v.arr_val.size()) out.push_back(',');
                if (indent > 0) out.push_back('\n');
            }
            write_indent(depth);
            out.push_back(']');
            return;
        case JsonValue::Type::Object:
            if (v.obj_val.empty()) {
                out += "{}";
                return;
            }
            out.push_back('{');
            if (indent > 0) out.push_back('\n');
            for (size_t i = 0; i < v.obj_val.size(); ++i) {
                write_indent(depth + 1);
                write_escaped(out, v.obj_val[i].first);
                out += indent > 0 ? ": " : ":";
                stringify_impl(v.obj_val[i].second, out, indent, depth + 1);
                if (i + 1 < v.obj_val.size()) out.push_back(',');
                if (indent > 0) out.push_back('\n');
            }
            write_indent(depth);
            out.push_back('}');
            return;
    }
}

}

const JsonValue* JsonValue::find(std::string_view key) const noexcept {
    if (type != Type::Object) return nullptr;
    for (const auto& kv : obj_val) {
        if (kv.first == key) return &kv.second;
    }
    return nullptr;
}

std::string JsonValue::get_string(std::string_view key, std::string_view def) const {
    const JsonValue* v = find(key);
    if (!v || !v->is_string()) return std::string(def);
    return v->str_val;
}

bool JsonValue::get_bool(std::string_view key, bool def) const noexcept {
    const JsonValue* v = find(key);
    if (!v || !v->is_bool()) return def;
    return v->bool_val;
}

double JsonValue::get_number(std::string_view key, double def) const noexcept {
    const JsonValue* v = find(key);
    if (!v || !v->is_number()) return def;
    return v->num_val;
}

int JsonValue::get_int(std::string_view key, int def) const noexcept {
    const JsonValue* v = find(key);
    if (!v || !v->is_number()) return def;
    return static_cast<int>(std::llround(v->num_val));
}

JsonParseResult json_parse(std::string_view text) {
    Parser parser(text);
    return parser.run();
}

std::string json_stringify(const JsonValue& value, int indent) {
    std::string out;
    stringify_impl(value, out, indent, 0);
    if (indent > 0) out.push_back('\n');
    return out;
}

}
