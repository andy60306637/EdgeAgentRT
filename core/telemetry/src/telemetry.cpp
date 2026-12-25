#include "edgeagent/telemetry/telemetry.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <set>
#include <sstream>
#include <utility>

#include "edgeagent/logbase/logbase.hpp"
#include "edgeagent/tools/registry.hpp"
#include "edgeagent/version.hpp"

namespace edgeagent::telemetry {

namespace {

constexpr size_t kMaxFile = 256 * 1024;
constexpr size_t kMaxMessage = 1000;  // for the template id; agentd's own records are long

// The whole file, or nothing: absent, not permitted, or an error while reading (a thermal zone that is
// powered off answers EAGAIN).
std::optional<std::string> readFile(const std::string& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return std::nullopt;
    std::string out;
    char buf[4096];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            ::close(fd);
            return std::nullopt;
        }
        if (n == 0 || out.size() > kMaxFile) break;
        out.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);
    return out;
}

std::vector<std::string> listDir(const std::string& path) {
    std::vector<std::string> out;
    DIR* d = opendir(path.c_str());
    if (!d) return out;
    while (const dirent* e = readdir(d))
        if (e->d_name[0] != '.') out.emplace_back(e->d_name);
    closedir(d);
    std::sort(out.begin(), out.end());
    return out;
}

std::optional<int64_t> toInt(const std::string& s) {
    if (s.empty()) return std::nullopt;
    char* end = nullptr;
    errno = 0;
    const long long v = std::strtoll(s.c_str(), &end, 10);
    if (errno != 0 || end == s.c_str() || (*end != '\0' && *end != '\n')) return std::nullopt;
    return v;
}

Json num(const std::optional<int64_t>& v) { return v ? Json::integer(*v) : Json(); }

std::vector<std::string> words(const std::string& line) {
    std::istringstream in(line);
    std::vector<std::string> out;
    for (std::string w; in >> w;) out.push_back(std::move(w));
    return out;
}

std::vector<std::string> lines(const std::string& text) {
    std::vector<std::string> out;
    std::istringstream in(text);
    for (std::string l; std::getline(in, l);) out.push_back(std::move(l));
    return out;
}

// "key value" lines (a ':' after the key is dropped).
std::map<std::string, int64_t> pairs(const std::optional<std::string>& text) {
    std::map<std::string, int64_t> out;
    if (!text) return out;
    for (const std::string& l : lines(*text)) {
        auto w = words(l);
        if (w.size() < 2) continue;
        if (w[0].back() == ':') w[0].pop_back();
        if (const auto v = toInt(w[1])) out[w[0]] = *v;
    }
    return out;
}

Json value(const std::map<std::string, int64_t>& m, const char* key) {
    const auto it = m.find(key);
    return it == m.end() ? Json() : Json::integer(it->second);
}

// total= of the "some" line, in microseconds.
Json stallUs(const std::string& path) {
    const auto text = readFile(path);
    if (!text || text->rfind("some ", 0) != 0) return Json();
    const size_t t = text->find("total=");
    if (t == std::string::npos) return Json();
    const size_t e = text->find('\n', t);
    return num(toInt(text->substr(t + 6, e == std::string::npos ? e : e - t - 6)));
}

Json stalls(const std::string& prefix, const char* suffix) {
    Json a = Json::array();
    for (const char* k : {"cpu", "memory", "io"}) a.push(stallUs(prefix + k + suffix));
    return a;
}

bool endsWith(const std::string& s, const std::string& end) {
    return s.size() >= end.size() && s.compare(s.size() - end.size(), end.size(), end) == 0;
}

// systemd's own messages about a unit, by their stable message ids (systemd's sd-messages.h).
const char* stateChange(const std::string& id) {
    static const std::map<std::string, const char*> kIds = {
        {"7d4958e842da4a758f6c1cdc7b36dcc5", "starting"},  {"39f53479d3a045ac8e11786248231fbf", "started"},
        {"de5b426a63be47a7b6ac3eaac82e2f6f", "stopping"},  {"9d1aaa27d60140bd96365438aad20286", "stopped"},
        {"be02cf6855d2428ba40df7e9d022f03d", "not_started"}, {"d9b373ed55a64feb8242e02dbe79a49c", "failed"},
        {"5eb03494b6584870a536b337290809b3", "restart"},
    };
    const auto it = kIds.find(id);
    return it == kIds.end() ? nullptr : it->second;
}

}  // namespace

std::string unitName(const std::string& unit) {
    const size_t at = unit.find('@');
    const size_t dot = unit.rfind('.');
    if (at == std::string::npos || dot == std::string::npos || dot < at) return unit;
    return unit.substr(0, at + 1) + unit.substr(dot);
}

