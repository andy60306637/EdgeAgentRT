#include "edgeagent/resource/snapshot.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <map>

#include "edgeagent/json_writer.hpp"

namespace edgeagent::resource {
namespace {

constexpr size_t kMaxFileBytes = 1 << 20;

Status statusFromErrno(int err) {
    switch (err) {
        case ENOENT:
        case ENOTDIR:
        case EOPNOTSUPP:  // e.g. /proc/pressure/* with psi=0 on the kernel command line
            return Status::kUnsupported;
        case EACCES:
        case EPERM:
            return Status::kPermissionDenied;
        default:
            return Status::kIoError;
    }
}

// procfs files report st_size 0, so read until EOF.
Status readFile(const std::string& path, std::string& out, int* errOut = nullptr) {
    out.clear();
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errOut) *errOut = errno;
        return statusFromErrno(errno);
    }
    char buf[4096];
    Status status = Status::kOk;
    for (;;) {
        ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errOut) *errOut = errno;
            status = statusFromErrno(errno);
            break;
        }
        if (n == 0) break;
        out.append(buf, static_cast<size_t>(n));
        if (out.size() > kMaxFileBytes) {
            status = Status::kIoError;
            break;
        }
    }
    ::close(fd);
    return status;
}

template <typename T, typename Parser>
Field<T> readParsed(const std::string& path, Parser parse) {
    Field<T> field;
    std::string text;
    field.status = readFile(path, text);
    if (field.ok() && !parse(text, field.value)) field.status = Status::kParseError;
    return field;
}

bool isPidName(const char* name) {
    if (*name == '\0') return false;
    for (const char* p = name; *p; ++p)
        if (*p < '0' || *p > '9') return false;
    return true;
}

uint64_t sat(uint64_t after, uint64_t before) { return after >= before ? after - before : 0; }

double pct(double part, double whole) {
    double v = whole > 0 ? part * 100.0 / whole : 0.0;
    return std::clamp(v, 0.0, 100.0);
}

const CpuTimes* findCpu(const std::vector<CpuTimes>& cpus, int index) {
    for (const auto& c : cpus)
        if (c.cpu == index) return &c;
    return nullptr;
}

Field<CpuSummary> computeCpu(const Sample& before, const Sample& after) {
    Field<CpuSummary> out;
    if (!after.cpu.ok() || !before.cpu.ok()) {
        out.status = after.cpu.ok() ? before.cpu.status : after.cpu.status;
        return out;
    }
    const CpuTimes* a = findCpu(after.cpu.value, -1);
    const CpuTimes* b = findCpu(before.cpu.value, -1);
    if (a == nullptr || b == nullptr) {
        out.status = Status::kParseError;
        return out;
    }
    if (a->total() <= b->total()) {
        out.status = Status::kStale;
        return out;
    }
    CpuSummary& s = out.value;
    for (const auto& c : after.cpu.value)
        if (c.cpu >= 0) ++s.online;
    if (s.online == 0) {
        out.status = Status::kParseError;
        return out;
    }
    double dTotal = static_cast<double>(a->total() - b->total());
    double dIdle = static_cast<double>(sat(a->idleAll(), b->idleAll()));
    s.busy_pct = pct(dTotal - std::min(dIdle, dTotal), dTotal);
    s.iowait_pct = pct(static_cast<double>(sat(a->iowait, b->iowait)), dTotal);
    s.ticks_per_cpu = dTotal / s.online;

    for (const auto& ca : after.cpu.value) {
        if (ca.cpu < 0) continue;
        const CpuTimes* cb = findCpu(before.cpu.value, ca.cpu);
        if (cb == nullptr || ca.total() <= cb->total()) continue;  // hot-plugged or idle-stuck
        double t = static_cast<double>(ca.total() - cb->total());
        double i = static_cast<double>(sat(ca.idleAll(), cb->idleAll()));
        s.per_cpu.push_back({ca.cpu, pct(t - std::min(i, t), t),
                             pct(static_cast<double>(sat(ca.iowait, cb->iowait)), t)});
    }
    out.status = Status::kOk;
    return out;
}

