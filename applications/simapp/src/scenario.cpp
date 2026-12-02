#include "simapp/scenario.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <sstream>

namespace simapp {

namespace {

const std::set<std::string> kStages = {"config", "storage", "device", "network", "time",
                                       "tls",    "listen",  "peer",   "ready"};

bool toInt(const std::string& v, long lo, long hi, int& out) {
    if (v.empty()) return false;
    char* end = nullptr;
    errno = 0;
    const long n = std::strtol(v.c_str(), &end, 10);
    if (errno || !end || *end || n < lo || n > hi) return false;
    out = static_cast<int>(n);
    return true;
}

}  // namespace

const char* faultKindName(FaultKind k) {
    switch (k) {
        case FaultKind::Crash: return "crash";
        case FaultKind::Slow: return "slow";
        case FaultKind::Leak: return "leak";
        case FaultKind::Mislead: return "mislead";
        case FaultKind::Hang: return "hang";
    }
    return "?";
}

ScenarioResult parseScenario(const std::string& text) {
    ScenarioResult r;
    std::istringstream in(text);
    std::string line;
    int lineNo = 0;
    auto fail = [&](const std::string& what) {
        r.error = "line " + std::to_string(lineNo) + ": " + what;
        r.faults.clear();
        return r;
    };
    while (std::getline(in, line)) {
        ++lineNo;
        const auto hash = line.find('#');
        if (hash != std::string::npos) line.erase(hash);
        std::istringstream words(line);
        std::string kind;
        if (!(words >> kind)) continue;
        std::map<std::string, std::string> kv;
        std::string w;
        while (words >> w) {
            const auto eq = w.find('=');
            if (eq == std::string::npos || eq == 0) return fail("expected key=value, got '" + w + "'");
            if (!kv.emplace(w.substr(0, eq), w.substr(eq + 1)).second) return fail("duplicate key in '" + w + "'");
        }
        auto take = [&kv](const char* key, std::string& out) {
            const auto it = kv.find(key);
            if (it == kv.end()) return false;
            out = it->second;
            kv.erase(it);
            return true;
        };
        auto takeInt = [&](const char* key, long lo, long hi, int& out) {
            std::string v;
            return take(key, v) && toInt(v, lo, hi, out);
        };

        Fault f;
        f.text = line;
        while (!f.text.empty() && (f.text.back() == ' ' || f.text.back() == '\t' || f.text.back() == '\r'))
            f.text.pop_back();
        if (kind == "crash") {
            f.kind = FaultKind::Crash;
            if (!take("stage", f.stage) || !kStages.count(f.stage)) return fail("crash needs stage=<init stage>");
            std::string exitCode;
            if (take("exit", exitCode)) {
                if (!toInt(exitCode, 1, 125, f.exitCode)) return fail("exit must be 1..125");
                f.signal = "exit";
            } else if (!take("signal", f.signal) || (f.signal != "abrt" && f.signal != "segv" && f.signal != "kill")) {
                return fail("crash needs signal=abrt|segv|kill or exit=CODE");
            }
        } else if (kind == "slow") {
            f.kind = FaultKind::Slow;
            if (!take("stage", f.stage) || !kStages.count(f.stage)) return fail("slow needs stage=<init stage>");
            if (!takeInt("delay_ms", 1, 600000, f.delayMs)) return fail("slow needs delay_ms=1..600000");
        } else if (kind == "leak") {
            f.kind = FaultKind::Leak;
            if (!takeInt("after_s", 0, 86400, f.afterS)) return fail("leak needs after_s");
            if (!takeInt("rate_mib_s", 1, 256, f.rateMibS)) return fail("leak needs rate_mib_s=1..256");
            if (!takeInt("max_mib", 1, 4096, f.maxMib)) return fail("leak needs max_mib=1..4096");
        } else if (kind == "mislead") {
            f.kind = FaultKind::Mislead;
            if (!takeInt("after_s", 0, 86400, f.afterS)) return fail("mislead needs after_s");
            if (!take("area", f.area) || (f.area != "network" && f.area != "video" && f.area != "storage"))
                return fail("mislead needs area=network|video|storage");
        } else if (kind == "hang") {
            f.kind = FaultKind::Hang;
            if (!take("thread", f.thread) || (f.thread != "video" && f.thread != "net" && f.thread != "health"))
                return fail("hang needs thread=video|net|health");
            if (!takeInt("after_s", 0, 86400, f.afterS)) return fail("hang needs after_s");
        } else {
            return fail("unknown fault '" + kind + "'");
        }
        if (!kv.empty()) return fail("unknown key '" + kv.begin()->first + "' for " + kind);
        r.faults.push_back(f);
    }
    r.ok = true;
    return r;
}

bool scenarioFileTrusted(uid_t owner, mode_t mode, uid_t trustedUid, std::string& why) {
    if (!S_ISREG(mode)) {
        why = "not a regular file";
        return false;
    }
    if (owner != trustedUid) {
        why = "owned by uid " + std::to_string(owner) + ", not " + std::to_string(trustedUid);
        return false;
    }
    if (mode & (S_IWGRP | S_IWOTH)) {
        why = "writable by group or others";
        return false;
    }
    return true;
}

ScenarioResult loadScenario(const std::string& path, uid_t trustedUid) {
    ScenarioResult r;
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        if (errno == ENOENT) {
            r.ok = true;  // no scenario: a normal run
            return r;
        }
        r.error = std::string("cannot open: ") + std::strerror(errno);
        return r;
    }
    struct stat st {};
    std::string why;
    if (fstat(fd, &st) != 0 || !scenarioFileTrusted(st.st_uid, st.st_mode, trustedUid, why)) {
        close(fd);
        r.error = "refused: " + (why.empty() ? std::string("cannot stat") : why);
        return r;
    }
    std::string text;
    char buf[4096];
    for (;;) {
        const ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        text.append(buf, static_cast<size_t>(n));
        if (text.size() > 64 * 1024) {
            close(fd);
            r.error = "refused: larger than 64 KiB";
            return r;
        }
    }
    close(fd);
    return parseScenario(text);
}

}  // namespace simapp
