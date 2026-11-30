// agentd: EdgeAgentRT C++ control plane.
//
// M1 vertical slice (S06): event -> constrained ReAct task -> read-only tools ->
// report, with a full JSONL trace. Single-threaded for now; the thread-per-module
// layout (ADR-08) arrives with the bounded queue in T01.
//
//   agentd --event FILE [options]     run one task for the event in FILE, print the report
//   agentd --watch-cpu [options]      sample CPU every second; raise cpu_runaway when
//                                     busy_pct >= --cpu-threshold for --cpu-samples
//                                     consecutive samples, then run a task (with cooldown)
// Options:
//   --worker "CMD ARGS"   ai-worker command (gets the IPC socket as fd 3); omit = rule-only
//   --trace FILE          append JSONL trace records (default: stderr)
//   --report-dir DIR      also write each report to DIR/<task_id>.json
//   --proc-root DIR       procfs root for tools and the monitor (default /proc)
//   --max-tool-calls N    --task-deadline-ms N    --step-timeout-ms N
//   --no-rule-first       let the model choose evidence even for known P0 event types
//   --cpu-threshold PCT (85)   --cpu-samples N (3)   --cooldown-s N (60)   --max-tasks N (0 = unlimited)
//
// Signals: SIGTERM/SIGINT are blocked and consumed with sigtimedwait, which also
// paces the monitor loop, so shutdown is prompt and never interrupts a syscall.

#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/ipc/worker.hpp"
#include "edgeagent/json.hpp"
#include "edgeagent/resource/snapshot.hpp"
#include "edgeagent/scheduler/task_runner.hpp"
#include "edgeagent/tools/registry.hpp"
#include "edgeagent/version.hpp"

namespace {

using edgeagent::Json;

struct Options {
    std::string eventFile;
    bool watchCpu = false;
    std::string worker;
    std::string traceFile;
    std::string reportDir;
    std::string procRoot = "/proc";
    edgeagent::scheduler::TaskConfig task;
    double cpuThreshold = 85.0;
    int cpuSamples = 3;
    int cooldownS = 60;
    int maxTasks = 0;
};

void printUsage(const char* prog) {
    std::printf(
        "Usage: %s (--event FILE | --watch-cpu) [--worker \"CMD ARGS\"] [--trace FILE]\n"
        "          [--report-dir DIR] [--proc-root DIR] [--max-tool-calls N] [--task-deadline-ms N]\n"
        "          [--step-timeout-ms N] [--cpu-threshold PCT] [--cpu-samples N] [--cooldown-s N]\n"
        "          [--max-tasks N] [--no-rule-first]\n"
        "       %s --version | --help\n",
        prog, prog);
}

bool parseLong(const char* s, long lo, long hi, long& out) {
    char* end = nullptr;
    errno = 0;
    const long v = std::strtol(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v < lo || v > hi) return false;
    out = v;
    return true;
}

std::vector<std::string> splitArgs(const std::string& cmd) {
    std::vector<std::string> out;
    std::istringstream in(cmd);
    std::string word;
    while (in >> word) out.push_back(word);
    return out;
}

class Tracer {
public:
    bool open(const std::string& path) {
        if (path.empty()) return true;
        file_ = std::fopen(path.c_str(), "ae");  // close-on-exec: never leaked to the worker
        return file_ != nullptr;
    }
    ~Tracer() {
        if (file_) std::fclose(file_);
    }
    void write(const Json& record) {
        FILE* f = file_ ? file_ : stderr;
        Json r = record;
        r.set("mono_ms", Json::integer(edgeagent::ipc::monotonicMs()));  // absolute CLOCK_MONOTONIC
        const std::string line = r.dump();
        std::fwrite(line.data(), 1, line.size(), f);
        std::fputc('\n', f);
        std::fflush(f);
    }

private:
    FILE* file_ = nullptr;
};

std::string isoNow() {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    tm t{};
    gmtime_r(&ts.tv_sec, &t);
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03ldZ", t.tm_year + 1900, t.tm_mon + 1,
                  t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, ts.tv_nsec / 1000000);
    return buf;
}