std::string templateId(const std::string& message) {
    const std::string t = logbase::normalize(message.substr(0, kMaxMessage)).tmpl;
    uint64_t h = 1469598103934665603ULL;  // FNV-1a
    for (const char c : t) h = (h ^ static_cast<unsigned char>(c)) * 1099511628211ULL;
    char buf[20];
    std::snprintf(buf, sizeof buf, "%012llx", static_cast<unsigned long long>(h & 0xffffffffffffULL));
    return buf;
}

Json headerRecord(const std::string& boot, int64_t wallMs, int64_t monoMs, int64_t stepMs) {
    auto names = [](std::initializer_list<const char*> l) {
        Json a = Json::array();
        for (const char* n : l) a.push(Json::string(n));
        return a;
    };
    return Json::object()
        .set("k", Json::string("h"))
        .set("format", Json::string("edgeagent-telemetry/0"))
        .set("agentd", Json::string(edgeagent::version()))
        .set("boot", Json::string(boot))
        .set("wall_ms", Json::integer(wallMs))
        .set("t", Json::integer(monoMs))
        .set("step_ms", Json::integer(stepMs))
        .set("cpu", names({"user", "nice", "system", "idle", "iowait", "irq", "softirq", "steal"}))
        .set("stall", names({"cpu_us", "memory_us", "io_us"}))
        .set("disk", names({"sectors_read", "sectors_written", "busy_ms"}))
        .set("net", names({"rx_bytes", "tx_bytes", "errors_and_drops"}))
        .set("svc", names({"usage_us", "system_us", "anon", "file", "majfault", "tasks", "stall_cpu_us", "stall_memory_us",
                           "stall_io_us"}));
}

Json sampleRecord(const Roots& roots, int64_t monoMs) {
    const std::string& p = roots.proc;
    Json r = Json::object();
    r.set("k", Json::string("s")).set("t", Json::integer(monoMs));

    Json cpu;
    if (const auto t = readFile(p + "/stat")) {
        const auto w = words(t->substr(0, t->find('\n')));
        if (w.size() >= 9 && w[0] == "cpu") {
            cpu = Json::array();
            for (size_t i = 1; i <= 8; ++i) cpu.push(num(toInt(w[i])));
        }
    }
    r.set("cpu", std::move(cpu));
    r.set("mem_available_kb", value(pairs(readFile(p + "/meminfo")), "MemAvailable"));
    r.set("stall", stalls(p + "/pressure/", ""));

    Json disk;
    if (const auto t = readFile(p + "/diskstats")) {
        disk = Json::object();
        for (const std::string& l : lines(*t)) {
            const auto w = words(l);
            // Whole disks only: partitions have no directory in /sys/block.
            if (w.size() < 13 || (w[2].rfind("nvme", 0) != 0 && w[2].rfind("mmcblk", 0) != 0 && w[2].rfind("sd", 0) != 0) ||
                ::access((roots.sys + "/block/" + w[2]).c_str(), F_OK) != 0)
                continue;
            disk.set(w[2], Json::array().push(num(toInt(w[5]))).push(num(toInt(w[9]))).push(num(toInt(w[12]))));
        }
    }
    r.set("disk", std::move(disk));

    Json net;
    if (const auto t = readFile(p + "/net/dev")) {
        net = Json::object();
        for (const std::string& l : lines(*t)) {
            const size_t c = l.find(':');
            if (c == std::string::npos) continue;
            const auto name = words(l.substr(0, c));
            const auto w = words(l.substr(c + 1));
            if (name.size() != 1 || name[0] == "lo" || w.size() < 12) continue;
            std::optional<int64_t> bad = 0;
            for (size_t i : {2u, 3u, 10u, 11u}) {
                const auto v = toInt(w[i]);
                bad = bad && v ? std::optional<int64_t>(*bad + *v) : std::nullopt;
            }
            net.set(name[0], Json::array().push(num(toInt(w[0]))).push(num(toInt(w[8]))).push(num(bad)));
        }
    }
    r.set("net", std::move(net));

    Json resets;
    if (const auto t = readFile(p + "/net/snmp")) {
        std::vector<std::string> keys;
        for (const std::string& l : lines(*t)) {
            if (l.rfind("Tcp:", 0) != 0) continue;
            const auto w = words(l);
            if (keys.empty()) {
                keys = w;
                continue;
            }
            for (size_t i = 0; i < keys.size() && i < w.size(); ++i)
                if (keys[i] == "OutRsts") resets = num(toInt(w[i]));
            break;
        }
    }
    r.set("tcp_resets", std::move(resets));

    std::optional<int64_t> hottest;
    const std::string thermal = roots.sys + "/class/thermal";
    for (const std::string& z : listDir(thermal)) {
        if (z.rfind("thermal_zone", 0) != 0) continue;
        const auto t = readFile(thermal + "/" + z + "/temp");
        const auto v = t ? toInt(*t) : std::nullopt;
        if (v && (!hottest || *v > *hottest)) hottest = v;
    }
    r.set("temp_mc", num(hottest));

    int64_t processes = 0;
    for (const std::string& n : listDir(p)) processes += n.find_first_not_of("0123456789") == std::string::npos;
    r.set("processes", processes > 0 ? Json::integer(processes) : Json());

    Json services = Json::object();
    const std::string slice = roots.sys + "/fs/cgroup/system.slice";
    for (const std::string& n : listDir(slice)) {
        if (!endsWith(n, ".service")) continue;
        const std::string d = slice + "/" + n;
        const auto use = pairs(readFile(d + "/cpu.stat"));
        if (use.empty()) continue;  // the service ended while we were reading
        const auto mem = pairs(readFile(d + "/memory.stat"));
        const auto tasks = readFile(d + "/pids.current");
        Json a = Json::array();
        a.push(value(use, "usage_usec")).push(value(use, "system_usec")).push(value(mem, "anon")).push(value(mem, "file"));
        a.push(value(mem, "pgmajfault")).push(num(tasks ? toInt(*tasks) : std::nullopt));
        for (const char* k : {"/cpu", "/memory", "/io"}) a.push(stallUs(d + k + ".pressure"));
        services.set(unitName(n), std::move(a));
    }
    return r.set("svc", std::move(services));
}

