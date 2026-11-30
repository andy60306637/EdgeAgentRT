#include "edgeagent/resource/procfs.hpp"

#include <cerrno>
#include <cstdlib>
#include <string>

namespace edgeagent::resource {
namespace {

std::vector<std::string_view> splitWhitespace(std::string_view line) {
    std::vector<std::string_view> tokens;
    size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
        size_t start = i;
        while (i < line.size() && line[i] != ' ' && line[i] != '\t') ++i;
        if (i > start) tokens.push_back(line.substr(start, i - start));
    }
    return tokens;
}

template <typename F>
void forEachLine(std::string_view text, F&& fn) {
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string_view::npos) end = text.size();
        fn(text.substr(pos, end - pos));
        pos = end + 1;
    }
}

bool toU64(std::string_view token, uint64_t& out) {
    if (token.empty() || token[0] == '-' || token[0] == '+') return false;
    std::string buf(token);
    char* end = nullptr;
    errno = 0;
    unsigned long long value = std::strtoull(buf.c_str(), &end, 10);
    if (errno != 0 || end == buf.c_str() || *end != '\0') return false;
    out = value;
    return true;
}

bool toI64(std::string_view token, int64_t& out) {
    if (token.empty()) return false;
    std::string buf(token);
    char* end = nullptr;
    errno = 0;
    long long value = std::strtoll(buf.c_str(), &end, 10);
    if (errno != 0 || end == buf.c_str() || *end != '\0') return false;
    out = value;
    return true;
}

bool toDouble(std::string_view token, double& out) {
    if (token.empty()) return false;
    std::string buf(token);
    char* end = nullptr;
    errno = 0;
    double value = std::strtod(buf.c_str(), &end);
    if (errno != 0 || end == buf.c_str() || *end != '\0') return false;
    out = value;
    return true;
}

// "key=value" -> value, if the key matches.
bool keyedDouble(std::string_view token, std::string_view key, double& out) {
    if (token.size() <= key.size() + 1 || token.substr(0, key.size()) != key ||
        token[key.size()] != '=')
        return false;
    return toDouble(token.substr(key.size() + 1), out);
}

bool keyedU64(std::string_view token, std::string_view key, uint64_t& out) {
    if (token.size() <= key.size() + 1 || token.substr(0, key.size()) != key ||
        token[key.size()] != '=')
        return false;
    return toU64(token.substr(key.size() + 1), out);
}

}  // namespace

bool parseProcStat(std::string_view text, std::vector<CpuTimes>& out) {
    out.clear();
    bool ok = true;
    bool sawAggregate = false;
    forEachLine(text, [&](std::string_view line) {
        if (!ok || line.substr(0, 3) != "cpu") return;
        auto tokens = splitWhitespace(line);
        // name + at least user nice system idle
        if (tokens.size() < 5) {
            ok = false;
            return;
        }
        CpuTimes t;
        std::string_view name = tokens[0];
        if (name == "cpu") {
            t.cpu = -1;
            sawAggregate = true;
        } else {
            uint64_t index = 0;
            if (!toU64(name.substr(3), index) || index > 4096) {
                ok = false;
                return;
            }
            t.cpu = static_cast<int>(index);
        }
        uint64_t* fields[] = {&t.user, &t.nice, &t.system, &t.idle,
                              &t.iowait, &t.irq, &t.softirq, &t.steal};
        for (size_t i = 0; i < 8 && i + 1 < tokens.size(); ++i) {
            if (!toU64(tokens[i + 1], *fields[i])) {
                ok = false;
                return;
            }
        }
        out.push_back(t);
    });
    return ok && sawAggregate;
}

