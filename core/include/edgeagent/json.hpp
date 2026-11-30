#pragma once

// Strict, dependency-free JSON reader for untrusted IPC input (ai-worker replies).
//
// - RFC 8259 grammar only: no comments, trailing commas, NaN/Infinity or leading '+'.
// - Hard limits on nesting depth and string length; duplicate object keys are rejected
//   (an attacker must not be able to smuggle a second "tool" key past validation).
// - Integers that fit int64 stay exact; other numbers become double.
// - Object member order is preserved (deterministic re-serialisation in traces).

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace edgeagent {

class JsonWriter;

class Json {
public:
    enum class Type { kNull, kBool, kInt, kDouble, kString, kArray, kObject };
    using Member = std::pair<std::string, Json>;

    Json() = default;
    static Json boolean(bool v);
    static Json integer(int64_t v);
    // `decimals` only affects serialisation (fixed notation). Parsed doubles keep
    // their original text and are written back unchanged.
    static Json number(double v, int decimals = 6);
    static Json string(std::string v);
    static Json array();
    static Json object();

    Type type() const { return type_; }
    bool isNull() const { return type_ == Type::kNull; }
    bool isBool() const { return type_ == Type::kBool; }
    bool isInt() const { return type_ == Type::kInt; }
    bool isNumber() const { return type_ == Type::kInt || type_ == Type::kDouble; }
    bool isString() const { return type_ == Type::kString; }
    bool isArray() const { return type_ == Type::kArray; }
    bool isObject() const { return type_ == Type::kObject; }

    bool asBool() const { return bool_; }
    int64_t asInt() const { return int_; }
    double asDouble() const { return type_ == Type::kInt ? static_cast<double>(int_) : double_; }
    const std::string& asString() const { return string_; }
    const std::vector<Json>& items() const { return items_; }
    const std::vector<Member>& members() const { return members_; }

    // Object lookup; nullptr when absent or not an object.
    const Json* find(std::string_view key) const;
    // Convenience typed lookups (nullptr / fallback when absent or wrong type).
    const std::string* findString(std::string_view key) const;

    // Builders; both return *this so calls can be chained. set() replaces an
    // existing key in place (keeps member order).
    Json& push(Json value);
    Json& set(std::string key, Json value);

    void write(JsonWriter& w) const;
    // Parser use only: remember the exact source text of a double.
    void setNumberText(std::string text) { string_ = std::move(text); }
    std::string dump() const;

private:
    Type type_ = Type::kNull;
    bool bool_ = false;
    int64_t int_ = 0;
    double double_ = 0;
    int decimals_ = 6;
    std::string string_;
    std::vector<Json> items_;
    std::vector<Member> members_;
};

struct JsonLimits {
    size_t max_depth = 32;
    size_t max_string_bytes = 16384;
};

struct JsonParseResult {
    bool ok = false;
    Json value;
    std::string error;   // "offset N: reason" when !ok
};

JsonParseResult parseJson(std::string_view text, const JsonLimits& limits = {});

}  // namespace edgeagent