std::vector<std::string> unitArgv(const std::string& systemctl) {
    return {systemctl, "show", "--no-pager", "-p", "Id,ActiveState,SubState,NRestarts,ExecMainStartTimestampMonotonic,Requires,Wants,After",
            "*.service"};
}

Json unitRecord(const std::string& showOutput, int64_t monoMs) {
    const auto units = tools::parseSystemctlShow(showOutput);
    auto get = [](const std::map<std::string, std::string>& u, const char* k) {
        const auto it = u.find(k);
        return it == u.end() ? std::string() : it->second;
    };
    auto services = [](const std::string& list) {
        std::set<std::string> seen;
        Json a = Json::array();
        for (const std::string& w : words(list))
            if (endsWith(w, ".service") && seen.insert(unitName(w)).second) a.push(Json::string(unitName(w)));
        return a;
    };
    Json all = Json::object();
    for (const auto& u : units) {
        const std::string id = get(u, "Id");
        if (!endsWith(id, ".service")) continue;
        const auto startUs = toInt(get(u, "ExecMainStartTimestampMonotonic"));
        all.set(unitName(id), Json::object()
                                  .set("active", Json::string(get(u, "ActiveState")))
                                  .set("sub", Json::string(get(u, "SubState")))
                                  .set("restarts", num(toInt(get(u, "NRestarts"))))
                                  .set("start_ms", startUs && *startUs > 0 ? Json::integer(*startUs / 1000) : Json())
                                  .set("needs", services(get(u, "Requires") + " " + get(u, "Wants")))
                                  .set("after", services(get(u, "After"))));
    }
    return Json::object().set("k", Json::string("u")).set("t", Json::integer(monoMs)).set("units", std::move(all));
}

size_t LogCounts::ingest(const std::string& jsonLines, bool count) {
    size_t n = 0;
    std::istringstream in(jsonLines);
    for (std::string line; std::getline(in, line);) {
        if (line.empty()) continue;
        ++n;
        const auto p = parseJson(line);
        if (!p.ok) {  // too long for the parser: its cursor all the same, or it would be read again and again
            static const std::string kCursor = "\"__CURSOR\":\"";
            const size_t c = line.find(kCursor);
            const size_t e = c == std::string::npos ? c : line.find('"', c + kCursor.size());
            if (e != std::string::npos) cursor_ = line.substr(c + kCursor.size(), e - c - kCursor.size());
            continue;
        }
        if (const std::string* c = p.value.findString("__CURSOR")) cursor_ = *c;
        const std::string* mono = p.value.findString("__MONOTONIC_TIMESTAMP");
        const auto us = mono ? toInt(*mono) : std::nullopt;
        if (!us) continue;
        lastMs_ = *us / 1000;
        if (!count) continue;
        const int64_t step = *us / 1000 / step_ * step_;
        const std::string* pid = p.value.findString("_PID");
        const std::string* about = p.value.findString("UNIT");
        if (pid && *pid == "1" && about) {
            const std::string* id = p.value.findString("MESSAGE_ID");
            const char* st = id ? stateChange(*id) : nullptr;
            if (st && endsWith(*about, ".service")) ++steps_[step][unitName(*about)].states[st];
            continue;
        }
        const std::string* unit = p.value.findString("_SYSTEMD_UNIT");
        Unit& u = steps_[step][unit ? unitName(*unit) : std::string("-")];  // "-": kernel, or no unit
        ++u.lines;
        const std::string* prio = p.value.findString("PRIORITY");
        if (prio && prio->size() == 1 && (*prio)[0] <= '4') ++u.warnings;
        // A message that is not text arrives as an array of bytes.
        const std::string* msg = p.value.findString("MESSAGE");
        std::string t = msg ? templateId(*msg) : "*";
        if (u.templates.size() >= kMaxTemplates && !u.templates.count(t)) t = "*";
        ++u.templates[t];
    }
    return n;
}