// Fills the fields agentd owns (ids, clocks) and checks the ones it relies on.
bool normaliseEvent(Json& event, int seq, std::string& error) {
    if (!event.isObject()) {
        error = "event must be a JSON object";
        return false;
    }
    for (const char* k : {"type", "source", "severity"}) {
        if (!event.findString(k)) {
            error = std::string("event field '") + k + "' must be a string";
            return false;
        }
    }
    const std::string stamp = std::to_string(edgeagent::ipc::monotonicMs());
    if (!event.find("version")) event.set("version", Json::integer(1));
    if (!event.findString("event_id")) event.set("event_id", Json::string("ev-" + stamp + "-" + std::to_string(seq)));
    if (!event.findString("correlation_id")) {
        event.set("correlation_id", Json::string("corr-" + stamp + "-" + std::to_string(seq)));
    }
    if (!event.findString("resource_id")) event.set("resource_id", Json::string("system"));
    if (!event.findString("observed_at")) event.set("observed_at", Json::string(isoNow()));
    if (!event.find("monotonic_ms")) event.set("monotonic_ms", Json::integer(edgeagent::ipc::monotonicMs()));
    if (!event.find("data")) event.set("data", Json::object());
    return true;
}

class Agent {
public:
    Agent(const Options& o, Tracer& tracer) : opt_(o), tracer_(tracer), tools_(o.procRoot, &services_) {}

    Json runTask(const Json& event) {
        const std::string taskId = "task-" + std::to_string(++taskSeq_);
        const std::string* corrPtr = event.findString("correlation_id");
        const std::string corr = corrPtr ? *corrPtr : taskId;
        std::unique_ptr<edgeagent::ipc::SpawningChannel> channel;
        if (!opt_.worker.empty()) {
            // On-demand worker per task (plan §3.2), started lazily at the first model
            // exchange, i.e. after rule-first evidence. Lifecycle management comes in T06/T07.
            channel = std::make_unique<edgeagent::ipc::SpawningChannel>(
                splitArgs(opt_.worker), [this, taskId, corr](bool ok, pid_t pid, const std::string& err) {
                    Json t = Json::object();
                    t.set("kind", Json::string(ok ? "worker_started" : "worker_start_failed"))
                        .set("task_id", Json::string(taskId))
                        .set("correlation_id", Json::string(corr));
                    if (ok) {
                        t.set("pid", Json::integer(pid));
                    } else {
                        t.set("error", Json::string(err));
                    }
                    tracer_.write(t);
                });
        }
        edgeagent::scheduler::TaskRunner runner(opt_.task, channel.get(), tools_,
                                                [this](const Json& r) { tracer_.write(r); });
        Json report = runner.run(event, taskId);
        if (channel && channel->started()) {
            Json t = Json::object();
            t.set("kind", Json::string("worker_stopped")).set("task_id", Json::string(taskId));
            t.set("correlation_id", Json::string(corr));
            t.set("how", Json::string(channel->stop()));
            tracer_.write(t);
        }
        if (!opt_.reportDir.empty()) {
            std::ofstream f(opt_.reportDir + "/" + taskId + ".json");
            f << report.dump() << '\n';
        }
        return report;
    }

private:
    const Options& opt_;
    Tracer& tracer_;
    edgeagent::tools::SystemctlQuery services_;
    edgeagent::tools::ToolExecutor tools_;
    int taskSeq_ = 0;
};

