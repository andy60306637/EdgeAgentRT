// agentd: EdgeAgentRT C++ control plane.
//
//   agentd --event FILE [options]   run one task for the event in FILE, print the report
//   agentd --daemon [options]       thread-per-module runtime (ADR-08): monitors and an
//                                   optional FIFO intake feed a bounded event queue; the
//                                   scheduler runs one task per event; SIGTERM/SIGINT stop it
//   agentd --watch-cpu [options]    same as --daemon --monitors cpu (kept from the M1 slice)
//
// Task options:
//   --worker "CMD ARGS"   ai-worker command (gets the IPC socket as fd 3); omit = rule-only
//   --trace FILE          append JSONL trace records (default: stderr)
//   --report-dir DIR      also write each report to DIR/<task_id>.json
//   --proc-root DIR       procfs root for tools and the monitor (default /proc)
//   --usual-rss FILE      usual resident sizes for get_process_stats (edgeagent-ctl baseline
//                         learn-memory; default /var/lib/edgeagent/baselines/usual-rss.json; "" = none)
//   --max-tool-calls N    --task-deadline-ms N    --step-timeout-ms N
//   --no-rule-first       let the model choose evidence even for known P0 event types
//   --no-rule-authoritative  ask the model even when the rule explains a known event (ablation)
//   --no-culprit-candidates  let the model name any culprit id (M3 A' interface; ablation for E2 v4).
//                         Default: it picks from the candidates the evidence supports
//   --culprit-pick model|order  who picks among the candidates in the fixed workflow (default model).
//                         order: agentd's fixed order (E2 v5), no model; grounding still checks it
//   --recovery-policy FILE  enable recovery (M4): restart allow-listed units through edgeagent-helper
//   --helper-socket PATH  (/run/edgeagent-helper/helper.sock)   --audit-log FILE (/var/lib/edgeagent/audit.jsonl)
//   --model-managed       start/stop the model server on demand through edgeagent-helper (T06)
//   --model-port N (8080)  --model-need-mib N (1600)  --model-margin-mib N (512)
//   --model-load-timeout-s N (90)
//   Keep-alive: fixed, --model-keepalive-s N (60). Never unloaded while an event is waiting (T07).
//   --model-keepalive-adaptive (T07, opt-in; E3b did not support it as the default): the window
//   follows the recent idle gaps between tasks (1.5 x their median, within --model-keepalive-max-s N
//   (300), else --model-keepalive-min-s N (0)), and holds at the maximum once starts reach half of
//   --model-starts-per-hour N (30, the helper's cap).
//   --react               let the model choose its own evidence (constrained ReAct). Default since M4:
//                         fixed workflow, where agentd gathers a fixed evidence set and the model only
//                         names the culprit (better on held-out v1-v3). --fixed-workflow is accepted.
// Investigation (C1, docs/design/anomaly-investigation.md):
//   --apps-dir DIR        applications to watch (*.conf, e.g. /etc/edgeagentrt/apps.d); enables the
//                         app_anomaly / peer_connection_anomaly workflow and, in the daemon, the apps
//                         and connections monitors
//   --capture-dir DIR     edgeagent-capture's files (/var/lib/edgeagent-capture)
// History and retention (T08, docs/design/history-store.md):
//   --history-db FILE     task history (SQLite), e.g. /var/lib/edgeagent/history.db; reports then carry
//                         earlier tasks of the same event type and resource ("history")
//   --retention-days N (30)  --history-max-mib N (100)  --reports-max-mib N (100): applied to the
//                         history and to the report files in --report-dir, at start and hourly
//   --telemetry-dir DIR   S1: record raw telemetry there (docs/design/telemetry-format.md; default: off)
//   --telemetry-max-mib N (500)  --telemetry-step-ms N (5000)
//   --investigation-open-steps N  C2 open mode: after the fixed workflow the model may request up to
//                         N (0-8) more read-only tools and answer "other" (default 0: the C1 workflow)
//   --investigation-deadline-ms N  deadline of an investigation task (default: --task-deadline-ms)
//   --assessment model|rule  who writes the report's assessment (default model; rule = no model)
// Daemon options:
//   --monitors LIST       comma list of cpu,memory,service,apps,connections, or "none" (default:
//                         all; apps and connections only with --apps-dir)
//   --service-interval-ms N (2000)   --watch-units U1,U2 (default: the allow-listed units)
//   --systemctl PATH      systemctl binary for the service monitor and tools (tests)
//   --journalctl PATH     journalctl binary for get_service_logs (tests)
//   --cpu-threshold PCT (85)   --cpu-samples N (3)
//   --mem-available-pct PCT (10)   --mem-samples N (3)
//   --sample-interval-ms N (1000)  --cooldown-s N (60: re-raise interval of a persisting condition)
//   --queue-capacity N (32)   --event-fifo PATH (JSON-line intake, created mode 0600)
//   --control-socket PATH  operator approvals (ADR-22; needs --recovery-policy): edgeagent-ctl
//                          lists, approves and denies; only root may decide
//   --health-interval-s N (10)   --max-tasks N (0 = unlimited)
//
// Signals: SIGTERM/SIGINT are blocked in every thread and consumed by the main thread
// with sigtimedwait; stopping cancels every wait, including an in-flight task.
// Under systemd (Type=notify) agentd sends READY=1/STOPPING=1, and WATCHDOG=1 only while
// no module thread is stalled (WatchdogSec in deploy/systemd/agentd.service).

