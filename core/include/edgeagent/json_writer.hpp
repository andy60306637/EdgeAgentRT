#pragma once

// Minimal, dependency-free JSON writer producing deterministic compact output.
// Keys are emitted in call order; doubles use fixed decimals; non-ASCII and
// control bytes are escaped as \u00XX so arbitrary kernel strings (e.g. comm)
// always yield valid JSON.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace edgeagent {

class JsonWriter {
public:
    JsonWriter& beginObject();
    JsonWriter& endObject();
    JsonWriter& beginArray();
    JsonWriter& endArray();

    JsonWriter& key(std::string_view name);

    JsonWriter& string(std::string_view text);
    JsonWriter& integer(int64_t number);
    JsonWriter& unsignedInteger(uint64_t number);
    // Non-finite values are written as null.
    JsonWriter& fixed(double number, int decimals = 2);
    // Already-validated JSON number text (from the strict parser); written verbatim.
    JsonWriter& numberText(std::string_view text);
    JsonWriter& boolean(bool flag);
    JsonWriter& null();

    const std::string& str() const { return out_; }

private:
    void beforeValue();
    void writeQuoted(std::string_view text);

    std::string out_;
    // One entry per open container: true until its first element is written.
    std::vector<bool> first_;
    bool afterKey_ = false;
};

}  // namespace edgeagent