int runEventFile(const Options& opt, Tracer& tracer) {
    std::ifstream in(opt.eventFile);
    if (!in) {
        std::fprintf(stderr, "agentd: cannot read %s\n", opt.eventFile.c_str());
        return 2;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    auto parsed = edgeagent::parseJson(ss.str());
    std::string err;
    if (!parsed.ok || !normaliseEvent(parsed.value, 1, err)) {
        std::fprintf(stderr, "agentd: invalid event: %s\n", parsed.ok ? err.c_str() : parsed.error.c_str());
        return 2;
    }
    Agent agent(opt, tracer);
    const Json report = agent.runTask(parsed.value);
    std::printf("%s\n", report.dump().c_str());
    return 0;
}

int watchCpu(const Options& opt, Tracer& tracer, const sigset_t& stopSignals) {
    using namespace edgeagent::resource;
    Agent agent(opt, tracer);
    ProcfsReader reader(opt.procRoot);
    Sample prev = reader.read(systemClock());
    int above = 0;
    int tasks = 0;
    int64_t cooldownUntil = 0;
    std::fprintf(stderr, "agentd %s: watching CPU (threshold %.1f%%, %d samples)\n", edgeagent::version(),
                 opt.cpuThreshold, opt.cpuSamples);
    for (;;) {
        timespec wait{1, 0};
        const int sig = sigtimedwait(&stopSignals, nullptr, &wait);
        if (sig > 0) {
            std::fprintf(stderr, "agentd: received signal %d, shutting down\n", sig);
            return 0;
        }
        Sample cur = reader.read(systemClock());
        const SystemSnapshot snap = computeSnapshot(prev, cur, {3});
        prev = std::move(cur);
        if (!snap.cpu.ok()) continue;
        const double busy = snap.cpu.value.busy_pct;
        above = busy >= opt.cpuThreshold ? above + 1 : 0;
        if (above < opt.cpuSamples || edgeagent::ipc::monotonicMs() < cooldownUntil) continue;

        Json data = Json::object();
        data.set("busy_pct", Json::number(busy, 2)).set("consecutive_samples", Json::integer(above));
        data.set("threshold_pct", Json::number(opt.cpuThreshold, 1));
        Json event = Json::object();
        event.set("type", Json::string("cpu_runaway")).set("source", Json::string("system_monitor"));
        event.set("severity", Json::string(busy >= 95.0 ? "critical" : "warning"));
        event.set("data", std::move(data));
        std::string err;
        normaliseEvent(event, tasks + 1, err);
        const Json report = agent.runTask(event);
        std::printf("%s\n", report.dump().c_str());
        std::fflush(stdout);
        above = 0;
        cooldownUntil = edgeagent::ipc::monotonicMs() + static_cast<int64_t>(opt.cooldownS) * 1000;
        prev = reader.read(systemClock());  // the task itself took time; restart the delta
        if (opt.maxTasks > 0 && ++tasks >= opt.maxTasks) return 0;
    }
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&](const char* name) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "agentd: %s needs a value\n", name);
                std::exit(2);
            }
            return argv[++i];
        };
        auto num = [&](const char* name, long lo, long hi) {
            long v = 0;
            if (!parseLong(next(name), lo, hi, v)) {
                std::fprintf(stderr, "agentd: %s must be %ld..%ld\n", name, lo, hi);
                std::exit(2);
            }
            return v;
        };
        if (a == "--version") {
            std::printf("agentd %s (ipc protocol v%d)\n", edgeagent::version(), edgeagent::kIpcProtocolVersion);
            return 0;
        } else if (a == "--help") {
            printUsage(argv[0]);
            return 0;
        } else if (a == "--event") {
            opt.eventFile = next("--event");
        } else if (a == "--watch-cpu") {
            opt.watchCpu = true;
        } else if (a == "--worker") {
            opt.worker = next("--worker");
        } else if (a == "--trace") {
            opt.traceFile = next("--trace");
        } else if (a == "--report-dir") {
            opt.reportDir = next("--report-dir");
        } else if (a == "--proc-root") {
            opt.procRoot = next("--proc-root");
        } else if (a == "--no-rule-first") {
            opt.task.rule_first_evidence = false;
        } else if (a == "--max-tool-calls") {
            opt.task.max_tool_calls = static_cast<int>(num("--max-tool-calls", 1, 8));
        } else if (a == "--task-deadline-ms") {
            opt.task.task_deadline_ms = num("--task-deadline-ms", 1000, 600000);
        } else if (a == "--step-timeout-ms") {
            opt.task.step_timeout_ms = num("--step-timeout-ms", 100, 300000);
        } else if (a == "--cpu-threshold") {
            opt.cpuThreshold = static_cast<double>(num("--cpu-threshold", 1, 100));
        } else if (a == "--cpu-samples") {
            opt.cpuSamples = static_cast<int>(num("--cpu-samples", 1, 60));
        } else if (a == "--cooldown-s") {
            opt.cooldownS = static_cast<int>(num("--cooldown-s", 0, 3600));
        } else if (a == "--max-tasks") {
            opt.maxTasks = static_cast<int>(num("--max-tasks", 0, 1000000));
        } else {
            std::fprintf(stderr, "agentd: unknown argument '%s'\n", argv[i]);
            printUsage(argv[0]);
            return 2;
        }
    }
    if (opt.eventFile.empty() == !opt.watchCpu) {
        std::fprintf(stderr, "agentd: give exactly one of --event FILE or --watch-cpu\n");
        printUsage(argv[0]);
        return 2;
    }

    sigset_t stopSignals;
    sigemptyset(&stopSignals);
    sigaddset(&stopSignals, SIGTERM);
    sigaddset(&stopSignals, SIGINT);
    if (pthread_sigmask(SIG_BLOCK, &stopSignals, nullptr) != 0) {
        std::perror("agentd: pthread_sigmask");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);  // IPC uses MSG_NOSIGNAL; this also covers stdio pipes

    Tracer tracer;
    if (!tracer.open(opt.traceFile)) {
        std::fprintf(stderr, "agentd: cannot open trace file %s\n", opt.traceFile.c_str());
        return 2;
    }
    return opt.watchCpu ? watchCpu(opt, tracer, stopSignals) : runEventFile(opt, tracer);
}