#include <pthread.h>
#include <signal.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>

#include "edgeagent/investigate/appconf.hpp"
#include "edgeagent/investigate/probes.hpp"
#include "edgeagent/investigate/applog.hpp"
#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/json.hpp"
#include "edgeagent/runtime/agent.hpp"
#include "edgeagent/runtime/daemon.hpp"
#include "edgeagent/version.hpp"

namespace {

using edgeagent::Json;
namespace rt = edgeagent::runtime;

struct Options {
    std::string eventFile;
    bool daemon = false;
    std::string traceFile;
    rt::DaemonConfig d;
};

void printUsage(const char* prog) {
    std::printf(
        "Usage: %s (--event FILE | --daemon | --watch-cpu) [--worker \"CMD ARGS\"] [--trace FILE]\n"
        "          [--report-dir DIR] [--proc-root DIR] [--usual-rss FILE] [--max-tool-calls N] [--task-deadline-ms N]\n"
        "          [--step-timeout-ms N] [--no-rule-first] [--no-rule-authoritative] [--no-culprit-candidates]\n"
        "          [--culprit-pick model|order] [--react] [--recovery-policy FILE] [--helper-socket PATH]\n"
        "          [--audit-log FILE]\n"
        "          [--model-managed] [--model-port N] [--model-need-mib N] [--model-margin-mib N]\n"
        "          [--model-keepalive-s N | --model-keepalive-adaptive [--model-keepalive-min-s N]\n"
        "          [--model-keepalive-max-s N]]\n"
        "          [--model-starts-per-hour N] [--model-load-timeout-s N]\n"
        "          [--monitors cpu,memory,service|none] [--cpu-threshold PCT] [--cpu-samples N]\n"
        "          [--service-interval-ms N] [--watch-units U1,U2] [--systemctl PATH]\n"
        "          [--journalctl PATH]\n"
        "          [--mem-available-pct PCT] [--mem-samples N] [--sample-interval-ms N] [--cooldown-s N]\n"
        "          [--queue-capacity N] [--event-fifo PATH] [--control-socket PATH]\n"
        "          [--health-interval-s N] [--max-tasks N]\n"
        "          [--apps-dir DIR] [--capture-dir DIR] [--assessment model|rule]\n"
        "          [--investigation-open-steps N] [--investigation-deadline-ms N]\n"
        "          [--history-db FILE] [--retention-days N] [--history-max-mib N] [--reports-max-mib N]\n"
        "          [--telemetry-dir DIR] [--telemetry-max-mib N] [--telemetry-step-ms N]\n"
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

bool parseMonitors(const std::string& list, rt::DaemonConfig& d) {
    d.cpuMonitor = false;
    d.memoryMonitor = false;
    d.serviceMonitor = false;
    d.appMonitor = false;
    d.connectionMonitor = false;
    if (list == "none") return true;
    std::stringstream ss(list);
    std::string item;
    while (std::getline(ss, item, ',')) {
        if (item == "cpu") {
            d.cpuMonitor = true;
        } else if (item == "memory") {
            d.memoryMonitor = true;
        } else if (item == "service") {
            d.serviceMonitor = true;
        } else if (item == "apps") {
            d.appMonitor = true;
        } else if (item == "connections") {
            d.connectionMonitor = true;
        } else {
            return false;
        }
    }
    return true;
}

int runEventFile(const Options& opt, rt::Tracer& tracer) {
    std::ifstream in(opt.eventFile);
    if (!in) {
        std::fprintf(stderr, "agentd: cannot read %s\n", opt.eventFile.c_str());
        return 2;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    auto parsed = edgeagent::parseJson(ss.str());
    std::string err;
    if (!parsed.ok || !rt::normaliseEvent(parsed.value, 1, err)) {
        std::fprintf(stderr, "agentd: invalid event: %s\n", parsed.ok ? err.c_str() : parsed.error.c_str());
        return 2;
    }
    rt::Agent agent(opt.d.agent, tracer, nullptr);
    const Json report = agent.runTask(parsed.value);
    rt::ReportOutput out(opt.d.reportDir);
    const std::string* taskId = report.findString("task_id");
    out.emit(taskId ? *taskId : "task-1", report);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    rt::DaemonConfig& d = opt.d;
    // Product default (M4): events the rule cannot explain go to the fixed workflow. On held-out
    // v1-v3 it beat constrained ReAct every time (F08-F11: 22 vs 17, 29 vs 23, 29 vs 20).
    d.agent.task.fixed_workflow = true;
    std::string appsDir;
    std::string captureDir = "/var/lib/edgeagent-capture";
    bool assessByModel = true;
    int openSteps = 0;
    int64_t investigationDeadlineMs = 0;  // 0: --task-deadline-ms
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
        } else if (a == "--daemon") {
            opt.daemon = true;
        } else if (a == "--watch-cpu") {
            opt.daemon = true;
            d.cpuMonitor = true;
            d.memoryMonitor = false;
            d.serviceMonitor = false;
        } else if (a == "--worker") {
            d.agent.worker = next("--worker");
        } else if (a == "--trace") {
            opt.traceFile = next("--trace");
        } else if (a == "--report-dir") {
            d.reportDir = next("--report-dir");
        } else if (a == "--proc-root") {
            d.agent.procRoot = next("--proc-root");
        } else if (a == "--usual-rss") {
            d.agent.usualRssPath = next("--usual-rss");  // "" = none
        } else if (a == "--no-rule-first") {
            d.agent.task.rule_first_evidence = false;
        } else if (a == "--fixed-workflow") {
            d.agent.task.fixed_workflow = true;  // the default; kept for older scripts
        } else if (a == "--react") {
            d.agent.task.fixed_workflow = false;
        } else if (a == "--recovery-policy") {
            const std::string path = next("--recovery-policy");
            std::string err;
            if (!edgeagent::recovery::loadRecoveryPolicy(path, d.agent.recoveryPolicy, err)) {
                std::fprintf(stderr, "agentd: invalid recovery policy: %s\n", err.c_str());
                return 2;
            }
            d.agent.recoveryEnabled = true;
        } else if (a == "--model-managed") {
            d.agent.model.managed = true;
        } else if (a == "--model-port") {
            d.agent.model.port = static_cast<int>(num("--model-port", 1, 65535));
        } else if (a == "--model-need-mib") {
            d.agent.model.needMib = num("--model-need-mib", 0, 1048576);
        } else if (a == "--model-margin-mib") {
            d.agent.model.marginMib = num("--model-margin-mib", 0, 4096);
        } else if (a == "--model-keepalive-s") {
            d.agent.model.keepAliveMs = num("--model-keepalive-s", 0, 3600) * 1000;
            d.agent.model.adaptive = false;
        } else if (a == "--model-keepalive-adaptive") {
            d.agent.model.adaptive = true;
        } else if (a == "--model-keepalive-min-s") {
            d.agent.model.minKeepAliveMs = num("--model-keepalive-min-s", 0, 3600) * 1000;
        } else if (a == "--model-keepalive-max-s") {
            d.agent.model.maxKeepAliveMs = num("--model-keepalive-max-s", 0, 3600) * 1000;
        } else if (a == "--model-starts-per-hour") {
            d.agent.model.startsPerHour = static_cast<int>(num("--model-starts-per-hour", 1, 120));
        } else if (a == "--model-load-timeout-s") {
            d.agent.model.loadTimeoutMs = num("--model-load-timeout-s", 1, 600) * 1000;
        } else if (a == "--helper-socket") {
            d.agent.helperSocket = next("--helper-socket");
        } else if (a == "--audit-log") {
            d.agent.auditLog = next("--audit-log");
        } else if (a == "--culprit-pick") {
            const std::string v = next("--culprit-pick");
            if (v != "model" && v != "order") {
                std::fprintf(stderr, "agentd: --culprit-pick must be model or order\n");
                return 2;
            }
            d.agent.task.culprit_pick_order = v == "order";
        } else if (a == "--no-culprit-candidates") {
            d.agent.task.culprit_candidates = false;  // E2 v4 ablation: the M3 A' free culprit id
        } else if (a == "--no-rule-authoritative") {
            d.agent.task.rule_authoritative = false;
        } else if (a == "--max-tool-calls") {
            d.agent.task.max_tool_calls = static_cast<int>(num("--max-tool-calls", 1, 8));
        } else if (a == "--task-deadline-ms") {
            d.agent.task.task_deadline_ms = num("--task-deadline-ms", 1000, 600000);
        } else if (a == "--step-timeout-ms") {
            d.agent.task.step_timeout_ms = num("--step-timeout-ms", 100, 300000);
        } else if (a == "--monitors") {
            if (!parseMonitors(next("--monitors"), d)) {
                std::fprintf(stderr, "agentd: --monitors takes cpu,memory,service,apps,connections or none\n");
                return 2;
            }
        } else if (a == "--cpu-threshold") {
            d.cpuThresholdPct = static_cast<double>(num("--cpu-threshold", 1, 100));
        } else if (a == "--cpu-samples") {
            d.cpuSamples = static_cast<int>(num("--cpu-samples", 1, 60));
        } else if (a == "--mem-available-pct") {
            d.memAvailablePct = static_cast<double>(num("--mem-available-pct", 1, 99));
        } else if (a == "--mem-samples") {
            d.memSamples = static_cast<int>(num("--mem-samples", 1, 60));
        } else if (a == "--sample-interval-ms") {
            d.sampleIntervalMs = num("--sample-interval-ms", 100, 60000);
        } else if (a == "--cooldown-s") {
            d.reraiseMs = num("--cooldown-s", 0, 3600) * 1000;
        } else if (a == "--queue-capacity") {
            d.queueCapacity = static_cast<std::size_t>(num("--queue-capacity", 1, 4096));
        } else if (a == "--service-interval-ms") {
            d.serviceIntervalMs = num("--service-interval-ms", 200, 60000);
        } else if (a == "--watch-units") {
            std::stringstream ss(next("--watch-units"));
            std::string u;
            d.watchUnits.clear();
            while (std::getline(ss, u, ',')) {
                if (!u.empty()) d.watchUnits.push_back(u);
            }
        } else if (a == "--systemctl") {
            d.agent.systemctl = next("--systemctl");
        } else if (a == "--journalctl") {
            d.agent.journalctl = next("--journalctl");
        } else if (a == "--event-fifo") {
            d.eventFifo = next("--event-fifo");
        } else if (a == "--control-socket") {
            d.controlSocket = next("--control-socket");
        } else if (a == "--health-interval-s") {
            d.healthIntervalMs = num("--health-interval-s", 1, 3600) * 1000;
        } else if (a == "--apps-dir") {
            appsDir = next("--apps-dir");
        } else if (a == "--capture-dir") {
            captureDir = next("--capture-dir");
        } else if (a == "--history-db") {
            d.historyDb = next("--history-db");
        } else if (a == "--retention-days") {
            d.retention.maxAgeS = num("--retention-days", 1, 3650) * 86400;
        } else if (a == "--history-max-mib") {
            d.retention.maxDbBytes = num("--history-max-mib", 1, 100000) << 20;
        } else if (a == "--reports-max-mib") {
            d.retention.maxReportBytes = num("--reports-max-mib", 1, 100000) << 20;
        } else if (a == "--telemetry-dir") {
            d.telemetryDir = next("--telemetry-dir");
        } else if (a == "--telemetry-max-mib") {
            d.telemetryMaxBytes = static_cast<int64_t>(num("--telemetry-max-mib", 1, 100000)) << 20;
        } else if (a == "--telemetry-step-ms") {
            d.telemetryStepMs = num("--telemetry-step-ms", 100, 60000);
        } else if (a == "--investigation-open-steps") {
            openSteps = static_cast<int>(num("--investigation-open-steps", 0, 8));
        } else if (a == "--investigation-deadline-ms") {
            investigationDeadlineMs = num("--investigation-deadline-ms", 1000, 600000);
        } else if (a == "--assessment") {
            const std::string v = next("--assessment");
            if (v != "model" && v != "rule") {
                std::fprintf(stderr, "agentd: --assessment must be model or rule\n");
                return 2;
            }
            assessByModel = v == "model";
        } else if (a == "--max-tasks") {
            d.maxTasks = static_cast<int>(num("--max-tasks", 0, 1000000));
        } else {
            std::fprintf(stderr, "agentd: unknown argument '%s'\n", argv[i]);
            printUsage(argv[0]);
            return 2;
        }
    }
    if (d.agent.task.culprit_pick_order && (!d.agent.task.fixed_workflow || !d.agent.task.culprit_candidates)) {
        std::fprintf(stderr, "agentd: --culprit-pick order needs the fixed workflow and the culprit candidates\n");
        return 2;
    }
    if (d.agent.model.minKeepAliveMs > d.agent.model.maxKeepAliveMs) {
        std::fprintf(stderr, "agentd: --model-keepalive-min-s is above --model-keepalive-max-s\n");
        return 2;
    }
    if (opt.eventFile.empty() == !opt.daemon) {
        std::fprintf(stderr, "agentd: give exactly one of --event FILE or --daemon (--watch-cpu)\n");
        printUsage(argv[0]);
        return 2;
    }

    if (!appsDir.empty()) {
        auto inv = std::make_shared<edgeagent::scheduler::InvestigationConfig>();
        std::vector<std::string> errors;
        for (auto& c : edgeagent::investigate::loadAppConfigs(appsDir, errors)) {
            // a log line naming the app's interface (sim0 is down) is about the network, and one
            // naming its storage path (only 0 MiB free on /var/lib/...) is about storage
            edgeagent::investigate::markAppAreas(c);
            edgeagent::scheduler::InvestigatedApp app;
            if (opt.daemon) app.log = std::make_shared<edgeagent::investigate::AppLog>(c.unit, d.agent.journalctl);
            app.config = std::move(c);
            inv->apps.push_back(std::move(app));
        }
        for (const auto& e : errors) std::fprintf(stderr, "agentd: %s: %s\n", appsDir.c_str(), e.c_str());
        inv->captureDir = captureDir;
        inv->systemctl = d.agent.systemctl;
        inv->probe.procRoot = d.agent.procRoot;
        inv->probe.journalctl = d.agent.journalctl;
        inv->minWallS = edgeagent::kBuildEpochS;
        inv->modelAssesses = assessByModel;
        inv->taskDeadlineMs = investigationDeadlineMs ? investigationDeadlineMs : d.agent.task.task_deadline_ms;
        inv->openSteps = openSteps;
        inv->stepTimeoutMs = d.agent.task.step_timeout_ms;
        d.agent.investigation = std::move(inv);
    }

    // Block the stop signals before any thread exists, so every thread inherits the mask
    // and only the main thread's sigtimedwait consumes them.
    sigset_t stopSignals;
    sigemptyset(&stopSignals);
    sigaddset(&stopSignals, SIGTERM);
    sigaddset(&stopSignals, SIGINT);
    if (pthread_sigmask(SIG_BLOCK, &stopSignals, nullptr) != 0) {
        std::perror("agentd: pthread_sigmask");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);  // IPC uses MSG_NOSIGNAL; this also covers stdio pipes

    rt::Tracer tracer;
    if (!tracer.open(opt.traceFile)) {
        std::fprintf(stderr, "agentd: cannot open trace file %s\n", opt.traceFile.c_str());
        return 2;
    }
    if (!opt.daemon) return runEventFile(opt, tracer);
    std::fprintf(stderr, "agentd %s: daemon (cpu %s, memory %s, service %s, queue %zu%s%s)\n", edgeagent::version(),
                 d.cpuMonitor ? "on" : "off", d.memoryMonitor ? "on" : "off", d.serviceMonitor ? "on" : "off",
                 d.queueCapacity,
                 d.eventFifo.empty() ? "" : ", intake ", d.eventFifo.c_str());
    return rt::runDaemon(d, tracer, stopSignals);
}
