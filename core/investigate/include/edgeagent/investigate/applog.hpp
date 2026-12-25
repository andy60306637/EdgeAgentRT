#pragma once

// An application's journal as runs (C1), its baseline, and the app_anomaly decision.
//
// AppLog keeps the current boot's journal entries of one unit and reads only what is new on each
// poll (journal cursor). It is bounded: at most the newest kMaxRuns runs, and in a run longer than
// kMaxRunEntries the first kRunHead entries (init) plus the newest ones, so a run of days keeps its
// init sequence and its recent behaviour (2000 lines: 5.5 h of a 10 s heartbeat). Each poll's
// logbase::check works on a copy of every kept line of the run (normalized), so the cap also bounds
// that work and the heap it leaves behind: about 1 KiB a line. It was 10000 lines until E5
// (2026-12-11), where agentd's RSS grew by about 0.7 MiB an hour towards that cap.
//
// The runs are kept as runs, built as entries arrive (the same result as logbase::runsFromEntries
// over all entries), so reading them copies nothing: visitRuns() hands them over under the lock.
// (E5, 2026-12-11: rebuilding and copying every run on each 5 s poll made agentd's heap grow with
// the log, about 1 KiB per kept line, up to the cap.)
//
// Thread use: one thread polls (the monitor); any thread may read (visitRuns, runs).

#include <cstdint>
#include <functional>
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
    static constexpr size_t kMaxRunEntries = 3000;
    static constexpr size_t kRunHead = 1000;
    // Entries read per poll, oldest first. The first poll starts at the beginning of the boot and
    // the log catches up over as many polls as it takes (2026-12-20: the first poll read the newest
    // 15000 entries, so after a restart a run older than that was seen without its start: its init
    // looked stopped, and its start time, part of its identity, moved with each restart).
    static constexpr size_t kPollEntries = 5000;

    AppLog(std::string unit, std::string journalctl = "journalctl", const ipc::CancelToken* cancel = nullptr)
        : unit_(std::move(unit)), journalctl_(std::move(journalctl)), cancel_(cancel) {}
    // Reads up to kPollEntries entries written since the last poll (the first poll: from the start
    // of this boot).
    bool poll(int64_t deadlineMs, std::string& error);
    // Polls until caught up or the deadline.
    bool pollAll(int64_t deadlineMs, std::string& error);
    // Adds journal JSON lines directly (tests, and poll itself); returns the entries read.
    size_t ingest(const std::string& jsonLines);
    // Calls f with the runs, under the lock (f must not call back into this AppLog). No copy unless
    // service-manager lines are still waiting for the next application line (rare: between a stop and
    // the next start).
    void visitRuns(const std::function<void(const std::vector<logbase::Run>&)>& f) const;
    // A copy of the runs.
    std::vector<logbase::Run> runs() const;
    // Entries kept, over all runs and waiting lines.
    size_t entryCount() const;
    bool polled() const;
    // The last poll reached the end of the journal. Until then the runs are incomplete and are
    // not judged.
    bool caughtUp() const;
    const std::string& unit() const { return unit_; }

private:
    void addLocked(logbase::Entry e);
    void trimLocked();

    std::string unit_;
    std::string journalctl_;
    const ipc::CancelToken* cancel_;
    mutable std::mutex mu_;
    std::string cursor_;
    std::vector<logbase::Run> runs_;     // as of the last application line
    std::vector<logbase::Entry> held_;   // service-manager lines since then
    size_t count_ = 0;                   // entries in runs_ and held_
    bool polled_ = false;
    bool caughtUp_ = false;
};

// The executable of a unit (path= of ExecStart, from `systemctl show`); "" if not found.
std::string unitExecutable(const std::string& systemctl, const std::string& unit, int64_t deadlineMs,
                           const ipc::CancelToken* cancel = nullptr);

// The same, and when the unit's main process was last started (ms since boot; 0: never, or not known).
struct UnitProgram {
    std::string exe;
    int64_t startMs = 0;
};
UnitProgram unitProgram(const std::string& systemctl, const std::string& unit, int64_t deadlineMs,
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
// `procRoot` tells whether the run's process still exists; `highOnly` as in logbase::CheckOptions.
Json appLogDeviation(const std::vector<logbase::Run>& runs, const Json& baseline, int pid, int64_t nowMs,
                     const std::string& procRoot = "/proc", const std::vector<std::string>& highOnly = {});

// Decides when a run's deviations raise app_anomaly: on the first deviation of a run, and again
// only for deviations of a new kind and template in the same run. Pure, no I/O.
class AppAnomalyDetector {
public:
    // `check` is the logbase check of `run`; returns the event body (type, source, severity,
    // resource_id, data) or null.
    Json feed(const std::string& unit, const logbase::Run& run, bool finished, const Json& check);
    // What was reported, so that agentd restarted in the same boot does not raise it again
    // (2026-12-20: each restart raised the same app_anomaly for a run of days, and loaded the
    // model for it): {"runs":[{"pid":N,"start_ms":N,"ids":["kind|template|key",...]}]}.
    Json state() const;
    // Replaces what was reported with `state` (ignores entries that are not well formed).
    void load(const Json& state);

private:
    std::map<std::pair<int, int64_t>, std::set<std::string>> reported_;
};

// Notices that a unit runs another program than the one its baseline was learned from: an update, or
// an ExecStart changed by a drop-in. The log cannot be judged then, so the monitor stops; this says so
// once instead of going silent (2026-12-25: C2's H06 changed ExecStart and raised nothing). Pure, no I/O.
class ProgramWatch {
public:
    // One check: the unit's executable now and its SHA-256. Returns the event body when the same
    // other program is seen twice in a row (an update may be writing the file during the first look)
    // and was not reported before; null otherwise. A program that is the baseline's again re-arms it.
    Json feed(const std::string& unit, const BaselineFile& baseline, const std::string& exe, const std::string& sha256);
    // Seen once, not yet confirmed: check again soon.
    bool pending() const { return !seen_.empty() && seen_ != reported_; }
    // What was reported. Unlike the runs, it stays valid over a reboot.
    const std::string& reported() const { return reported_; }
    void load(const std::string& reported) { reported_ = reported; }

private:
    std::string seen_;
    std::string reported_;
};

}  // namespace edgeagent::investigate