std::vector<Json> LogCounts::take(int64_t monoMs) {
    std::vector<Json> out;
    while (!steps_.empty() && steps_.begin()->first + step_ <= monoMs) {
        Json units = Json::object();
        for (const auto& [name, u] : steps_.begin()->second) {
            Json one = Json::object();
            if (u.lines > 0) {
                Json t = Json::object();
                for (const auto& [id, c] : u.templates) t.set(id, Json::integer(c));
                one.set("n", Json::integer(u.lines)).set("w", Json::integer(u.warnings)).set("tmpl", std::move(t));
            }
            if (!u.states.empty()) {
                Json s = Json::object();
                for (const auto& [name2, c] : u.states) s.set(name2, Json::integer(c));
                one.set("state", std::move(s));
            }
            units.set(name, std::move(one));
        }
        out.push_back(Json::object().set("k", Json::string("l")).set("t", Json::integer(steps_.begin()->first)).set("units", std::move(units)));
        steps_.erase(steps_.begin());
    }
    return out;
}

Writer::Writer(std::string dir, int64_t maxBytes, int64_t fileBytes)
    : dir_(std::move(dir)), maxBytes_(maxBytes), fileBytes_(std::min(fileBytes, std::max<int64_t>(maxBytes / 4, 1))) {}

Writer::~Writer() { close(); }

void Writer::close() {
    if (file_) std::fclose(file_);
    file_ = nullptr;
}

bool Writer::write(const Json& record, int64_t wallMs, std::string& error) {
    if (!file_) {
        ::mkdir(dir_.c_str(), 0750);
        prune();
        // Never appends to an existing file: each starts with its own header.
        for (int i = 0; i < 100 && !file_; ++i) {
            char name[64];
            std::snprintf(name, sizeof name, "/telemetry-%013lld-%02d.jsonl", static_cast<long long>(wallMs), i);
            path_ = dir_ + name;
            const int fd = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0640);
            if (fd >= 0) file_ = ::fdopen(fd, "w");
            else if (errno != EEXIST) break;
        }
        if (!file_) {
            error = path_ + ": " + std::strerror(errno);
            return false;
        }
        written_ = 0;
    }
    const std::string line = record.dump() + "\n";
    if (std::fwrite(line.data(), 1, line.size(), file_) != line.size()) {
        error = path_ + ": " + std::strerror(errno);
        close();
        return false;
    }
    written_ += static_cast<int64_t>(line.size());
    return true;
}

bool Writer::flush(std::string& error) {
    if (!file_) return true;
    if (std::fflush(file_) != 0) {
        error = path_ + ": " + std::strerror(errno);
        close();
        return false;
    }
    if (written_ >= fileBytes_) close();
    return true;
}

// Leaves room for the file about to be written. By name, not by time: the names sort by the clock, and a clock
// that was wrong costs an old file early, never the open one.
void Writer::prune() {
    std::vector<std::pair<std::string, int64_t>> files;
    int64_t total = 0;
    for (const std::string& n : listDir(dir_)) {
        struct stat st{};
        if (n.rfind("telemetry-", 0) != 0 || !endsWith(n, ".jsonl") || ::stat((dir_ + "/" + n).c_str(), &st) != 0) continue;
        files.emplace_back(dir_ + "/" + n, st.st_size);
        total += st.st_size;
    }
    for (const auto& [path, size] : files) {
        if (total + fileBytes_ <= maxBytes_) break;
        if (::unlink(path.c_str()) == 0) total -= size;
    }
}

}  // namespace edgeagent::telemetry
