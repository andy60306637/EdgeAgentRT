#pragma once

// Task history (T08; plan §4.3, L2 episodic; docs/design/history-store.md).
//
// One SQLite file in agentd's state directory, written only by the scheduler thread after each
// task: a row per task (what happened, what was concluded, by whom), its evidence list (tool,
// origin, status; the data stays in the report file) and its recovery actions. Reads: the report's
// "history" section (earlier tasks of the same event type and resource; shown to R&D, never given to
// the model) and `edgeagent-ctl history`.
//
// History is not on the critical path: a failed write is traced and the task's report is still
// written. The audit log (recovery) stays the record actions depend on.
//
// Retention: rows and report files older than maxAgeS go, then the oldest until each is under its
// size cap. Age is applied only while the system clock is synchronised: a clock that jumped forward
// (C1 B4) would otherwise make every row look old.

#include <cstdint>
#include <string>

#include "edgeagent/json.hpp"

struct sqlite3;

namespace edgeagent::history {

struct Limits {
    int64_t maxAgeS = 30LL * 86400;        // plan §4.3 test configuration: 30 days
    int64_t maxDbBytes = 100LL << 20;      // and 100 MiB
    int64_t maxReportBytes = 100LL << 20;  // the report files, separately
};

// The summary of one finished task, from the event and its report.
struct TaskRow {
    std::string taskId;
    int64_t atS = 0;  // wall clock when the task finished
    std::string eventType, source, resourceId, eventId;
    std::string outcome, diagnosisSource, fallbackReason;
    std::string category, side, confidence, cause;  // investigation assessment, or the first hypothesis
    int64_t durationMs = 0;
    std::string version;
};
TaskRow summarise(const Json& event, const Json& report, int64_t atS);

class Store {
public:
    Store() = default;
    ~Store();
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;

    // Opens (creating the file and schema if needed). readOnly: for edgeagent-ctl.
    bool open(const std::string& path, bool readOnly, std::string& error);
    bool isOpen() const { return db_ != nullptr; }

    // One task: its row, evidence and actions, in one transaction.
    bool record(const TaskRow& row, const Json& report, std::string& error);

    // Earlier tasks of the same event type and resource finished within windowS before atS, newest
    // first, at most `limit`: {"count": n, "window_s": w, "recent": [{task_id, at_s, outcome,
    // diagnosis_source, category, side, cause}]}.
    Json similar(const std::string& eventType, const std::string& resourceId, int64_t atS, int64_t windowS,
                 int limit) const;

    // The newest tasks, optionally of one resource or event type (edgeagent-ctl history).
    Json list(const std::string& resourceId, const std::string& eventType, int limit) const;

    // Retention; returns the number of tasks removed.
    int prune(int64_t nowS, bool clockTrusted, const Limits& limits, std::string& error);

    int64_t sizeBytes() const;

private:
    bool exec(const char* sql, std::string& error);
    sqlite3* db_ = nullptr;
};

// Report files (task-*.json) in dir: older than maxAgeS (only with a trusted clock), then the oldest
// while their total exceeds maxReportBytes.
struct Rotation {
    int removed = 0;
    int kept = 0;
    int64_t bytes = 0;  // kept
};
Rotation rotateReports(const std::string& dir, int64_t nowS, bool clockTrusted, const Limits& limits);

// systemd-timesyncd's flag (as probe_time reads it).
bool clockTrusted(const std::string& runRoot = "/run");

}  // namespace edgeagent::history
