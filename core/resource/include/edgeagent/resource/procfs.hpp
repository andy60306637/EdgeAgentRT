#pragma once

// Pure parsers for Linux procfs text. No I/O here: callers pass file contents,
// which keeps every parser testable with fixtures and independent of the host.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace edgeagent::resource {

// One "cpu"/"cpuN" line of /proc/stat, in USER_HZ ticks.
// guest/guest_nice are already included in user/nice by the kernel.
struct CpuTimes {
    int cpu = -1;  // -1 for the aggregate "cpu" line
    uint64_t user = 0;
    uint64_t nice = 0;
    uint64_t system = 0;
    uint64_t idle = 0;
    uint64_t iowait = 0;
    uint64_t irq = 0;
    uint64_t softirq = 0;
    uint64_t steal = 0;

    uint64_t total() const { return user + nice + system + idle + iowait + irq + softirq + steal; }
    uint64_t idleAll() const { return idle + iowait; }
};

// /proc/meminfo fields we use. A field missing from the file stays empty:
// it is reported as unknown, never as zero.
struct MemInfo {
    std::optional<uint64_t> total_kb;
    std::optional<uint64_t> free_kb;
    std::optional<uint64_t> available_kb;
    std::optional<uint64_t> buffers_kb;
    std::optional<uint64_t> cached_kb;
    std::optional<uint64_t> shmem_kb;
    std::optional<uint64_t> swap_total_kb;
    std::optional<uint64_t> swap_free_kb;
};

struct LoadAvg {
    double load1 = 0;
    double load5 = 0;
    double load15 = 0;
    uint32_t running = 0;  // runnable scheduling entities
    uint32_t total = 0;    // existing scheduling entities
};

struct PressureLine {
    double avg10 = 0;
    double avg60 = 0;
    double avg300 = 0;
    uint64_t total_us = 0;
};

// /proc/pressure/{cpu,memory,io}. "full" is absent for cpu on older kernels.
struct Pressure {
    std::optional<PressureLine> some;
    std::optional<PressureLine> full;
};

// Fields of /proc/<pid>/stat that the snapshot uses.
struct ProcessStat {
    int pid = 0;
    std::string comm;
    char state = '?';
    uint64_t utime = 0;      // ticks
    uint64_t stime = 0;      // ticks
    int64_t num_threads = 0;
    uint64_t starttime = 0;  // ticks after boot; with pid, identifies a process
    int64_t rss_pages = 0;

    uint64_t cpuTicks() const { return utime + stime; }
};

// Each parser returns false on malformed input and leaves `out` unspecified.
bool parseProcStat(std::string_view text, std::vector<CpuTimes>& out);
bool parseMeminfo(std::string_view text, MemInfo& out);
bool parseLoadavg(std::string_view text, LoadAvg& out);
bool parseUptime(std::string_view text, double& uptime_s);
bool parsePressure(std::string_view text, Pressure& out);
// comm may contain spaces and ')' - the last ')' ends it.
bool parsePidStat(std::string_view text, ProcessStat& out);

}  // namespace edgeagent::resource
