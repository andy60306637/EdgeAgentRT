#include "edgeagent/runtime/daemon.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <fstream>
#include <sstream>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
#include <set>
#include <thread>

#include "edgeagent/event/event_queue.hpp"
#include "edgeagent/investigate/applog.hpp"
#include "edgeagent/investigate/connwatch.hpp"
#include "edgeagent/investigate/sha256.hpp"
#include "edgeagent/investigate/unitconfig.hpp"
#include "edgeagent/netcap/capture_dir.hpp"
#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/resource/snapshot.hpp"
#include "edgeagent/telemetry/telemetry.hpp"
#include "edgeagent/runtime/detectors.hpp"
#include "edgeagent/runtime/health.hpp"
#include "edgeagent/runtime/notify.hpp"
#include "edgeagent/runtime/service_watch.hpp"
#include "edgeagent/tools/registry.hpp"
#include "edgeagent/version.hpp"

namespace edgeagent::runtime {

namespace {

using ipc::monotonicMs;

constexpr std::size_t kMaxIntakeLine = 65536;

struct Shared {
    const DaemonConfig& config;
    Tracer& tracer;
    ipc::CancelToken stop;
    event::EventQueue queue;
    Health health;
    std::atomic<bool> stopRequested{false};
    std::atomic<uint64_t> eventSeq{0};
    std::atomic<uint64_t> tasksRun{0};
    std::atomic<uint64_t> monitorEvents{0};
    std::atomic<uint64_t> serviceEvents{0};
    std::atomic<uint64_t> servicePollErrors{0};
    std::atomic<uint64_t> intakeAccepted{0};
    std::atomic<uint64_t> intakeRejected{0};
    std::atomic<uint64_t> controlRequests{0};
    std::atomic<uint64_t> appEvents{0};
    std::atomic<uint64_t> connectionEvents{0};
    // Operator approvals (ADR-22): shared by the control thread and the scheduler's Agent.
    std::unique_ptr<recovery::AuditLog> audit;
    std::unique_ptr<recovery::ApprovalBook> approvals;

    Shared(const DaemonConfig& c, Tracer& t) : config(c), tracer(t), queue(c.queueCapacity) {}

