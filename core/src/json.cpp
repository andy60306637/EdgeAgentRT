#include "edgeagent/json.hpp"

#include <cerrno>
#include <cmath>
#include <cstdlib>

#include "edgeagent/json_writer.hpp"

namespace edgeagent {

Json Json::boolean(bool v) {
    Json j;
    j.type_ = Type::kBool;
    j.bool_ = v;
    return j;
}

Json Json::integer(int64_t v) {
    Json j;
    j.type_ = Type::kInt;
    j.int_ = v;
    return j;
}

Json Json::number(double v, int decimals) {
    Json j;
    j.type_ = Type::kDouble;
    j.double_ = v;
    j.decimals_ = decimals;
    return j;
}

Json Json::string(std::string v) {
    Json j;
    j.type_ = Type::kString;
    j.string_ = std::move(v);
    return j;
}

Json Json::array() {
    Json j;
    j.type_ = Type::kArray;
    return j;
}

Json Json::object() {
    Json j;
    j.type_ = Type::kObject;
    return j;
}

const Json* Json::find(std::string_view key) const {
    if (type_ != Type::kObject) return nullptr;
    for (const auto& m : members_) {
        if (m.first == key) return &m.second;
    }
    return nullptr;
}

const std::string* Json::findString(std::string_view key) const {
    const Json* v = find(key);
    return (v && v->isString()) ? &v->string_ : nullptr;
}

Json& Json::push(Json value) {
    items_.push_back(std::move(value));
    return *this;
}

Json& Json::set(std::string key, Json value) {
    for (auto& m : members_) {
        if (m.first == key) {
            m.second = std::move(value);
            return *this;
        }
    }
    members_.emplace_back(std::move(key), std::move(value));
    return *this;
}

void Json::write(JsonWriter& w) const {
    switch (type_) {
        case Type::kNull: w.null(); break;
        case Type::kBool: w.boolean(bool_); break;
        case Type::kInt: w.integer(int_); break;
        case Type::kDouble:
            if (!string_.empty()) {
                w.numberText(string_);  // parsed: original, validated number text
            } else {
                w.fixed(double_, decimals_);
            }
            break;
        case Type::kString: w.string(string_); break;
        case Type::kArray:
            w.beginArray();
            for (const auto& item : items_) item.write(w);
            w.endArray();
            break;
        case Type::kObject:
            w.beginObject();
            for (const auto& m : members_) {
                w.key(m.first);
                m.second.write(w);
            }
            w.endObject();
            break;
    }
}

std::string Json::dump() const {
    JsonWriter w;
    write(w);
    return w.str();
}

namespace {

class Parser {
public:
    Parser(std::string_view text, const JsonLimits& limits) : s_(text), limits_(limits) {}

    JsonParseResult run() {
        JsonParseResult r;
        skipWs();
        if (!value(r.value, 0)) {
            r.error = "offset " + std::to_string(pos_) + ": " + error_;
            return r;
        }
        skipWs();
        if (pos_ != s_.size()) {
            r.error = "offset " + std::to_string(pos_) + ": trailing data";
            return r;
        }
        r.ok = true;
        return r;
    }

private:
    bool fail(const char* why) {
        if (error_.empty()) error_ = why;
        return false;
    }