Field<ProcessSummary> computeProcesses(const Sample& before, const Sample& after,
                                       const Field<CpuSummary>& cpu, size_t topN) {
    Field<ProcessSummary> out;
    if (!after.processes.ok() || !before.processes.ok()) {
        out.status = after.processes.ok() ? before.processes.status : after.processes.status;
        return out;
    }
    if (!cpu.ok()) {  // no elapsed-time basis for per-process CPU
        out.status = cpu.status;
        return out;
    }
    std::map<int, const ProcessStat*> prev;
    for (const auto& p : before.processes.value) prev[p.pid] = &p;

    ProcessSummary& s = out.value;
    s.count = static_cast<uint32_t>(after.processes.value.size());
    s.vanished = after.processes_vanished;
    const double ticks = cpu.value.ticks_per_cpu;
    const uint64_t pageKb = static_cast<uint64_t>(std::max<int64_t>(after.clock.page_size, 0)) / 1024;
    for (const auto& p : after.processes.value) {
        auto it = prev.find(p.pid);
        if (it == prev.end() || it->second->starttime != p.starttime ||
            p.cpuTicks() < it->second->cpuTicks()) {
            ++s.new_count;
            continue;
        }
        ProcessUsage u;
        u.pid = p.pid;
        u.comm = p.comm;
        u.state = p.state;
        const auto delta = static_cast<double>(p.cpuTicks() - it->second->cpuTicks());
        u.cpu_pct_core = ticks > 0 ? delta * 100.0 / ticks : 0.0;
        u.cpu_pct_system = u.cpu_pct_core / cpu.value.online;
        u.rss_kb = static_cast<uint64_t>(std::max<int64_t>(p.rss_pages, 0)) * pageKb;
        u.threads = p.num_threads;
        u.starttime_ticks = p.starttime;
        s.top.push_back(std::move(u));
    }
    std::sort(s.top.begin(), s.top.end(), [](const ProcessUsage& x, const ProcessUsage& y) {
        if (x.cpu_pct_core != y.cpu_pct_core) return x.cpu_pct_core > y.cpu_pct_core;
        if (x.rss_kb != y.rss_kb) return x.rss_kb > y.rss_kb;
        return x.pid < y.pid;
    });
    if (s.top.size() > topN) s.top.resize(topN);
    out.status = Status::kOk;
    return out;
}

std::string isoUtc(int64_t realtimeMs) {
    time_t secs = static_cast<time_t>(realtimeMs / 1000);
    int ms = static_cast<int>(realtimeMs % 1000);
    if (ms < 0) {
        ms += 1000;
        --secs;
    }
    struct tm tmv {};
    gmtime_r(&secs, &tmv);
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", tmv.tm_year + 1900,
                  tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec, ms);
    return buf;
}

void optionalKb(JsonWriter& w, const char* key, const std::optional<uint64_t>& v) {
    w.key(key);
    if (v) w.unsignedInteger(*v);
    else w.null();
}

void pressureLine(JsonWriter& w, const char* key, const std::optional<PressureLine>& p) {
    w.key(key);
    if (!p) {
        w.null();
        return;
    }
    w.beginObject();
    w.key("avg10").fixed(p->avg10);
    w.key("avg60").fixed(p->avg60);
    w.key("avg300").fixed(p->avg300);
    w.key("total_us").unsignedInteger(p->total_us);
    w.endObject();
}

void pressure(JsonWriter& w, const char* key, const Field<Pressure>& p) {
    w.key(key).beginObject();
    w.key("status").string(statusName(p.status));
    if (p.ok()) {
        pressureLine(w, "some", p.value.some);
        pressureLine(w, "full", p.value.full);
    }
    w.endObject();
}

}  // namespace