    void trace(const char* kind, Json body) {
        body.set("kind", Json::string(kind));
        tracer.write(body);
    }
    // Normalises and enqueues; never blocks.
    void submit(Json ev, const char* origin) {
        std::string err;
        if (!normaliseEvent(ev, ++eventSeq, err)) {
            Json t = Json::object();
            t.set("origin", Json::string(origin)).set("error", Json::string(err));
            trace("event_rejected", std::move(t));
            return;
        }
        const event::PushResult r = queue.push(std::move(ev));
        if (r == event::PushResult::kDroppedNew || r == event::PushResult::kQueuedEvictedOld) {
            // Overload is visible in the trace; counted in the queue stats either way.
            Json t = Json::object();
            t.set("origin", Json::string(origin))
                .set("result", Json::string(r == event::PushResult::kDroppedNew ? "dropped_new" : "evicted_old"));
            trace("queue_overflow", std::move(t));
        }
    }
};

// ---- monitor thread -------------------------------------------------------------

void monitorThread(Shared& s) {
    using namespace resource;
    const DaemonConfig& c = s.config;
    ThresholdDetector cpu({c.cpuThresholdPct, c.cpuSamples, c.reraiseMs}, true);
    ThresholdDetector mem({c.memAvailablePct, c.memSamples, c.reraiseMs}, false);
    const int64_t budget = c.sampleIntervalMs * 3 + 2000;
    // Beat before the first read: a procfs read that never returns must show up as a
    // stalled monitor, not as a thread health has never heard of.
    s.health.beat("monitor", "sampling", budget, monotonicMs());
    // Only the system-wide counters: the per-process stat files were most of agentd's idle
    // CPU here (2026-12-20: about 0.7 % of a core, mostly system time, for data never used).
    ProcfsReader reader(c.agent.procRoot, /*processes=*/false);
    Sample prev = reader.read(systemClock());
    int64_t next = monotonicMs() + c.sampleIntervalMs;
    for (;;) {
        s.health.beat("monitor", "sampling", budget, monotonicMs());
        if (!s.stop.sleepUntil(next)) break;
        next += c.sampleIntervalMs;
        if (next < monotonicMs()) next = monotonicMs() + c.sampleIntervalMs;  // fell behind: no burst
        Sample cur = reader.read(systemClock());
        const SystemSnapshot snap = computeSnapshot(prev, cur, {0});
        prev = std::move(cur);
        const int64_t now = monotonicMs();
        if (c.cpuMonitor && snap.cpu.ok()) {
            const double busy = snap.cpu.value.busy_pct;
            if (cpu.feed(busy, now)) {
                ++s.monitorEvents;
                s.submit(makeCpuEvent(busy, cpu.consecutive(), c.cpuThresholdPct), "monitor");
            }
        }
        if (c.memoryMonitor && snap.memory.ok() && snap.memory.value.total_kb && snap.memory.value.available_kb &&
            *snap.memory.value.total_kb > 0) {
            const uint64_t total = *snap.memory.value.total_kb;
            const uint64_t avail = *snap.memory.value.available_kb;
            const double pct = 100.0 * static_cast<double>(avail) / static_cast<double>(total);
            if (mem.feed(pct, now)) {
                ++s.monitorEvents;
                s.submit(makeMemoryEvent(pct, avail, total, mem.consecutive(), c.memAvailablePct), "monitor");
            }
        }
    }
    s.health.finished("monitor", monotonicMs());
}

// ---- services thread ------------------------------------------------------------

void servicesThread(Shared& s, std::vector<std::string> units) {
    const DaemonConfig& c = s.config;
    ServiceTracker tracker;
    const std::vector<std::string> argv = systemctlShowArgv(c.agent.systemctl, units);
    constexpr int64_t kQueryTimeoutMs = 5000;
    const int64_t budget = c.serviceIntervalMs * 2 + kQueryTimeoutMs + 2000;
    std::string lastError;
    int64_t next = monotonicMs();
    for (;;) {
        s.health.beat("services", "polling", budget, monotonicMs());
        if (!s.stop.sleepUntil(next)) break;
        next += c.serviceIntervalMs;
        if (next < monotonicMs()) next = monotonicMs() + c.serviceIntervalMs;
        const tools::CommandResult r = tools::runCapture(argv, monotonicMs() + kQueryTimeoutMs, &s.stop);
        if (r.cancelled) break;
        std::string error;
        if (!r.error.empty()) {
            error = r.error;
        } else if (r.timed_out) {
            error = "systemctl show timed out";
        } else if (!r.exited || r.exit_code != 0) {
            error = "systemctl show failed (exit " + std::to_string(r.exit_code) + ")";
        }
        if (!error.empty()) {
            ++s.servicePollErrors;
            if (error != lastError) {  // trace changes, not every failed poll
                Json t = Json::object();
                t.set("error", Json::string(error));
                s.trace("service_poll_failed", std::move(t));
            }
            lastError = error;
            continue;
        }
        lastError.clear();
        for (const UnitProps& props : parseSystemctlShow(r.out)) {
            if (std::optional<Json> ev = tracker.observe(props)) {
                ++s.serviceEvents;
                s.submit(std::move(*ev), "service_monitor");
            }
        }
    }
    s.health.finished("services", monotonicMs());
}

// ---- application monitor thread (C1, F13) ---------------------------------------

// Reads each configured application's journal, checks its runs against the baseline, raises
// app_anomaly (investigate::AppAnomalyDetector). No baseline: nothing is raised for that application,
// and the state is traced once per change. A baseline learned from another binary: its log is not
// judged until the baseline is learned again, and that is raised once (investigate::ProgramWatch).
// Each start of the application's unit is also compared once with its configuration snapshot
// (investigate::ConfigWatch), with or without a log baseline.
void appsThread(Shared& s) {
    const auto& inv = s.config.agent.investigation;
    const int64_t started = monotonicMs();
    struct App {
        scheduler::InvestigatedApp* app;
        investigate::AppAnomalyDetector detector;
        investigate::ProgramWatch program;
        investigate::ConfigWatch config;
        int64_t raisedMs = 0;  // the newest moment (ms since boot) an event of this monitor is about
        investigate::BaselineFile baseline;
        int64_t baselineMtime = -1;
        std::string state = "starting";
        std::string exeHash;
        int64_t nextUnitMs = 0;
        int64_t nextPollMs = 0;
        std::string lastError;
    };
    std::vector<App> apps;
    for (auto& a : inv->apps) apps.push_back(App{&a, {}, {}, {}, 0, {}, -1, "starting", {}, 0, 0, {}});
    // What the detectors reported survives a restart within the same boot (2026-12-20: each restart
    // re-checked the running app from its start and raised the same app_anomaly again). A file of
    // another boot is ignored: pids and boot times are only meaningful within one boot.
    const std::string statePath = s.config.reportDir.empty() ? std::string() : s.config.reportDir + "/app-monitor-state.json";
    const std::string boot = netcap::currentBootPrefix(s.config.agent.procRoot);
    if (!statePath.empty() && !boot.empty()) {
        std::ifstream in(statePath);
        std::stringstream text;
        text << in.rdbuf();
        const JsonParseResult p = in ? parseJson(text.str()) : JsonParseResult{};
        if (p.ok)  // another program than the baseline's: reported once, not once per boot
            if (const Json* pr = p.value.find("programs"))
                for (auto& a : apps)
                    if (const std::string* one = pr->findString(a.app->config.unit)) a.program.load(*one);
        const std::string* fileBoot = p.ok ? p.value.findString("boot") : nullptr;
        if (const Json* cs = p.ok ? p.value.find("configs") : nullptr)
            for (auto& a : apps)
                if (const Json* one = cs->find(a.app->config.unit)) a.config.load(*one, fileBoot && *fileBoot == boot);
        if (fileBoot && *fileBoot == boot)
            if (const Json* st = p.value.find("apps"))
                for (auto& a : apps)
                    if (const Json* one = st->find(a.app->config.unit)) a.detector.load(*one);
    }
    bool stateWriteFailed = false;
    auto saveState = [&] {
        if (statePath.empty() || boot.empty()) return;
        Json st = Json::object();
        Json programs = Json::object();
        Json configs = Json::object();
        for (const auto& a : apps) {
            st.set(a.app->config.unit, a.detector.state());
            if (!a.program.reported().empty()) programs.set(a.app->config.unit, Json::string(a.program.reported()));
            configs.set(a.app->config.unit, a.config.state());
        }
        const std::string tmp = statePath + ".tmp";
        mkdir(s.config.reportDir.c_str(), 0755);  // the first event comes before the first report
        bool ok = false;
        {
            std::ofstream out(tmp, std::ios::trunc);
            out << Json::object().set("version", Json::integer(1)).set("boot", Json::string(boot)).set("apps", std::move(st)).set("programs", std::move(programs)).set("configs", std::move(configs)).dump() << "\n";
            ok = static_cast<bool>(out);
        }
        ok = ok && std::rename(tmp.c_str(), statePath.c_str()) == 0;
        if (!ok && !stateWriteFailed) s.trace("app_state_write_failed", Json::object().set("path", Json::string(statePath)).set("error", Json::string(std::strerror(errno))));
        stateWriteFailed = !ok;
    };
    constexpr int64_t kStepMs = 10000;  // journal read, systemctl, hashing, configuration: each bounded by this
    int64_t maxPoll = 1000;
    for (const auto& a : apps) maxPoll = std::max<int64_t>(maxPoll, a.app->config.pollS * 1000);
    const int64_t budget = maxPoll + 5 * kStepMs + 5000;
    auto setState = [&](App& a, const std::string& st, const std::string& detail) {
        if (st == a.state) return;
        a.state = st;
        Json t = Json::object();
        t.set("unit", Json::string(a.app->config.unit)).set("state", Json::string(st));
        if (!detail.empty()) t.set("detail", Json::string(detail));
        s.trace("app_monitor_state", std::move(t));
    };
    for (;;) {
        s.health.beat("apps", "polling", budget, monotonicMs());
        int64_t next = monotonicMs() + maxPoll;
        for (const auto& a : apps) next = std::min(next, a.nextPollMs);
        if (!s.stop.sleepUntil(std::max(next, monotonicMs() + 100))) break;
        for (auto& a : apps) {
            const int64_t now = monotonicMs();
            if (now < a.nextPollMs) continue;
            a.nextPollMs = now + a.app->config.pollS * 1000;
            s.health.beat("apps", "polling", budget, now);
            const auto& cfg = a.app->config;
            // The baseline: reloaded when its file changes.
            struct stat st {};
            const int64_t mtime = stat(cfg.baseline.c_str(), &st) == 0 ? static_cast<int64_t>(st.st_mtime) : -2;
            if (mtime != a.baselineMtime) {
                a.baselineMtime = mtime;
                a.baseline = investigate::loadBaselineFile(cfg.baseline);
                a.nextUnitMs = 0;
                if (a.baseline.ok && a.baseline.unit != cfg.unit) {
                    a.baseline.ok = false;
                    a.baseline.error = "baseline was learned for " + a.baseline.unit;
                }
            }
            if (now >= a.nextUnitMs) {
                a.nextUnitMs = now + 60000;
                const auto unit = investigate::unitProgram(s.config.agent.systemctl, cfg.unit, now + kStepMs, &s.stop);
                std::vector<Json> events;
                bool save = false;
                if (a.baseline.ok) {  // the binary may be replaced by an update
                    a.exeHash = unit.exe.empty() ? std::string() : investigate::sha256File(unit.exe);
                    const std::string before = a.program.reported();
                    Json ev = a.program.feed(cfg.unit, a.baseline, unit.exe, a.exeHash);
                    if (a.program.pending()) a.nextUnitMs = now + 10000;
                    save = a.program.reported() != before;
                    if (!ev.isNull()) {
                        a.raisedMs = monotonicMs();
                        events.push_back(std::move(ev));
                    }
                }
                if (a.config.due(unit.startMs)) {
                    const auto snap = investigate::loadConfigSnapshot(cfg.configSnapshot, cfg.unit);
                    if (snap.status != "ok") {
                        a.config.skip(unit.startMs);
                    } else {
                        investigate::UnitConfigEnv env;
                        env.systemctl = s.config.agent.systemctl;
                        env.journalctl = s.config.agent.journalctl;
                        if (!inv->unitDirs.empty()) env.unitDirs = inv->unitDirs;
                        env.cancel = &s.stop;
                        std::string err;
                        const Json st = investigate::captureConfigState(cfg, env, snap.hmacKey, monotonicMs() + kStepMs, err);
                        // Not readable now (systemctl failed): looked at again at the next check.
                        if (err.empty()) {
                            Json ev = a.config.feed(cfg.unit, unit.startMs, snap.learnedAt,
                                                    investigate::configDifference(cfg.unit, snap, st), a.raisedMs >= unit.startMs);
                            if (!ev.isNull()) events.push_back(std::move(ev));
                            if (a.config.due(unit.startMs)) a.nextUnitMs = now + 10000;
                            else save = true;
                        }
                    }
                }
                if (save) saveState();  // before submitting, as below
                for (auto& ev : events) {
                    ++s.appEvents;
                    s.submit(std::move(ev), "app_monitor");
                }
            }
            if (!a.baseline.ok) {
                setState(a, "no_baseline", a.baseline.error);
                continue;
            }
            if (!a.exeHash.empty() && a.exeHash != a.baseline.binarySha256) {
                setState(a, "baseline_stale", "the unit's binary differs from the one the baseline was learned from");
                continue;
            }
            std::string err;
            if (!a.app->log->poll(monotonicMs() + kStepMs, err)) {
                if (s.stop.cancelled()) break;
                if (err != a.lastError) s.trace("app_poll_failed", Json::object().set("unit", Json::string(cfg.unit)).set("error", Json::string(err)));
                a.lastError = err;
                continue;
            }
            a.lastError.clear();
            if (!a.app->log->caughtUp()) {  // after a start: read the rest of the boot before judging
                setState(a, "catching_up", "");
                a.nextPollMs = 0;
                continue;
            }
            setState(a, "watching", "");
            // The newest two runs: the current one and the one that just ended. Runs that ended before
            // agentd started were already reported (or predate it). Read in place (no copy of the
            // log, E5); events are submitted after the log's lock is released.
            std::vector<Json> events;
            a.app->log->visitRuns([&](const std::vector<logbase::Run>& runs) {
                for (size_t i = runs.size() > 2 ? runs.size() - 2 : 0; i < runs.size(); ++i) {
                    const auto& run = runs[i];
                    if (run.pid <= 0) continue;  // only the service manager's "Starting": the app has not written yet
                    struct stat ps {};
                    const bool alive = run.pid > 0 && stat((s.config.agent.procRoot + "/" + std::to_string(run.pid)).c_str(), &ps) == 0;
                    const bool finished = i + 1 < runs.size() || !alive;
                    if (finished && (run.entries.empty() || run.entries.back().tMs < started - 5000)) continue;
                    logbase::CheckOptions o;
                    o.nowMs = finished ? 0 : monotonicMs();
                    o.highOnly.insert(cfg.highOnly.begin(), cfg.highOnly.end());
                    const Json check = logbase::check(a.baseline.baseline, run, o);
                    Json ev = a.detector.feed(cfg.unit, run, finished, check);
                    if (ev.isNull()) continue;
                    if (!run.entries.empty()) a.raisedMs = std::max(a.raisedMs, run.entries.back().tMs);
                    events.push_back(std::move(ev));
                }
            });
            if (!events.empty()) saveState();  // before submitting: a restart right after must not raise them again
            for (auto& ev : events) {
                ++s.appEvents;
                s.submit(std::move(ev), "app_monitor");
            }
        }
    }
    s.health.finished("apps", monotonicMs());
}

// ---- telemetry thread (S1) --------------------------------------------------------

// Records raw counters every step and the journal's counts once a minute (one journalctl a minute costs
// next to nothing, and the entries carry their own times). It only reads and writes its own files; what fails is
// traced once and left out.
void telemetryThread(Shared& s) {
    const DaemonConfig& c = s.config;
    const int64_t step = c.telemetryStepMs;
    const int64_t journalMs = std::min<int64_t>(12 * step, 60000);
    constexpr int64_t kCommandMs = 5000;
    constexpr size_t kEntries = 2000;
    constexpr size_t kBytes = kEntries * 4096;
    const int64_t budget = 2 * step + 2 * kCommandMs + 5000;
    const std::string boot = netcap::currentBootPrefix(c.agent.procRoot);
    telemetry::Roots roots;
    roots.proc = c.agent.procRoot;
    telemetry::Writer writer(c.telemetryDir, c.telemetryMaxBytes);
    telemetry::LogCounts logs(step);
    std::string lastError;
    auto report = [&](const std::string& error) {
        if (error != lastError && !error.empty()) s.trace("telemetry_error", Json::object().set("error", Json::string(error)));
        lastError = error;
    };
    auto run = [&](const std::vector<std::string>& argv, std::string& out, std::string& error) {
        tools::CommandResult r = tools::runCapture(argv, monotonicMs() + kCommandMs, &s.stop, kBytes);
        if (r.cancelled) return false;
        if (!r.error.empty() || r.timed_out || !r.exited || r.exit_code != 0) {
            error = argv[0] + (r.timed_out ? " timed out" : " failed");
            return false;
        }
        out = std::move(r.out);
        return true;
    };
    int64_t readFrom = -1;  // the journal is counted from here on
    int64_t next = (monotonicMs() / step + 1) * step;
    int64_t nextJournal = next;
    for (;;) {
        s.health.beat("telemetry", "recording", budget, monotonicMs());
        if (!s.stop.sleepUntil(next)) break;
        const int64_t now = monotonicMs();
        const int64_t wall = resource::systemClock().realtime_ms;
        next = (now / step + 1) * step;
        std::string error;
        std::string out;
        auto put = [&](const Json& r) {
            if (error.empty()) writer.write(r, wall, error);
        };
        if (writer.needsHeader()) {
            put(telemetry::headerRecord(boot, wall, now, step));
            std::string unitError;
            if (run(telemetry::unitArgv(c.agent.systemctl), out, unitError)) put(telemetry::unitRecord(out, now));
            else if (!unitError.empty()) report(unitError);
        }
        put(telemetry::sampleRecord(roots, now));
        if (now >= nextJournal) {
            nextJournal = now + std::max(journalMs, step);
            std::vector<std::string> argv = {c.agent.journalctl, "-b", "-o", "json", "--no-pager", "-q",
                                             "--output-fields=MESSAGE,PRIORITY,_PID,_SYSTEMD_UNIT,UNIT,MESSAGE_ID"};
            const bool first = logs.cursor().empty();  // only to learn where the journal ends now
            argv.push_back("-n");
            argv.push_back(first ? "1" : "+" + std::to_string(kEntries));
            if (!first) argv.push_back("--after-cursor=" + logs.cursor());
            if (run(argv, out, error)) {
                const size_t n = logs.ingest(out, !first);
                const bool behind = !first && (n >= kEntries || out.size() >= kBytes);
                const int64_t upTo = (behind ? std::min(now, logs.lastMs()) : now) / step * step;
                if (behind) nextJournal = now;  // catch up at the next step
                if (first) {
                    if (!logs.cursor().empty()) readFrom = (now / step + 1) * step;
                } else if (upTo > readFrom) {
                    for (const Json& r : logs.take(upTo)) put(r);
                    put(Json::object().set("k", Json::string("j")).set("from", Json::integer(readFrom)).set("to", Json::integer(upTo)));
                    readFrom = upTo;
                }
            }
            if (error.empty()) writer.flush(error);
        }
        if (s.stop.cancelled()) break;
        report(error);
    }
    s.health.finished("telemetry", monotonicMs());
}

// ---- connection monitor thread (C1, F14) -----------------------------------------

// Watches this host's TCP resets (Tcp: OutRsts). After it grows (and once at start, for resets sent
// before agentd started), traces the service ports from the capture files and raises
// peer_connection_anomaly (investigate::ConnAnomalyDetector).
void connectionsThread(Shared& s, std::vector<std::pair<int, std::string>> ports) {
    const auto& inv = s.config.agent.investigation;
    investigate::ConnAnomalyDetector detector;
    constexpr int64_t kIntervalMs = 2000;
    constexpr int64_t kSettleMs = 1500;    // the capture daemon flushes within its 500 ms poll
    constexpr int64_t kMinGapMs = 10000;   // tracing reads every capture file of the boot
    constexpr int64_t kStepMs = 10000;
    const int64_t budget = kIntervalMs + kSettleMs + 3 * kStepMs + 5000;
    int64_t lastRsts = -1;
    int64_t pendingSince = monotonicMs() - kSettleMs;  // trace once at start
    int64_t lastTrace = monotonicMs() - kMinGapMs;
    std::string lastError;
    int64_t next = monotonicMs();
    for (;;) {
        s.health.beat("connections", "polling", budget, monotonicMs());
        if (!s.stop.sleepUntil(next)) break;
        next = monotonicMs() + kIntervalMs;
        std::string snmp;
        {
            std::ifstream f(s.config.agent.procRoot + "/net/snmp");
            std::stringstream ss;
            ss << f.rdbuf();
            snmp = ss.str();
        }
        const int64_t rsts = investigate::outRstsFromSnmp(snmp);
        if (rsts >= 0 && rsts != lastRsts) {
            if (lastRsts >= 0 && pendingSince < 0) pendingSince = monotonicMs();
            lastRsts = rsts;
        }
        const int64_t now = monotonicMs();
        if (pendingSince < 0 || now - pendingSince < kSettleMs || now - lastTrace < kMinGapMs) continue;
        pendingSince = -1;
        lastTrace = now;
        const std::string boot = netcap::currentBootPrefix(s.config.agent.procRoot);
        for (const auto& [port, unit] : ports) {
            s.health.beat("connections", "tracing", budget, monotonicMs());
            netcap::TraceOptions o;
            o.servicePort = static_cast<uint16_t>(port);
            const auto tr = netcap::traceCaptureDir(inv->captureDir, boot, o);
            if (!tr.ok) {
                if (tr.error != lastError) s.trace("connection_trace_failed", Json::object().set("error", Json::string(tr.error)));
                lastError = tr.error;
                continue;
            }
            lastError.clear();
            // When the unit became ready (ms since boot), for refusals after readiness.
            int64_t ready = -1;
            const auto r = tools::runCapture({s.config.agent.systemctl, "show", unit, "--no-pager", "-p", "ActiveState",
                                              "-p", "ActiveEnterTimestampMonotonic"},
                                             monotonicMs() + kStepMs, &s.stop, 4096);
            if (r.exited && r.exit_code == 0) {
                const auto props = parseSystemctlShow(r.out);
                if (!props.empty()) {
                    const auto st = props[0].find("ActiveState");
                    const auto at = props[0].find("ActiveEnterTimestampMonotonic");
                    if (st != props[0].end() && st->second == "active" && at != props[0].end())
                        ready = std::strtoll(at->second.c_str(), nullptr, 10) / 1000;
                }
            }
            for (Json& ev : detector.feed(tr.trace, port, unit, ready > 0 ? ready : -1)) {
                ++s.connectionEvents;
                s.submit(std::move(ev), "connection_monitor");
            }
        }
    }
    s.health.finished("connections", monotonicMs());
}

// ---- intake thread --------------------------------------------------------------

// Opens (creating if needed) the intake FIFO. Refuses anything that is not a FIFO
// owned by us, so the path cannot be redirected through a symlink or a regular file.
bool openFifo(const std::string& path, int& rfd, int& wfd, std::string& error) {
    if (mkfifo(path.c_str(), 0600) != 0 && errno != EEXIST) {
        error = std::string("mkfifo: ") + std::strerror(errno);
        return false;
    }
    struct stat st {};
    if (lstat(path.c_str(), &st) != 0 || !S_ISFIFO(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0077)) {
        error = "not a private FIFO owned by agentd (mode 0600)";
        return false;
    }
    rfd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    // Keep a writer open ourselves: without one, poll reports POLLHUP whenever the last
    // external writer closes, and the loop would spin.
    wfd = rfd >= 0 ? open(path.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC) : -1;
    if (rfd < 0 || wfd < 0) {
        error = std::string("open: ") + std::strerror(errno);
        if (rfd >= 0) close(rfd);
        return false;
    }
    return true;
}

void intakeLine(Shared& s, const std::string& line) {
    if (line.empty()) return;
    JsonParseResult parsed = parseJson(line);
    if (!parsed.ok || !parsed.value.isObject()) {
        ++s.intakeRejected;
        Json t = Json::object();
        t.set("origin", Json::string("intake"))
            .set("error", Json::string(parsed.ok ? "event must be a JSON object" : parsed.error));
        s.trace("event_rejected", std::move(t));
        return;
    }
    ++s.intakeAccepted;
    s.submit(std::move(parsed.value), "intake");
}

void intakeThread(Shared& s, int rfd) {
    std::string buf;
    bool discarding = false;  // inside an over-long line: skip to its newline
    for (;;) {
        s.health.beat("intake", "waiting", 5000, monotonicMs());
        if (s.stop.cancelled()) break;
        pollfd p[2] = {{rfd, POLLIN, 0}, {s.stop.fd(), POLLIN, 0}};
        const int r = poll(p, s.stop.fd() >= 0 ? 2 : 1, 1000);
        if (r < 0 && errno != EINTR) break;
        if (r <= 0 || !(p[0].revents & POLLIN)) continue;
        char chunk[8192];
        for (;;) {
            const ssize_t n = read(rfd, chunk, sizeof(chunk));
            if (n <= 0) break;
            for (ssize_t i = 0; i < n; ++i) {
                const char ch = chunk[i];
                if (ch == '\n') {
                    if (!discarding) intakeLine(s, buf);
                    buf.clear();
                    discarding = false;
                } else if (!discarding) {
                    buf.push_back(ch);
                    if (buf.size() > kMaxIntakeLine) {
                        ++s.intakeRejected;
                        Json t = Json::object();
                        t.set("origin", Json::string("intake")).set("error", Json::string("line exceeds 64 KiB"));
                        s.trace("event_rejected", std::move(t));
                        buf.clear();
                        discarding = true;
                    }
                }
            }
            if (s.stop.cancelled()) break;
        }
    }
    s.health.finished("intake", monotonicMs());
}

// ---- control thread -------------------------------------------------------------

// Creates the control socket, mode 0600 (agentd's user and root can connect; only root may
// decide). A stale socket of ours is replaced; anything else at the path is refused.
int openControlSocket(const std::string& path, std::string& error) {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        error = "path too long";
        return -1;
    }
    struct stat st {};
    if (lstat(path.c_str(), &st) == 0) {
        if (!S_ISSOCK(st.st_mode) || st.st_uid != geteuid()) {
            error = "exists and is not agentd's socket";
            return -1;
        }
        unlink(path.c_str());
    }
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        error = std::string("socket: ") + std::strerror(errno);
        return -1;
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    const mode_t old = umask(0177);
    const int b = bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    umask(old);
    if (b != 0 || listen(fd, 4) != 0) {
        error = std::string("bind: ") + std::strerror(errno);
        close(fd);
        return -1;
    }
    return fd;
}

// An investigation an operator asks for (edgeagent-ctl investigate; C2: also when no monitor raised
// one). Root only, like approvals; only for an application agentd investigates. It is queued as an
// app_anomaly event with source "operator" and goes through the same workflow as a detected one.
Json operatorInvestigation(Shared& s, const Json& req, int64_t peerUid) {
    auto reply = [](const char* status, const char* code, const std::string& detail) {
        return Json::object().set("status", Json::string(status)).set("code", Json::string(code)).set("detail", Json::string(detail));
    };
    if (peerUid != 0) return reply("denied", "peer_not_allowed", "only root may start an investigation");
    const std::string* unit = req.findString("unit");
    const auto& inv = s.config.agent.investigation;
    bool known = false;
    if (inv && unit)
        for (const auto& a : inv->apps) known = known || a.config.unit == *unit;
    if (!known) return reply("denied", "unknown_unit", "not an application agentd investigates (apps.d)");
    const std::string* note = req.findString("note");
    const std::string id = "op-" + std::to_string(monotonicMs()) + "-" + std::to_string(s.eventSeq.load() + 1);
    Json data = Json::object().set("operator_request", Json::boolean(true));
    if (note && !note->empty()) data.set("note", Json::string(note->substr(0, 200)));
    Json ev = Json::object()
                  .set("type", Json::string("app_anomaly"))
                  .set("source", Json::string("operator"))
                  .set("severity", Json::string("warning"))
                  .set("resource_id", Json::string(*unit))
                  .set("event_id", Json::string(id))
                  .set("data", std::move(data));
    s.submit(std::move(ev), "operator");
    return reply("ok", "queued", "investigation queued as " + id).set("event_id", Json::string(id));
}

void controlThread(Shared& s, int lfd) {
    constexpr int64_t kRequestDeadlineMs = 2000;
    for (;;) {
        s.health.beat("control", "waiting", 5000, monotonicMs());
        if (s.stop.cancelled()) break;
        pollfd p[2] = {{lfd, POLLIN, 0}, {s.stop.fd(), POLLIN, 0}};
        const int r = poll(p, s.stop.fd() >= 0 ? 2 : 1, 1000);
        if (r < 0 && errno != EINTR) break;
        if (r <= 0 || !(p[0].revents & POLLIN)) continue;
        const int cfd = accept4(lfd, nullptr, nullptr, SOCK_CLOEXEC);
        if (cfd < 0) continue;
        // Deciding includes an fsync'ed audit write.
        s.health.beat("control", "serving", kRequestDeadlineMs * 2 + 10000, monotonicMs());
        ucred cred{};
        socklen_t len = sizeof(cred);
        const bool haveCred = getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0;
        ipc::FrameDecoder dec;
        std::string payload;
        const ipc::IoStatus rs = ipc::readFrame(cfd, dec, payload, monotonicMs() + kRequestDeadlineMs, &s.stop);
        ++s.controlRequests;
        Json t = Json::object();
        t.set("peer_uid", Json::integer(haveCred ? static_cast<int64_t>(cred.uid) : -1));
        t.set("peer_pid", Json::integer(haveCred ? static_cast<int64_t>(cred.pid) : -1));
        if (rs != ipc::IoStatus::kOk) {
            close(cfd);
            t.set("io", Json::string(ipc::ioStatusName(rs)));
            s.trace("control_bad_frame", std::move(t));
            continue;
        }
        JsonParseResult req = parseJson(payload);
        const int64_t peerUid = haveCred ? static_cast<int64_t>(cred.uid) : -1;
        const std::string* reqType = req.ok && req.value.isObject() ? req.value.findString("type") : nullptr;
        const Json reply = reqType && *reqType == "investigate" ? operatorInvestigation(s, req.value, peerUid)
                                                                 : s.approvals->handle(req.ok ? req.value : Json(), peerUid, monotonicMs());
        ipc::writeFrame(cfd, reply.dump(), monotonicMs() + kRequestDeadlineMs, &s.stop);
        close(cfd);
        if (req.ok && req.value.isObject()) {
            if (const std::string* type = req.value.findString("type")) t.set("type", Json::string(*type));
            if (const std::string* id = req.value.findString("approval_id")) t.set("approval_id", Json::string(*id));
        }
        t.set("status", *reply.find("status")).set("code", *reply.find("code"));
        s.trace("control_request", std::move(t));
    }
    s.health.finished("control", monotonicMs());
}

// ---- scheduler thread -----------------------------------------------------------

void schedulerThread(Shared& s, ReportOutput& out) {
    const DaemonConfig& c = s.config;
    AgentConfig ac = c.agent;
    ac.approvals = s.approvals.get();
    ac.sharedAudit = s.audit.get();
    Agent agent(std::move(ac), s.tracer, &s.stop);
    // A task can legitimately run up to its deadline; anything longer means a wait
    // escaped its deadline, which the health check must catch.
    const int64_t busyBudget = agent.taskBudgetMs() + 15000;
    // T08: the history and retention. A history that cannot be opened or written is traced; the
    // reports are written either way.
    history::Store store;
    if (!c.historyDb.empty()) {
        std::string err;
        if (!store.open(c.historyDb, false, err)) {
            s.trace("history_unavailable", Json::object().set("path", Json::string(c.historyDb)).set("error", Json::string(err)));
        }
    }
    int64_t nextRetentionMs = 0;  // at start, then hourly
    auto retention = [&] {
        const int64_t now = static_cast<int64_t>(time(nullptr));
        const bool trusted = history::clockTrusted();
        Json t = Json::object().set("clock_trusted", Json::boolean(trusted));
        if (!c.reportDir.empty()) {
            const history::Rotation r = history::rotateReports(c.reportDir, now, trusted, c.retention);
            t.set("reports_removed", Json::integer(r.removed)).set("reports_kept", Json::integer(r.kept))
                .set("reports_bytes", Json::integer(r.bytes));
        }
        if (store.isOpen()) {
            std::string err;
            t.set("history_removed", Json::integer(store.prune(now, trusted, c.retention, err)))
                .set("history_bytes", Json::integer(store.sizeBytes()));
            if (!err.empty()) t.set("error", Json::string(err));
        }
        s.trace("retention", std::move(t));
    };
    auto finish = [&](const Json& event, Json report) {
        const int64_t now = static_cast<int64_t>(time(nullptr));
        const std::string* taskId = report.findString("task_id");
        history::TaskRow row = history::summarise(event, report, now);
        if (store.isOpen()) {
            // Earlier tasks like this one, for R&D; the assessment above never saw them.
            report.set("history", store.similar(row.eventType, row.resourceId, now - 1, 7 * 86400, 3));
        }
        out.emit(taskId ? *taskId : "task", report);
        if (store.isOpen()) {
            std::string err;
            if (!store.record(row, report, err))
                s.trace("history_write_failed", Json::object().set("task_id", Json::string(row.taskId)).set("error", Json::string(err)));
        }
    };
    for (;;) {
        s.health.beat("scheduler", "idle", 5000, monotonicMs());
        if ((!c.reportDir.empty() || store.isOpen()) && monotonicMs() >= nextRetentionMs) {
            s.health.beat("scheduler", "retention", 60000, monotonicMs());
            retention();
            nextRetentionMs = monotonicMs() + 3600 * 1000;
        }
        std::optional<event::QueuedEvent> q = s.queue.pop(monotonicMs() + 1000);
        // Idle model unload (T06/T07) and approval expiry; bounded by the helper deadline. With an
        // event in hand the model is not idle: unloading it now would only mean starting it again.
        agent.tick(q.has_value());
        // Granted approvals (ADR-22) run between tasks, each as its own report.
        for (;;) {
            s.health.beat("scheduler", "busy", busyBudget, monotonicMs());
            std::optional<Json> approved = agent.runApproved();
            if (!approved) break;
            finish(*approved, *approved);
        }
        if (!q) {
            if (s.queue.closed() || s.stop.cancelled()) break;
            continue;
        }
        Json ev = std::move(q->event);
        ev.set("priority", Json::string(event::priorityName(q->priority)));
        if (q->coalesced > 0) {
            Json co = Json::object();
            co.set("count", Json::integer(q->coalesced))
                .set("span_ms", Json::integer(q->last_ms - q->first_ms));
            ev.set("coalesced", std::move(co));
        }
        {
            Json t = Json::object();
            t.set("event_id", *ev.find("event_id"))
                .set("correlation_id", *ev.find("correlation_id"))
                .set("priority", Json::string(event::priorityName(q->priority)))
                .set("queued_ms", Json::integer(monotonicMs() - q->first_ms))
                .set("coalesced", Json::integer(q->coalesced));
            s.trace("event_dequeued", std::move(t));
        }
        s.health.beat("scheduler", "busy", busyBudget, monotonicMs());
        finish(ev, agent.runTask(ev));
        const uint64_t done = ++s.tasksRun;
        if (c.maxTasks > 0 && done >= static_cast<uint64_t>(c.maxTasks)) {
            s.stopRequested = true;
            break;
        }
    }
    s.health.finished("scheduler", monotonicMs());
}

}  // namespace

