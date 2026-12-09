#pragma once

// An application's journal as runs (C1), its baseline, and the app_anomaly decision.
//
// AppLog keeps the current boot's journal entries of one unit and reads only what is new on each
// poll (journal cursor). It is bounded: at most the newest kMaxRuns runs, and in a run longer than
// kMaxRunEntries the first kRunHead entries (init) plus the newest ones, so a run of days keeps its
// init sequence and its recent behaviour.
//
// Thread use: one thread polls (the monitor); any thread may read runs().

#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "edgeagent/ipc/cancel.hpp"
#include "edgeagent/json.hpp"
#include "edgeagent/logbase/logbase.hpp"

namespace edgeagent::investigate {

class AppLog {
public:
    static constexpr size_t kMaxRuns = 3;
    static constexpr size_t kMaxRunEntries = 10000;
    static constexpr size_t kRunHead = 1000;

    AppLog(std::string unit, std::string journalctl = "journalctl", const ipc::CancelToken* cancel = nullptr)
        : unit_(std::move(unit)), journalctl_(std::move(journalctl)), cancel_(cancel) {}
    // Reads the entries written since the last poll (the first poll: the newest 15000 of this boot).
    bool poll(int64_t deadlineMs, std::string& error);
    // Adds journal JSON lines directly (tests, and poll itself).
    void ingest(const std::string& jsonLines);
    std::vector<logbase::Run> runs() const;
    bool polled() const;
    const std::string& unit() const { return unit_; }

private:
    void trimLocked();

    std::string unit_;
    std::string journalctl_;
    const ipc::CancelToken* cancel_;
    mutable std::mutex mu_;
    std::string cursor_;
    std::vector<logbase::Entry> entries_;
    bool polled_ = false;
};

// The executable of a unit (path= of ExecStart, from `systemctl show`); "" if not found.
std::string unitExecutable(const std::string& systemctl, const std::string& unit, int64_t deadlineMs,
                           const ipc::CancelToken* cancel = nullptr);

// The uid a unit's process runs as (its User=, resolved through the passwd database; root when
// unset), or -1 if it cannot be found (DynamicUser, an unknown name, systemctl failed).
long unitUid(const std::string& systemctl, const std::string& unit, int64_t deadlineMs, const ipc::CancelToken* cancel);

// A baseline file: the logbase baseline plus the unit and the binary it was learned from.
//   {"format": "edgeagent-logbase/1", ..., "unit": U, "binary": {"path": P, "sha256": H}, "learned_runs": [...]}
struct BaselineFile {
    bool ok = false;
    std::string error;
    Json baseline;
    std::string unit;
    std::string binaryPath;
    std::string binarySha256;
};
BaselineFile loadBaselineFile(const std::string& path);

// The data of get_app_log_deviation for the run of `pid` (0 = the newest): the check (finished runs
// in full; a running one as of `nowMs`), and up to 20 raw lines from just before the first deviation.
// `procRoot` tells whether the run's process still exists.
Json appLogDeviation(const std::vector<logbase::Run>& runs, const Json& baseline, int pid, int64_t nowMs,
                     const std::string& procRoot = "/proc");

// Decides when a run's deviations raise app_anomaly: on the first deviation of a run, and again
// only for deviations of a new kind and template in the same run. Pure, no I/O.
class AppAnomalyDetector {
public:
    // `check` is the logbase check of `run`; returns the event body (type, source, severity,
    // resource_id, data) or null.
    Json feed(const std::string& unit, const logbase::Run& run, bool finished, const Json& check);

private:
    std::map<std::pair<int, int64_t>, std::set<std::string>> reported_;
};

}  // namespace edgeagent::investigate
