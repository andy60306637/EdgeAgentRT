#include <cstdint>
#include <string>

#include "check.hpp"
#include "edgeagent/json.hpp"
#include "edgeagent/json_writer.hpp"

using edgeagent::Json;
using edgeagent::parseJson;

static void accepts() {
    auto r = parseJson(R"( {"a": [1, -2, 3.5, true, false, null], "b": {"c": "x\"y\\z\n"}, "e": 1e3} )");
    CHECK(r.ok);
    const Json& v = r.value;
    CHECK(v.isObject());
    CHECK_EQ(v.find("a")->items().size(), 6u);
    CHECK_EQ(v.find("a")->items()[1].asInt(), -2);
    CHECK(v.find("a")->items()[2].isNumber() && !v.find("a")->items()[2].isInt());
    CHECK_NEAR(v.find("a")->items()[2].asDouble(), 3.5, 1e-12);
    CHECK_EQ(*v.find("b")->findString("c"), std::string("x\"y\\z\n"));
    CHECK_NEAR(v.find("e")->asDouble(), 1000.0, 1e-9);
    CHECK(v.find("missing") == nullptr);

    // Unicode escapes, incl. a surrogate pair, become UTF-8.
    auto u = parseJson(R"("\u8acb\ud83d\ude00")");
    CHECK(u.ok);
    CHECK_EQ(u.value.asString(), std::string("\xe8\xab\x8b\xf0\x9f\x98\x80"));
    // Raw UTF-8 passes through.
    CHECK(parseJson("\"\xe8\xab\x8b\"").ok);
    // int64 boundaries stay exact; beyond them, double.
    CHECK_EQ(parseJson("9223372036854775807").value.asInt(), INT64_MAX);
    CHECK(!parseJson("9223372036854775808").value.isInt());
}

static void rejects() {
    const char* bad[] = {
        "",           "{",          "[1,]",        "{\"a\":1,}",   "{'a':1}",       "01",
        "+1",         "1.",         ".5",          "NaN",          "Infinity",      "tru",
        "\"\\x\"",    "\"\x01\"",   "\"abc",       "{\"a\" 1}",    "[1 2]",         "1 2",
        "\"\\ud800\"", "\"\\udc00\"", "\"\xff\"",   "\"\xc0\xaf\"", "\"\xed\xa0\x80\"",
        "{\"tool\":\"a\",\"tool\":\"b\"}",  // duplicate key: no smuggling past validation
        "1e999",
    };
    for (const char* t : bad) {
        auto r = parseJson(t);
        if (r.ok) std::cerr << "  accepted: " << t << '\n';
        CHECK(!r.ok);
        CHECK(!r.error.empty());
    }
    std::string deep(40, '[');
    deep += std::string(40, ']');
    CHECK(!parseJson(deep).ok);
    edgeagent::JsonLimits small;
    small.max_string_bytes = 4;
    CHECK(!parseJson("\"abcdefgh\"", small).ok);
}

static void roundTrip() {
    Json o = Json::object();
    o.set("s", Json::string("請 \"q\"")).set("n", Json::integer(-7)).set("d", Json::number(1.25, 2));
    o.set("a", Json::array().push(Json::boolean(true)).push(Json()));
    o.set("n", Json::integer(8));  // replaces in place, keeps order
    const std::string text = o.dump();
    CHECK_EQ(text, std::string("{\"s\":\"\xe8\xab\x8b \\\"q\\\"\",\"n\":8,\"d\":1.25,\"a\":[true,null]}"));
    auto back = parseJson(text);
    CHECK(back.ok);
    CHECK_EQ(back.value.dump(), text);
}

static void writerUtf8() {
    edgeagent::JsonWriter w;
    // valid UTF-8 kept; invalid byte, DEL and control escaped
    w.string("\xe9\xa2\xa8 \xff\x7f\x01");
    CHECK_EQ(w.str(), std::string("\"\xe9\xa2\xa8 \\u00ff\\u007f\\u0001\""));
}

// Deterministic mutation fuzz: the parser must never crash, hang or read out of
// bounds on corrupted input (run under ASan/UBSan in CI), and anything it accepts
// must re-serialise to JSON it accepts again.
static void mutationFuzz() {
    const std::string seeds[] = {
        R"({"version":1,"type":"action_proposal","task_id":"task-1","step":2,"tool":"get_process_stats","arguments":{"sort_by":"cpu","limit":5}})",
        R"({"type":"diagnosis","hypotheses":[{"cause":"\u8acb x","confidence":"high","evidence_ids":["a","b"],"missing_evidence":[]}]})",
        R"([1,-2.5e3,true,null,{"a":[[]]},"\ud83d\ude00"])",
    };
    uint64_t state = 0x9E3779B97F4A7C15ull;
    auto next = [&] {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    };
    int accepted = 0;
    for (int i = 0; i < 20000; ++i) {
        std::string t = seeds[next() % 3];
        const int edits = 1 + static_cast<int>(next() % 4);
        for (int e = 0; e < edits && !t.empty(); ++e) {
            const size_t pos = next() % t.size();
            switch (next() % 3) {
                case 0: t[pos] = static_cast<char>(next() & 0xFF); break;
                case 1: t.erase(pos, 1 + next() % 3); break;
                default: {
                    static const char kInserts[] = "{}[]\",:0e-\x80";
                    t.insert(pos, 1, kInserts[next() % (sizeof(kInserts) - 1)]);
                    break;
                }
            }
        }
        auto r = parseJson(t);
        if (r.ok) {
            ++accepted;
            CHECK(parseJson(r.value.dump()).ok);
        } else {
            CHECK(!r.error.empty());
        }
    }
    CHECK(accepted > 0);
}

int main() {
    mutationFuzz();
    accepts();
    rejects();
    roundTrip();
    writerUtf8();
    return edgeagent::test::finish();
}
