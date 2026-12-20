#pragma once

// System snapshot (plan §6 get_system_snapshot): two procfs samples -> counter
// deltas -> immutable SystemSnapshot -> deterministic JSON evidence.
//
// Rules (plan §6.3): CPU% comes from counter deltas; the normalisation basis is
// explicit in the field name; memory is judged by MemAvailable; anything
// unsupported / unreadable / stale is reported with a status and null values,
// never as a fabricated zero.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "edgeagent/resource/procfs.hpp"

namespace edgeagent::resource {

enum class Status {
    kOk,
    kUnsupported,       // interface absent on this kernel (e.g. no PSI)
    kPermissionDenied,
    kParseError,
    kIoError,
    kStale,             // no counter progress between samples
};
const char* statusName(Status status);

template <typename T>
struct Field {
    Status status = Status::kUnsupported;
    T value{};
    bool ok() const { return status == Status::kOk; }
};

// Clock values attached to a sample. Live samples use systemClock(); fixtures
// supply fixed values so replays are byte-identical.
struct SampleClock {
    int64_t monotonic_ns = 0;  // CLOCK_MONOTONIC: ordering and intervals
    int64_t realtime_ms = 0;   // CLOCK_REALTIME: reporting only
    int64_t page_size = 4096;  // bytes, for /proc/<pid>/stat rss
};
SampleClock systemClock();
// Reads "key=value" lines (monotonic_ns, realtime_ms, page_size); all required.
bool loadSampleClock(const std::string& path, SampleClock& out);

struct Sample {
    SampleClock clock;
    Field<std::vector<CpuTimes>> cpu;
    Field<MemInfo> memory;
    Field<LoadAvg> load;
    Field<double> uptime_s;
    Field<Pressure> pressure_cpu;
    Field<Pressure> pressure_memory;
    Field<Pressure> pressure_io;
    Field<std::vector<ProcessStat>> processes;  // sorted by pid
    uint32_t processes_vanished = 0;            // listed, but exited before stat was read
};

class ProcfsReader {
public:
    // processes = false leaves out the per-process stat files (one read per process, a few
    // hundred per sample; `processes` is then kUnsupported), for a caller that uses only the
    // system-wide counters: agentd's CPU and memory monitor, which samples every second.
    explicit ProcfsReader(std::string procRoot = "/proc", bool processes = true);
    Sample read(const SampleClock& clock) const;

private:
    std::string root_;
    bool processes_ = true;
};

struct CpuUsage {
    int cpu = 0;
    double busy_pct = 0;    // % of this one CPU
    double iowait_pct = 0;
};

struct CpuSummary {
    uint32_t online = 0;
    double busy_pct = 0;    // % of all online CPUs (0..100)
    double iowait_pct = 0;
    std::vector<CpuUsage> per_cpu;
    double ticks_per_cpu = 0;  // elapsed ticks per CPU over the interval
};

struct ProcessUsage {
    int pid = 0;
    std::string comm;
    char state = '?';
    double cpu_pct_core = 0;    // % of one CPU; >100 for multi-threaded processes
    double cpu_pct_system = 0;  // % of all online CPUs
    uint64_t rss_kb = 0;
    int64_t threads = 0;
    uint64_t starttime_ticks = 0;  // with pid: identifies the process instance
};

struct ProcessSummary {
    uint32_t count = 0;      // processes in the later sample
    uint32_t new_count = 0;  // started (or pid reused) during the interval: no delta
    uint32_t vanished = 0;
    std::vector<ProcessUsage> top;  // by cpu_pct_core desc, rss desc, pid asc
};

struct SystemSnapshot {
    int64_t monotonic_ms = 0;
    int64_t realtime_ms = 0;
    int64_t interval_ms = 0;
    Field<CpuSummary> cpu;
    Field<MemInfo> memory;
    Field<LoadAvg> load;
    Field<double> uptime_s;
    Field<Pressure> pressure_cpu;
    Field<Pressure> pressure_memory;
    Field<Pressure> pressure_io;
    Field<ProcessSummary> processes;
};

struct SnapshotOptions {
    size_t top_n = 5;
};

SystemSnapshot computeSnapshot(const Sample& before, const Sample& after,
                               const SnapshotOptions& options = {});

// Schema: schemas/evidence/system_snapshot.v1.schema.json
std::string toJson(const SystemSnapshot& snapshot);

}  // namespace edgeagent::resource