const char* statusName(Status status) {
    switch (status) {
        case Status::kOk: return "ok";
        case Status::kUnsupported: return "unsupported";
        case Status::kPermissionDenied: return "permission_denied";
        case Status::kParseError: return "parse_error";
        case Status::kIoError: return "io_error";
        case Status::kStale: return "stale";
    }
    return "io_error";
}

SampleClock systemClock() {
    SampleClock c;
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    c.monotonic_ns = static_cast<int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
    clock_gettime(CLOCK_REALTIME, &ts);
    c.realtime_ms = static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1'000'000;
    long page = sysconf(_SC_PAGESIZE);
    if (page > 0) c.page_size = page;
    return c;
}

bool loadSampleClock(const std::string& path, SampleClock& out) {
    std::ifstream in(path);
    if (!in) return false;
    bool mono = false, real = false, page = false;
    std::string line;
    while (std::getline(in, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        long long value = 0;
        try {
            value = std::stoll(line.substr(eq + 1));
        } catch (...) {
            return false;
        }
        if (key == "monotonic_ns") out.monotonic_ns = value, mono = true;
        else if (key == "realtime_ms") out.realtime_ms = value, real = true;
        else if (key == "page_size") out.page_size = value, page = true;
    }
    return mono && real && page && out.page_size > 0;
}

ProcfsReader::ProcfsReader(std::string procRoot, bool processes) : root_(std::move(procRoot)), processes_(processes) {}

Sample ProcfsReader::read(const SampleClock& clock) const {
    Sample s;
    s.clock = clock;
    s.cpu = readParsed<std::vector<CpuTimes>>(root_ + "/stat", parseProcStat);
    s.memory = readParsed<MemInfo>(root_ + "/meminfo", parseMeminfo);
    s.load = readParsed<LoadAvg>(root_ + "/loadavg", parseLoadavg);
    s.uptime_s = readParsed<double>(root_ + "/uptime", parseUptime);
    s.pressure_cpu = readParsed<Pressure>(root_ + "/pressure/cpu", parsePressure);
    s.pressure_memory = readParsed<Pressure>(root_ + "/pressure/memory", parsePressure);
    s.pressure_io = readParsed<Pressure>(root_ + "/pressure/io", parsePressure);
    if (!processes_) return s;  // processes stays kUnsupported

    DIR* dir = ::opendir(root_.c_str());
    if (dir == nullptr) {
        s.processes.status = statusFromErrno(errno);
        return s;
    }
    std::string text;
    while (struct dirent* e = ::readdir(dir)) {
        if (!isPidName(e->d_name)) continue;
        int err = 0;
        Status st = readFile(root_ + "/" + e->d_name + "/stat", text, &err);
        if (st != Status::kOk) {
            // Exited between readdir and open: a normal race, counted, not an error.
            ++s.processes_vanished;
            continue;
        }
        ProcessStat p;
        if (parsePidStat(text, p)) s.processes.value.push_back(std::move(p));
        else ++s.processes_vanished;
    }
    ::closedir(dir);
    std::sort(s.processes.value.begin(), s.processes.value.end(),
              [](const ProcessStat& a, const ProcessStat& b) { return a.pid < b.pid; });
    s.processes.status = Status::kOk;
    return s;
}

SystemSnapshot computeSnapshot(const Sample& before, const Sample& after,
                               const SnapshotOptions& options) {
    SystemSnapshot snap;
    snap.monotonic_ms = after.clock.monotonic_ns / 1'000'000;
    snap.realtime_ms = after.clock.realtime_ms;
    snap.interval_ms = (after.clock.monotonic_ns - before.clock.monotonic_ns) / 1'000'000;
    snap.cpu = computeCpu(before, after);
    snap.memory = after.memory;
    snap.load = after.load;
    snap.uptime_s = after.uptime_s;
    snap.pressure_cpu = after.pressure_cpu;
    snap.pressure_memory = after.pressure_memory;
    snap.pressure_io = after.pressure_io;
    snap.processes = computeProcesses(before, after, snap.cpu, options.top_n);
    return snap;
}

std::string toJson(const SystemSnapshot& snap) {
    JsonWriter w;
    w.beginObject();
    w.key("version").integer(1);
    w.key("kind").string("system_snapshot");
    w.key("observed_at").string(isoUtc(snap.realtime_ms));
    w.key("monotonic_ms").integer(snap.monotonic_ms);
    w.key("interval_ms").integer(snap.interval_ms);

    w.key("cpu").beginObject();
    w.key("status").string(statusName(snap.cpu.status));
    if (snap.cpu.ok()) {
        const CpuSummary& c = snap.cpu.value;
        w.key("online").unsignedInteger(c.online);
        w.key("busy_pct").fixed(c.busy_pct);
        w.key("iowait_pct").fixed(c.iowait_pct);
        w.key("per_cpu").beginArray();
        for (const auto& u : c.per_cpu) {
            w.beginObject();
            w.key("cpu").integer(u.cpu);
            w.key("busy_pct").fixed(u.busy_pct);
            w.key("iowait_pct").fixed(u.iowait_pct);
            w.endObject();
        }
        w.endArray();
    }
    w.endObject();

    w.key("memory").beginObject();
    w.key("status").string(statusName(snap.memory.status));
    if (snap.memory.ok()) {
        const MemInfo& m = snap.memory.value;
        optionalKb(w, "total_kb", m.total_kb);
        optionalKb(w, "available_kb", m.available_kb);
        std::optional<uint64_t> used;
        if (m.total_kb && m.available_kb) used = sat(*m.total_kb, *m.available_kb);
        optionalKb(w, "used_kb", used);
        optionalKb(w, "free_kb", m.free_kb);
        optionalKb(w, "buffers_kb", m.buffers_kb);
        optionalKb(w, "cached_kb", m.cached_kb);
        optionalKb(w, "shmem_kb", m.shmem_kb);
        optionalKb(w, "swap_total_kb", m.swap_total_kb);
        optionalKb(w, "swap_free_kb", m.swap_free_kb);
    }
    w.endObject();

    w.key("load").beginObject();
    w.key("status").string(statusName(snap.load.status));
    if (snap.load.ok()) {
        w.key("load1").fixed(snap.load.value.load1);
        w.key("load5").fixed(snap.load.value.load5);
        w.key("load15").fixed(snap.load.value.load15);
        w.key("runnable").unsignedInteger(snap.load.value.running);
        w.key("entities").unsignedInteger(snap.load.value.total);
    }
    w.endObject();

    w.key("uptime").beginObject();
    w.key("status").string(statusName(snap.uptime_s.status));
    if (snap.uptime_s.ok()) w.key("seconds").fixed(snap.uptime_s.value);
    w.endObject();

    w.key("pressure").beginObject();
    pressure(w, "cpu", snap.pressure_cpu);
    pressure(w, "memory", snap.pressure_memory);
    pressure(w, "io", snap.pressure_io);
    w.endObject();

    w.key("processes").beginObject();
    w.key("status").string(statusName(snap.processes.status));
    if (snap.processes.ok()) {
        const ProcessSummary& p = snap.processes.value;
        w.key("count").unsignedInteger(p.count);
        w.key("new").unsignedInteger(p.new_count);
        w.key("vanished").unsignedInteger(p.vanished);
        w.key("top").beginArray();
        for (const auto& u : p.top) {
            w.beginObject();
            w.key("pid").integer(u.pid);
            w.key("comm").string(u.comm);
            w.key("state").string(std::string(1, u.state));
            w.key("cpu_pct_core").fixed(u.cpu_pct_core);
            w.key("cpu_pct_system").fixed(u.cpu_pct_system);
            w.key("rss_kb").unsignedInteger(u.rss_kb);
            w.key("threads").integer(u.threads);
            w.endObject();
        }
        w.endArray();
    }
    w.endObject();

    w.endObject();
    return w.str();
}

}  // namespace edgeagent::resource
