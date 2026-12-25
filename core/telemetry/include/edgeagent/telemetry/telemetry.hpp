#pragma once

// Telemetry recorder (S1 of the telemetry encoder, docs/design/telemetry-format.md). Off unless agentd is
// started with --telemetry-dir. It stores raw counters by name; rates and the tensor are made offline.
//
// One JSON object per line, "k" says which kind:
//   h  first line of a file: format, boot, step, the meaning of the arrays below
//   u  once per file: every loaded service's state, start time and its Requires/Wants/After among services
//   s  one step: system counters and, per service cgroup, CPU, memory, tasks, stall times
//   l  one step's log lines per unit: count, warnings, template ids with counts; service state changes
//   j  the journal was read for [from, to): without it a step has no log record because nothing was read,
//      with it because nothing was written
// null: not measured. Never a zero in its place. Template ids are hashes: no log text is stored.
// Instance names (sshd@1.2.3.4.service) are cut to their template unit (sshd@.service): they carry addresses.

#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "edgeagent/json.hpp"

namespace edgeagent::telemetry {

struct Roots {
    std::string proc = "/proc";
    std::string sys = "/sys";
};

Json headerRecord(const std::string& boot, int64_t wallMs, int64_t monoMs, int64_t stepMs);
Json sampleRecord(const Roots& roots, int64_t monoMs);
// From `systemctl show` of unitArgv().
std::vector<std::string> unitArgv(const std::string& systemctl);
Json unitRecord(const std::string& showOutput, int64_t monoMs);

std::string unitName(const std::string& unit);
std::string templateId(const std::string& message);

// Journal JSON lines into per-step counts.
class LogCounts {
public:
    explicit LogCounts(int64_t stepMs) : step_(stepMs) {}
    // Returns the entries read and remembers the last cursor. `count` false: only the cursor.
    size_t ingest(const std::string& jsonLines, bool count = true);
    // The records of the steps that ended at or before monoMs, oldest first; they are forgotten.
    std::vector<Json> take(int64_t monoMs);
    const std::string& cursor() const { return cursor_; }
    int64_t lastMs() const { return lastMs_; }  // time of the last entry read (0: none)

private:
    struct Unit {
        int64_t lines = 0;
        int64_t warnings = 0;  // priority warning or worse
        std::map<std::string, int64_t> templates;
        std::map<std::string, int64_t> states;
    };
    static constexpr size_t kMaxTemplates = 64;  // per unit and step; the rest is counted as "*"
    int64_t step_;
    std::string cursor_;
    int64_t lastMs_ = 0;
    std::map<int64_t, std::map<std::string, Unit>> steps_;
};

// Appends lines to files in `dir`, a new one every fileBytes, and removes the oldest over maxBytes.
class Writer {
public:
    Writer(std::string dir, int64_t maxBytes, int64_t fileBytes = 8 << 20);
    ~Writer();
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;
    // True when the next write() starts a file: its first lines are the caller's h and u records.
    bool needsHeader() const { return file_ == nullptr; }
    // Opens a new file when none is open. False with `error` on failure; the line is lost.
    bool write(const Json& record, int64_t wallMs, std::string& error);
    bool flush(std::string& error);
    const std::string& path() const { return path_; }

private:
    void close();
    void prune();
    std::string dir_;
    int64_t maxBytes_;
    int64_t fileBytes_;
    std::string path_;
    std::FILE* file_ = nullptr;
    int64_t written_ = 0;
};

}  // namespace edgeagent::telemetry