bool parseMeminfo(std::string_view text, MemInfo& out) {
    out = MemInfo{};
    bool any = false;
    bool ok = true;
    forEachLine(text, [&](std::string_view line) {
        if (!ok) return;
        size_t colon = line.find(':');
        if (colon == std::string_view::npos) return;
        std::string_view key = line.substr(0, colon);
        std::optional<uint64_t>* slot = nullptr;
        if (key == "MemTotal") slot = &out.total_kb;
        else if (key == "MemFree") slot = &out.free_kb;
        else if (key == "MemAvailable") slot = &out.available_kb;
        else if (key == "Buffers") slot = &out.buffers_kb;
        else if (key == "Cached") slot = &out.cached_kb;
        else if (key == "Shmem") slot = &out.shmem_kb;
        else if (key == "SwapTotal") slot = &out.swap_total_kb;
        else if (key == "SwapFree") slot = &out.swap_free_kb;
        if (slot == nullptr) return;
        auto tokens = splitWhitespace(line.substr(colon + 1));
        uint64_t value = 0;
        if (tokens.empty() || !toU64(tokens[0], value) ||
            (tokens.size() > 1 && tokens[1] != "kB")) {
            ok = false;
            return;
        }
        *slot = value;
        any = true;
    });
    return ok && any && out.total_kb.has_value();
}

bool parseLoadavg(std::string_view text, LoadAvg& out) {
    auto tokens = splitWhitespace(text.substr(0, text.find('\n')));
    if (tokens.size() < 4) return false;
    if (!toDouble(tokens[0], out.load1) || !toDouble(tokens[1], out.load5) ||
        !toDouble(tokens[2], out.load15))
        return false;
    size_t slash = tokens[3].find('/');
    if (slash == std::string_view::npos) return false;
    uint64_t running = 0;
    uint64_t total = 0;
    if (!toU64(tokens[3].substr(0, slash), running) || !toU64(tokens[3].substr(slash + 1), total))
        return false;
    out.running = static_cast<uint32_t>(running);
    out.total = static_cast<uint32_t>(total);
    return true;
}

bool parseUptime(std::string_view text, double& uptime_s) {
    auto tokens = splitWhitespace(text.substr(0, text.find('\n')));
    return !tokens.empty() && toDouble(tokens[0], uptime_s) && uptime_s >= 0;
}

bool parsePressure(std::string_view text, Pressure& out) {
    out = Pressure{};
    bool ok = true;
    forEachLine(text, [&](std::string_view line) {
        if (!ok) return;
        auto tokens = splitWhitespace(line);
        if (tokens.empty()) return;
        if (tokens.size() != 5 || (tokens[0] != "some" && tokens[0] != "full")) {
            ok = false;
            return;
        }
        PressureLine p;
        if (!keyedDouble(tokens[1], "avg10", p.avg10) ||
            !keyedDouble(tokens[2], "avg60", p.avg60) ||
            !keyedDouble(tokens[3], "avg300", p.avg300) ||
            !keyedU64(tokens[4], "total", p.total_us)) {
            ok = false;
            return;
        }
        (tokens[0] == "some" ? out.some : out.full) = p;
    });
    return ok && out.some.has_value();
}

bool parsePidStat(std::string_view text, ProcessStat& out) {
    size_t open = text.find('(');
    size_t close = text.rfind(')');
    if (open == std::string_view::npos || close == std::string_view::npos || close < open)
        return false;
    int64_t pid = 0;
    auto pidTokens = splitWhitespace(text.substr(0, open));
    if (pidTokens.size() != 1 || !toI64(pidTokens[0], pid) || pid <= 0) return false;
    out.pid = static_cast<int>(pid);
    out.comm = std::string(text.substr(open + 1, close - open - 1));

    // tokens[k] is stat field (3 + k), see proc(5).
    auto tokens = splitWhitespace(text.substr(close + 1, text.find('\n', close) - close - 1));
    if (tokens.size() < 22 || tokens[0].size() != 1) return false;
    out.state = tokens[0][0];
    return toU64(tokens[11], out.utime) && toU64(tokens[12], out.stime) &&
           toI64(tokens[17], out.num_threads) && toU64(tokens[19], out.starttime) &&
           toI64(tokens[21], out.rss_pages);
}

}  // namespace edgeagent::resource
