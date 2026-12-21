#include "edgeagent/resource/usual_rss.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <sstream>

namespace edgeagent::resource {

namespace {
constexpr const char* kFormat = "edgeagent-usual-rss/1";
constexpr size_t kMaxBytes = 1 << 20;
constexpr size_t kMaxNames = 4096;
}  // namespace

UsualRss loadUsualRss(const std::string& path) {
    UsualRss u;
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        u.error = errno == ENOENT ? "absent" : path + ": " + std::strerror(errno);
        return u;
    }
    std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (text.size() > kMaxBytes) {
        u.error = path + ": too large";
        return u;
    }
    const auto parsed = parseJson(text, JsonLimits{8, 4096});
    if (!parsed.ok || !parsed.value.isObject()) {
        u.error = path + ": not a JSON object";
        return u;
    }
    const Json& v = parsed.value;
    const std::string* format = v.findString("format");
    const Json* sizes = v.find("usual_rss_kb");
    if (!format || *format != kFormat || !sizes || !sizes->isObject() || sizes->members().size() > kMaxNames) {
        u.error = path + ": not a usual-RSS file (" + kFormat + ")";
        return u;
    }
    for (const auto& [comm, kb] : sizes->members()) {
        if (comm.empty() || comm.size() > 64 || !kb.isInt() || kb.asInt() < 0) {
            u.error = path + ": bad entry '" + comm.substr(0, 64) + "'";
            return u;
        }
        u.kb[comm] = kb.asInt();
    }
    if (const std::string* at = v.findString("learned_at")) u.learnedAt = *at;
    u.ok = true;
    return u;
}

void addUsualRssSample(std::map<std::string, int64_t>& usual, const Sample& sample) {
    if (!sample.processes.ok()) return;
    const int64_t pageKb = std::max<int64_t>(sample.clock.page_size, 0) / 1024;
    for (const ProcessStat& p : sample.processes.value) {
        if (p.comm.empty()) continue;
        const int64_t kb = std::max<int64_t>(p.rss_pages, 0) * pageKb;
        auto [it, added] = usual.emplace(p.comm, kb);
        if (!added) it->second = std::max(it->second, kb);
    }
}

Json usualRssJson(const std::map<std::string, int64_t>& usual, const std::string& learnedAt, int samples) {
    Json sizes = Json::object();
    for (const auto& [comm, kb] : usual) sizes.set(comm, Json::integer(kb));
    Json out = Json::object();
    out.set("format", Json::string(kFormat))
        .set("learned_at", Json::string(learnedAt))
        .set("samples", Json::integer(samples))
        .set("usual_rss_kb", std::move(sizes));
    return out;
}

}  // namespace edgeagent::resource
