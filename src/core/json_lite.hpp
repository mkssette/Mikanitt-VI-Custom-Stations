#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mikavistation::core {

struct JsonValue {
    enum class Type : uint8_t {
        Null,
        Bool,
        Number,
        String,
        Array,
        Object
    };

    Type type = Type::Null;
    bool bool_val = false;
    double num_val = 0.0;
    std::string str_val;
    std::vector<JsonValue> arr_val;
    std::vector<std::pair<std::string, JsonValue>> obj_val;

    static JsonValue make_null() { return {}; }
    static JsonValue make_bool(bool v) {
        JsonValue j;
        j.type = Type::Bool;
        j.bool_val = v;
        return j;
    }
    static JsonValue make_number(double v) {
        JsonValue j;
        j.type = Type::Number;
        j.num_val = v;
        return j;
    }
    static JsonValue make_string(std::string v) {
        JsonValue j;
        j.type = Type::String;
        j.str_val = std::move(v);
        return j;
    }
    static JsonValue make_array() {
        JsonValue j;
        j.type = Type::Array;
        return j;
    }
    static JsonValue make_object() {
        JsonValue j;
        j.type = Type::Object;
        return j;
    }

    bool is_null() const noexcept { return type == Type::Null; }
    bool is_bool() const noexcept { return type == Type::Bool; }
    bool is_number() const noexcept { return type == Type::Number; }
    bool is_string() const noexcept { return type == Type::String; }
    bool is_array() const noexcept { return type == Type::Array; }
    bool is_object() const noexcept { return type == Type::Object; }

    const JsonValue* find(std::string_view key) const noexcept;
    std::string get_string(std::string_view key, std::string_view def = "") const;
    bool get_bool(std::string_view key, bool def = false) const noexcept;
    double get_number(std::string_view key, double def = 0.0) const noexcept;
    int get_int(std::string_view key, int def = 0) const noexcept;
};

struct JsonParseResult {
    bool ok = false;
    JsonValue value;
    std::string error;
    size_t line = 1;
    size_t column = 1;
};

JsonParseResult json_parse(std::string_view text);
std::string json_stringify(const JsonValue& value, int indent = 2);

}