int runDaemon(const DaemonConfig& config, Tracer& tracer, const sigset_t& stopSignals) {
    // Before any thread exists: it unsets NOTIFY_SOCKET/WATCHDOG_* (children must not inherit them).
    SystemdNotifier notifier;
    Shared s(config, tracer);
    ReportOutput out(config.reportDir);

    int cfd = -1;
    if (!config.controlSocket.empty()) {
        if (!config.agent.recoveryEnabled) {
            std::fprintf(stderr, "agentd: --control-socket needs --recovery-policy\n");
            return 2;
        }
        std::string err;
        cfd = openControlSocket(config.controlSocket, err);
        if (cfd < 0) {
            std::fprintf(stderr, "agentd: --control-socket %s: %s\n", config.controlSocket.c_str(), err.c_str());
            return 2;
        }
        s.audit = std::make_unique<recovery::AuditLog>(config.agent.auditLog);
        // Approvers: root only (ADR-22). agentd's own uid is refused inside the book as well.
        s.approvals = std::make_unique<recovery::ApprovalBook>(s.audit.get(), std::set<int64_t>{0},
                                                               static_cast<int64_t>(geteuid()));
    }
    int rfd = -1;
    int wfd = -1;
    if (!config.eventFifo.empty()) {
        std::string err;
        if (!openFifo(config.eventFifo, rfd, wfd, err)) {
            std::fprintf(stderr, "agentd: --event-fifo %s: %s\n", config.eventFifo.c_str(), err.c_str());
            if (cfd >= 0) {
                close(cfd);
                unlink(config.controlSocket.c_str());
            }
            return 2;
        }
    }
    {
        Json t = Json::object();
        Json mon = Json::array();
        if (config.cpuMonitor) mon.push(Json::string("cpu"));
        if (config.memoryMonitor) mon.push(Json::string("memory"));
        if (config.serviceMonitor) mon.push(Json::string("service"));
        if (config.agent.investigation && !config.agent.investigation->apps.empty()) {
            if (config.appMonitor) mon.push(Json::string("apps"));
            if (config.connectionMonitor) mon.push(Json::string("connections"));
        }
        t.set("version", Json::string(edgeagent::version()))
            .set("monitors", std::move(mon))
            .set("queue_capacity", Json::integer(static_cast<int64_t>(config.queueCapacity)))
            .set("event_fifo", Json::string(config.eventFifo))
            .set("control_socket", Json::string(config.controlSocket))
            .set("worker", Json::boolean(!config.agent.worker.empty()));
        s.trace("agentd_started", std::move(t));
    }

    // Threads inherit the blocked SIGTERM/SIGINT mask from main (ADR-08: consumed in one place).
    std::thread scheduler(schedulerThread, std::ref(s), std::ref(out));
    std::thread monitor;
    if (config.cpuMonitor || config.memoryMonitor) monitor = std::thread(monitorThread, std::ref(s));
    std::thread intake;
    if (rfd >= 0) intake = std::thread(intakeThread, std::ref(s), rfd);
    std::thread control;
    if (cfd >= 0) control = std::thread(controlThread, std::ref(s), cfd);
    std::thread services;
    if (config.serviceMonitor) {
        std::vector<std::string> units = config.watchUnits;
        if (units.empty()) units = tools::allowListedServices();
        services = std::thread(servicesThread, std::ref(s), std::move(units));
    }

    std::thread telemetry;
    if (!config.telemetryDir.empty()) telemetry = std::thread(telemetryThread, std::ref(s));

    std::thread apps;
    std::thread connections;
    const auto& inv = config.agent.investigation;
    if (inv && !inv->apps.empty()) {
        if (config.appMonitor) apps = std::thread(appsThread, std::ref(s));
        std::vector<std::pair<int, std::string>> ports;
        for (const auto& a : inv->apps)
            for (int p : a.config.ports) ports.emplace_back(p, a.config.unit);
        if (config.connectionMonitor && !ports.empty()) connections = std::thread(connectionsThread, std::ref(s), std::move(ports));
    }

    notifier.send("READY=1\nSTATUS=running");
    const int64_t watchdogMs = notifier.watchdogMs();
    // Feed at a quarter of the interval: one missed check never trips systemd.
    const int64_t feedEveryMs = watchdogMs > 0 ? std::max<int64_t>(watchdogMs / 4, 100) : 0;
    int64_t nextFeed = monotonicMs();
    uint64_t fed = 0;
    uint64_t withheld = 0;
    bool withholding = false;

    std::string reason;
    int64_t nextHealth = monotonicMs() + config.healthIntervalMs;
    auto writeHealth = [&](const char* kind) {
        std::vector<std::string> stalled;
        Json h = s.health.snapshot(monotonicMs(), &stalled);
        Json wd = Json::object();
        wd.set("interval_ms", Json::integer(watchdogMs))
            .set("fed", Json::integer(static_cast<int64_t>(fed)))
            .set("withheld", Json::integer(static_cast<int64_t>(withheld)));
        h.set("watchdog", std::move(wd));
        h.set("queue", s.queue.statsJson())
            .set("tasks_run", Json::integer(static_cast<int64_t>(s.tasksRun.load())))
            .set("monitor_events", Json::integer(static_cast<int64_t>(s.monitorEvents.load())))
            .set("service_events", Json::integer(static_cast<int64_t>(s.serviceEvents.load())))
            .set("app_events", Json::integer(static_cast<int64_t>(s.appEvents.load())))
            .set("connection_events", Json::integer(static_cast<int64_t>(s.connectionEvents.load())))
            .set("service_poll_errors", Json::integer(static_cast<int64_t>(s.servicePollErrors.load())))
            .set("intake_accepted", Json::integer(static_cast<int64_t>(s.intakeAccepted.load())))
            .set("intake_rejected", Json::integer(static_cast<int64_t>(s.intakeRejected.load())))
            .set("control_requests", Json::integer(static_cast<int64_t>(s.controlRequests.load())));
        s.trace(kind, std::move(h));
    };
    for (;;) {
        // Wake at least every 200 ms, sooner when the next watchdog feed is due.
        int64_t waitMs = 200;
        if (feedEveryMs > 0) waitMs = std::max<int64_t>(1, std::min<int64_t>(waitMs, nextFeed - monotonicMs()));
        timespec wait{static_cast<time_t>(waitMs / 1000), static_cast<long>((waitMs % 1000) * 1000000)};
        const int sig = sigtimedwait(&stopSignals, nullptr, &wait);
        if (sig > 0) {
            reason = std::string("signal ") + std::to_string(sig);
            break;
        }
        if (s.stopRequested.load()) {
            reason = "max_tasks";
            break;
        }
        if (monotonicMs() >= nextHealth) {
            writeHealth("health");
            nextHealth += config.healthIntervalMs;
        }
        if (feedEveryMs > 0 && monotonicMs() >= nextFeed) {
            nextFeed = monotonicMs() + feedEveryMs;
            // ADR-08 / plan §6.3: feed only while every module thread makes progress. A
            // stalled thread stops the feed, and systemd restarts agentd after WatchdogSec.
            std::vector<std::string> stalled;
            s.health.snapshot(monotonicMs(), &stalled);
            if (stalled.empty()) {
                notifier.send("WATCHDOG=1");
                ++fed;
                if (withholding) {
                    withholding = false;
                    notifier.send("STATUS=running");
                    s.trace("watchdog_resumed", Json::object());
                }
            } else {
                ++withheld;
                if (!withholding) {
                    withholding = true;
                    std::string names;
                    Json arr = Json::array();
                    for (const auto& n : stalled) {
                        names += (names.empty() ? "" : ",") + n;
                        arr.push(Json::string(n));
                    }
                    notifier.send("STATUS=degraded: stalled thread(s) " + names);
                    Json t = Json::object();
                    t.set("stalled", std::move(arr));
                    s.trace("watchdog_withheld", std::move(t));
                }
            }
        }
    }
    notifier.send("STOPPING=1");

    // Stop: interrupt every wait (including an in-flight task), reject new events, join
    // the producers before the consumer, then account for what was left.
    const int64_t t0 = monotonicMs();
    s.stop.cancel();
    s.queue.close();
    if (intake.joinable()) intake.join();
    if (control.joinable()) control.join();
    if (services.joinable()) services.join();
    if (monitor.joinable()) monitor.join();
    if (apps.joinable()) apps.join();
    if (connections.joinable()) connections.join();
    if (telemetry.joinable()) telemetry.join();
    scheduler.join();
    const std::size_t discarded = s.queue.drain();
    if (wfd >= 0) close(wfd);
    if (rfd >= 0) close(rfd);
    if (cfd >= 0) {
        close(cfd);
        unlink(config.controlSocket.c_str());
    }
    Json t = Json::object();
    t.set("reason", Json::string(reason))
        .set("shutdown_ms", Json::integer(monotonicMs() - t0))
        .set("discarded_on_stop", Json::integer(static_cast<int64_t>(discarded)));
    s.trace("agentd_stopping", std::move(t));
    writeHealth("agentd_stopped");
    return 0;
}

}  // namespace edgeagent::runtime