    void skipWs() {
        while (pos_ < s_.size() &&
               (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\n' || s_[pos_] == '\r')) {
            ++pos_;
        }
    }

    bool literal(std::string_view word) {
        if (s_.substr(pos_, word.size()) != word) return fail("invalid literal");
        pos_ += word.size();
        return true;
    }

    bool value(Json& out, size_t depth) {
        if (pos_ >= s_.size()) return fail("unexpected end");
        switch (s_[pos_]) {
            case '{': return object(out, depth + 1);
            case '[': return array(out, depth + 1);
            case '"': {
                std::string str;
                if (!string(str)) return false;
                out = Json::string(std::move(str));
                return true;
            }
            case 't':
                if (!literal("true")) return false;
                out = Json::boolean(true);
                return true;
            case 'f':
                if (!literal("false")) return false;
                out = Json::boolean(false);
                return true;
            case 'n':
                if (!literal("null")) return false;
                out = Json();
                return true;
            default:
                return number(out);
        }
    }

    bool object(Json& out, size_t depth) {
        if (depth > limits_.max_depth) return fail("nesting too deep");
        ++pos_;  // '{'
        out = Json::object();
        skipWs();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            ++pos_;
            return true;
        }
        for (;;) {
            skipWs();
            if (pos_ >= s_.size() || s_[pos_] != '"') return fail("expected key");
            std::string key;
            if (!string(key)) return false;
            if (out.find(key)) return fail("duplicate key");
            skipWs();
            if (pos_ >= s_.size() || s_[pos_] != ':') return fail("expected ':'");
            ++pos_;
            skipWs();
            Json v;
            if (!value(v, depth)) return false;
            out.set(std::move(key), std::move(v));
            skipWs();
            if (pos_ >= s_.size()) return fail("unexpected end");
            if (s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (s_[pos_] == '}') {
                ++pos_;
                return true;
            }
            return fail("expected ',' or '}'");
        }
    }

    bool array(Json& out, size_t depth) {
        if (depth > limits_.max_depth) return fail("nesting too deep");
        ++pos_;  // '['
        out = Json::array();
        skipWs();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            return true;
        }
        for (;;) {
            skipWs();
            Json v;
            if (!value(v, depth)) return false;
            out.push(std::move(v));
            skipWs();
            if (pos_ >= s_.size()) return fail("unexpected end");
            if (s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (s_[pos_] == ']') {
                ++pos_;
                return true;
            }
            return fail("expected ',' or ']'");
        }
    }

    static int hexDigit(char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    }

    bool hex4(uint32_t& cp) {
        if (pos_ + 4 > s_.size()) return fail("short \\u escape");
        cp = 0;
        for (int i = 0; i < 4; ++i) {
            int d = hexDigit(s_[pos_++]);
            if (d < 0) return fail("bad \\u escape");
            cp = (cp << 4) | static_cast<uint32_t>(d);
        }
        return true;
    }

    static void appendUtf8(std::string& out, uint32_t cp) {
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

    // Validates one UTF-8 sequence starting at pos_ and copies it to out.
    bool utf8(std::string& out) {
        const auto b0 = static_cast<unsigned char>(s_[pos_]);
        size_t len = 0;
        uint32_t cp = 0;
        if (b0 >= 0xC2 && b0 <= 0xDF) {
            len = 2;
            cp = b0 & 0x1Fu;
        } else if (b0 >= 0xE0 && b0 <= 0xEF) {
            len = 3;
            cp = b0 & 0x0Fu;
        } else if (b0 >= 0xF0 && b0 <= 0xF4) {
            len = 4;
            cp = b0 & 0x07u;
        } else {
            return fail("invalid UTF-8");
        }
        if (pos_ + len > s_.size()) return fail("truncated UTF-8");
        for (size_t i = 1; i < len; ++i) {
            const auto b = static_cast<unsigned char>(s_[pos_ + i]);
            if ((b & 0xC0u) != 0x80u) return fail("invalid UTF-8");
            cp = (cp << 6) | (b & 0x3Fu);
        }
        if ((len == 3 && cp < 0x800) || (len == 4 && (cp < 0x10000 || cp > 0x10FFFF)) ||
            (cp >= 0xD800 && cp <= 0xDFFF)) {
            return fail("invalid UTF-8");
        }
        out.append(s_.substr(pos_, len));
        pos_ += len;
        return true;
    }

    bool string(std::string& out) {
        ++pos_;  // opening quote
        while (pos_ < s_.size()) {
            if (out.size() > limits_.max_string_bytes) return fail("string too long");
            const char c = s_[pos_];
            const auto uc = static_cast<unsigned char>(c);
            if (c == '"') {
                ++pos_;
                return true;
            }
            if (uc < 0x20) return fail("control character in string");
            if (c == '\\') {
                if (++pos_ >= s_.size()) return fail("unexpected end");
                const char e = s_[pos_++];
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
                        uint32_t cp = 0;
                        if (!hex4(cp)) return false;
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            uint32_t lo = 0;
                            if (s_.substr(pos_, 2) != "\\u") return fail("lone surrogate");
                            pos_ += 2;
                            if (!hex4(lo)) return false;
                            if (lo < 0xDC00 || lo > 0xDFFF) return fail("lone surrogate");
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                            return fail("lone surrogate");
                        }
                        appendUtf8(out, cp);
                        break;
                    }
                    default: return fail("bad escape");
                }
                continue;
            }
            if (uc < 0x80) {
                out += c;
                ++pos_;
            } else if (!utf8(out)) {
                return false;
            }
        }
        return fail("unterminated string");
    }

    bool number(Json& out) {
        const size_t start = pos_;
        bool isInt = true;
        if (pos_ < s_.size() && s_[pos_] == '-') ++pos_;
        if (pos_ >= s_.size()) return fail("invalid number");
        if (s_[pos_] == '0') {
            ++pos_;
        } else if (s_[pos_] >= '1' && s_[pos_] <= '9') {
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        } else {
            return fail("invalid value");
        }
        if (pos_ < s_.size() && s_[pos_] == '.') {
            isInt = false;
            ++pos_;
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') return fail("invalid number");
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            isInt = false;
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') return fail("invalid number");
            while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
        }
        const std::string text(s_.substr(start, pos_ - start));
        errno = 0;
        if (isInt) {
            char* end = nullptr;
            const long long v = std::strtoll(text.c_str(), &end, 10);
            if (errno == 0 && end && *end == '\0') {
                out = Json::integer(v);
                return true;
            }
            errno = 0;  // out of int64 range: fall through to double
        }
        char* end = nullptr;
        const double d = std::strtod(text.c_str(), &end);
        if (!end || *end != '\0' || !std::isfinite(d)) return fail("number out of range");
        out = Json::number(d);
        out.setNumberText(text);
        return true;
    }

    std::string_view s_;
    JsonLimits limits_;
    size_t pos_ = 0;
    std::string error_;
};

}  // namespace

JsonParseResult parseJson(std::string_view text, const JsonLimits& limits) {
    return Parser(text, limits).run();
}

}  // namespace edgeagent
