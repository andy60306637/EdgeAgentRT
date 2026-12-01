#include "edgeagent/runtime/daemon.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <thread>

#include "edgeagent/event/event_queue.hpp"
#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/resource/snapshot.hpp"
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
    ProcfsReader reader(c.agent.procRoot);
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

// ---- scheduler thread -----------------------------------------------------------

void schedulerThread(Shared& s, ReportOutput& out) {
    const DaemonConfig& c = s.config;
    Agent agent(c.agent, s.tracer, &s.stop);
    // A task can legitimately run up to its deadline; anything longer means a wait
    // escaped its deadline, which the health check must catch.
    const int64_t busyBudget = agent.taskBudgetMs() + 15000;
    for (;;) {
        s.health.beat("scheduler", "idle", 5000, monotonicMs());
        std::optional<event::QueuedEvent> q = s.queue.pop(monotonicMs() + 1000);
        agent.tick();  // idle model unload (T06); bounded by the helper deadline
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
        const Json report = agent.runTask(ev);
        const std::string* taskId = report.findString("task_id");
        out.emit(taskId ? *taskId : "task", report);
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

    int rfd = -1;
    int wfd = -1;
    if (!config.eventFifo.empty()) {
        std::string err;
        if (!openFifo(config.eventFifo, rfd, wfd, err)) {
            std::fprintf(stderr, "agentd: --event-fifo %s: %s\n", config.eventFifo.c_str(), err.c_str());
            return 2;
        }
    }
    {
        Json t = Json::object();
        Json mon = Json::array();
        if (config.cpuMonitor) mon.push(Json::string("cpu"));
        if (config.memoryMonitor) mon.push(Json::string("memory"));
        if (config.serviceMonitor) mon.push(Json::string("service"));
        t.set("version", Json::string(edgeagent::version()))
            .set("monitors", std::move(mon))
            .set("queue_capacity", Json::integer(static_cast<int64_t>(config.queueCapacity)))
            .set("event_fifo", Json::string(config.eventFifo))
            .set("worker", Json::boolean(!config.agent.worker.empty()));
        s.trace("agentd_started", std::move(t));
    }

    // Threads inherit the blocked SIGTERM/SIGINT mask from main (ADR-08: consumed in one place).
    std::thread scheduler(schedulerThread, std::ref(s), std::ref(out));
    std::thread monitor;
    if (config.cpuMonitor || config.memoryMonitor) monitor = std::thread(monitorThread, std::ref(s));
    std::thread intake;
    if (rfd >= 0) intake = std::thread(intakeThread, std::ref(s), rfd);
    std::thread services;
    if (config.serviceMonitor) {
        std::vector<std::string> units = config.watchUnits;
        if (units.empty()) units = tools::allowListedServices();
        services = std::thread(servicesThread, std::ref(s), std::move(units));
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
            .set("service_poll_errors", Json::integer(static_cast<int64_t>(s.servicePollErrors.load())))
            .set("intake_accepted", Json::integer(static_cast<int64_t>(s.intakeAccepted.load())))
            .set("intake_rejected", Json::integer(static_cast<int64_t>(s.intakeRejected.load())));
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
    if (services.joinable()) services.join();
    if (monitor.joinable()) monitor.join();
    scheduler.join();
    const std::size_t discarded = s.queue.drain();
    if (wfd >= 0) close(wfd);
    if (rfd >= 0) close(rfd);
    Json t = Json::object();
    t.set("reason", Json::string(reason))
        .set("shutdown_ms", Json::integer(monotonicMs() - t0))
        .set("discarded_on_stop", Json::integer(static_cast<int64_t>(discarded)));
    s.trace("agentd_stopping", std::move(t));
    writeHealth("agentd_stopped");
    return 0;
}

}  // namespace edgeagent::runtime
