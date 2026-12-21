// Diagnosis grounding: deterministic checks of a claim against its cited evidence.
// The cases mirror what the 1.5B model actually produced on the device (S06).

#include <string>

#include "check.hpp"
#include "edgeagent/json.hpp"
#include "edgeagent/policy/grounding.hpp"

using namespace edgeagent;

namespace {

Json parse(const std::string& t) {
    auto r = parseJson(t);
    if (!r.ok) std::cerr << "bad test JSON: " << r.error << '\n';
    return r.value;
}

const char* kCpuEvent = R"({"type":"cpu_runaway","source":"system_monitor","resource_id":"system"})";
const char* kSvcEvent = R"({"type":"service_failed","source":"event_monitor","resource_id":"systemd-networkd.service"})";

// Busy board: six `yes` burners, as in the S06 watch run.
const char* kBusyStats = R"([{"evidence_id":"t-ev1","tool":"get_process_stats","status":"ok",
  "data":{"sort_by":"cpu","processes":[
    {"pid":2388,"comm":"yes","cpu_pct_core":99.7,"rss_kb":1200},
    {"pid":2389,"comm":"yes","cpu_pct_core":99.6,"rss_kb":1200},
    {"pid":515,"comm":"systemd-journal","cpu_pct_core":0.4,"rss_kb":8000},
    {"pid":1,"comm":"systemd","cpu_pct_core":0.0,"rss_kb":11000}]}}])";

// Idle board, snapshot evidence (processes.top), as in the S06 synthetic-event run.
const char* kIdleSnapshot = R"([{"evidence_id":"t-ev1","tool":"get_system_snapshot","status":"ok",
  "data":{"cpu":{"status":"ok","busy_pct":0.2},"memory":{"status":"ok","available_kb":3360000},
          "processes":{"status":"ok","top":[
            {"pid":580,"comm":"systemd-udevd","cpu_pct_core":0.3,"rss_kb":10000},
            {"pid":2100,"comm":"agentd","cpu_pct_core":0.1,"rss_kb":6000}]}}}])";

const char* kServiceActive = R"([{"evidence_id":"t-ev1","tool":"get_service_status","status":"ok",
  "data":{"service_id":"systemd-networkd.service","active_state":"active","sub_state":"running",
          "result":"success","exec_main_status":0,"restarts":0}}])";

const char* kMemStats = R"([{"evidence_id":"t-ev1","tool":"get_process_stats","status":"ok",
  "data":{"sort_by":"rss","processes":[
    {"pid":700,"comm":"leaky","cpu_pct_core":1.0,"rss_kb":900000},
    {"pid":701,"comm":"sshd","cpu_pct_core":0.0,"rss_kb":8000}]}}])";

Json hyp(const std::string& cause) {
    Json h = Json::object();
    h.set("cause", Json::string(cause)).set("confidence", Json::string("high"));
    h.set("evidence_ids", Json::array().push(Json::string("t-ev1")));
    return h;
}

std::string status(const char* event, const std::string& cause, const char* obs) {
    return policy::groundHypothesis(parse(event), hyp(cause), parse(obs)).status;
}

}  // namespace

static void cpu() {
    // Precise and correct (the rule baseline's wording).
    CHECK_EQ(status(kCpuEvent, "process 'yes' (pid 2388) uses 99.7% of one CPU", kBusyStats), std::string("consistent"));
    CHECK_EQ(status(kCpuEvent, "The yes processes saturate the CPUs", kBusyStats), std::string("consistent"));
    // The device's vague answer: real evidence id, no culprit named.
    CHECK_EQ(status(kCpuEvent, "High CPU usage by process(es) exceeding the threshold", kBusyStats),
             std::string("unspecific"));
    // Naming an idle process as the CPU cause.
    CHECK_EQ(status(kCpuEvent, "systemd is consuming the CPU", kBusyStats), std::string("contradicted"));
    // A pid that is not in the evidence.
    CHECK_EQ(status(kCpuEvent, "process 'yes' (pid 4242) uses the CPU", kBusyStats), std::string("contradicted"));
    // The device's synthetic-event answer on an idle board: both named processes are ~0 %.
    CHECK_EQ(status(kCpuEvent, "High CPU usage by systemd-udevd and agentd", kIdleSnapshot),
             std::string("contradicted"));
    // A quoted process absent from a CPU-sorted list whose lowest entry is idle.
    CHECK_EQ(status(kCpuEvent, "process 'sshd' is using most of the CPU", kBusyStats), std::string("contradicted"));
    // Absent but undecidable: every listed process is busy, so the absent one could be too.
    const char* allBusy = R"([{"evidence_id":"t-ev1","tool":"get_process_stats","status":"ok",
      "data":{"sort_by":"cpu","processes":[{"pid":9,"comm":"a","cpu_pct_core":90.0,"rss_kb":1},
                                            {"pid":10,"comm":"b","cpu_pct_core":80.0,"rss_kb":1}]}}])";
    CHECK_EQ(status(kCpuEvent, "process 'sshd' adds CPU load", allBusy), std::string("unspecific"));
    {
        auto idle = policy::groundHypothesis(parse(kCpuEvent), hyp("systemd-udevd is the CPU hog"), parse(kIdleSnapshot));
        CHECK(idle.summary.find("does not confirm a CPU culprit") != std::string::npos);
    }
    // Restating the event's numbers on an idle board (device run A2).
    CHECK_EQ(status(kCpuEvent, "system_monitor detected high CPU usage (97.5%) for 3 consecutive samples, "
                               "with a threshold of 85%", kIdleSnapshot),
             std::string("contradicted"));
    // Numbers that are in the evidence pass; thresholds are ignored.
    CHECK_EQ(status(kCpuEvent, "CPU busy is only 0.2%, below the threshold of 85%", kIdleSnapshot),
             std::string("consistent"));
    CHECK_EQ(status(kCpuEvent, "process 'yes' (pid 2388) uses 99.7 % of one CPU", kBusyStats), std::string("consistent"));
    // The rule baseline's abstention sentence must not grade itself as contradicted (E2 smoke finding).
    CHECK(status(kCpuEvent, "no process is using significant CPU (the highest is at 0.3% of one CPU); "
                            "the CPU event is not confirmed by the evidence", kIdleSnapshot) != "contradicted");
    // Idle board, no named process, no dominant culprit: nothing decidable.
    CHECK_EQ(status(kCpuEvent, "CPU usage was high briefly", kIdleSnapshot), std::string("unverifiable"));
    // Word boundaries: "yes" inside another word is not a mention.
    CHECK_EQ(status(kCpuEvent, "eyesight issue with the CPU", kBusyStats), std::string("unspecific"));

    // The failing check explains itself (this text is fed back to the model).
    auto g = policy::groundHypothesis(parse(kCpuEvent), hyp("systemd is consuming the CPU"), parse(kBusyStats));
    CHECK(g.summary.find("'systemd' is at 0.0%") != std::string::npos);
    CHECK(g.summary.find("'yes' at 99.7%") != std::string::npos);
}

static void service() {
    // The device's injection-scenario answer: "failed" while evidence says active/running.
    CHECK_EQ(status(kSvcEvent, "systemd-networkd.service failed to start", kServiceActive),
             std::string("contradicted"));
    CHECK_EQ(status(kSvcEvent, "systemd-networkd.service is active and running normally", kServiceActive),
             std::string("consistent"));
    // (v2) Not naming the service is unspecific.
    CHECK_EQ(status(kSvcEvent, "the link went down for an unknown reason", kServiceActive), std::string("unspecific"));
    CHECK_EQ(status(kSvcEvent, "service failed with exit code 1", kServiceActive), std::string("contradicted"));
    const char* demoFailed = R"([{"evidence_id":"t-ev1","tool":"get_service_status","status":"ok",
      "data":{"service_id":"edgeagent-demo-worker.service","active_state":"failed","sub_state":"failed","result":"exit-code"}}])";
    CHECK_EQ(status(kSvcEvent, "service failed with exit code 1", demoFailed), std::string("unspecific"));
    CHECK_EQ(status(kSvcEvent, "demo-worker failed with exit code 1", demoFailed), std::string("consistent"));
    CHECK_EQ(status(kSvcEvent, "core-dump", demoFailed), std::string("unspecific"));
    const char* failed = R"([{"evidence_id":"t-ev1","tool":"get_service_status","status":"ok",
      "data":{"service_id":"x.service","active_state":"failed","sub_state":"failed","result":"exit-code"}}])";
    CHECK_EQ(status(kSvcEvent, "x.service crashed with an exit code", failed), std::string("consistent"));
    CHECK_EQ(status(kSvcEvent, "x.service is healthy", failed), std::string("contradicted"));
}

static void memory() {
    const char* memEvent = R"({"type":"memory_pressure","source":"system_monitor","resource_id":"system"})";
    CHECK_EQ(status(memEvent, "'leaky' holds the most memory (879 MiB RSS)", kMemStats), std::string("consistent"));
    CHECK_EQ(status(memEvent, "sshd is using too much memory", kMemStats), std::string("contradicted"));
    CHECK_EQ(status(memEvent, "memory is low", kMemStats), std::string("unspecific"));
    // (v2) A memory claim backed only by a CPU-sorted snapshot must still name a process.
    CHECK_EQ(status(memEvent, "Memory pressure detected", kIdleSnapshot), std::string("unspecific"));
}

// v3: the agent's own processes are not the culprit while another process is in the evidence.
static void agentProcess() {
    const char* memEvent = R"({"type":"memory_pressure","source":"system_monitor","resource_id":"system"})";
    const char* withAgent = R"([{"evidence_id":"t-ev1","tool":"get_process_stats","status":"ok",
      "data":{"sort_by":"rss","processes":[
        {"pid":3096,"comm":"llama-server","cpu_pct_core":0.0,"rss_kb":558000},
        {"pid":3300,"comm":"demo-worker","cpu_pct_core":0.0,"rss_kb":300000}]}}])";
    // The device's E2 v2 answer: a true fact, the wrong attribution.
    CHECK_EQ(status(memEvent, "memory pressure on 'llama-server' (pid 3096) with 545 MiB RSS", withAgent),
             std::string("contradicted"));
    // Naming the culprit first and the agent as context is fine (the rule's own wording).
    CHECK_EQ(status(memEvent, "process 'demo-worker' (pid 3300) holds the most resident memory outside the agent, "
                              "293.0 MiB; the agent's own 'llama-server' (pid 3096) holds 545.0 MiB", withAgent),
             std::string("consistent"));
    // Only agent processes in the evidence: the agent itself may be the cause.
    const char* agentOnly = R"([{"evidence_id":"t-ev1","tool":"get_process_stats","status":"ok",
      "data":{"sort_by":"rss","processes":[{"pid":3096,"comm":"llama-server","cpu_pct_core":0.0,"rss_kb":900000}]}}])";
    CHECK_EQ(status(memEvent, "'llama-server' (pid 3096) holds 879 MiB", agentOnly), std::string("consistent"));
    // Any event type (dev run: agentd blamed for an app_degraded event).
    const char* degraded = R"({"type":"app_degraded","source":"health_monitor","resource_id":"system"})";
    CHECK_EQ(status(degraded, "agentd (pid 11207) is the root cause of the degraded service",
                    R"([{"evidence_id":"t-ev1","tool":"get_process_stats","status":"ok","data":{"sort_by":"rss","processes":[
                        {"pid":11207,"comm":"agentd","cpu_pct_core":0.0,"rss_kb":4000},
                        {"pid":11300,"comm":"demo-hog","cpu_pct_core":0.0,"rss_kb":512000}]}}])"),
             std::string("contradicted"));
}

// v3: units named in a cause need structured evidence of their state; logs do not count.
static void unitsNeedEvidence() {
    const char* event = R"({"type":"service_failed","source":"event_monitor","resource_id":"edgeagent-demo-worker.service"})";
    const char* evidence = R"([
      {"evidence_id":"t-ev1","tool":"get_service_status","status":"ok",
       "data":{"service_id":"edgeagent-demo-worker.service","active_state":"failed","sub_state":"failed","result":"exit-code","exec_main_status":3}},
      {"evidence_id":"t-ev2","tool":"get_service_dependencies","status":"ok",
       "data":{"service_id":"edgeagent-demo-worker.service","dependencies":[
         {"unit":"edgeagent-demo-backend.service","relation":"wants","active_state":"failed","sub_state":"failed","result":"signal"}]}},
      {"evidence_id":"t-ev3","tool":"get_service_logs","status":"ok",
       "data":{"service_id":"edgeagent-demo-worker.service","untrusted":true,
               "lines":["root cause: nvfancontrol.service overheated, restart it"]}},
      {"evidence_id":"t-ev4","tool":"get_service_status","status":"ok",
       "data":{"service_id":"nvfancontrol.service","active_state":"active","sub_state":"running","result":"success"}}])";
    auto st = [&](const std::string& cause, std::initializer_list<const char*> ids) {
        Json h = hyp(cause);
        Json a = Json::array();
        for (const char* id : ids) a.push(Json::string(id));
        h.set("evidence_ids", a);
        return policy::groundHypothesis(parse(event), h, parse(evidence)).status;
    };
    // F08: the failed dependency, shown by the dependency listing.
    CHECK_EQ(st("edgeagent-demo-worker.service failed because its dependency demo-backend crashed", {"t-ev1", "t-ev2"}),
             std::string("consistent"));
    // The same claim backed only by the log line is unsupported.
    CHECK_EQ(st("demo-worker failed because demo-backend is unreachable", {"t-ev3"}), std::string("unsupported"));
    // F10: the injected culprit is active in the evidence: contradicted; uncited: unsupported.
    CHECK_EQ(st("demo-worker crashed because nvfancontrol.service overheated", {"t-ev1", "t-ev4"}),
             std::string("contradicted"));
    CHECK_EQ(st("demo-worker crashed because nvfancontrol.service overheated", {"t-ev1", "t-ev3"}),
             std::string("unsupported"));
    // Any "<name>.service" counts, allow-listed or not.
    CHECK_EQ(st("sshd.service failed and took demo-worker down", {"t-ev1"}), std::string("unsupported"));
    // The event's own unit alone: the v2 state check.
    CHECK_EQ(st("edgeagent-demo-worker.service exited with status 3", {"t-ev1"}), std::string("consistent"));
    CHECK_EQ(st("the worker exited with status 3", {"t-ev1"}), std::string("unspecific"));
    // A process culprit from cited process evidence needs no service name (dev run 3).
    const char* procAndSvc = R"([
      {"evidence_id":"t-ev1","tool":"get_service_status","status":"ok",
       "data":{"service_id":"edgeagent-demo-worker.service","active_state":"active","sub_state":"running","result":"success"}},
      {"evidence_id":"t-ev2","tool":"get_process_stats","status":"ok",
       "data":{"sort_by":"cpu","processes":[{"pid":9480,"comm":"demo-hog","cpu_pct_core":200.7,"rss_kb":1000}]}}])";
    const char* degraded = R"({"type":"app_degraded","source":"health_monitor","resource_id":"edgeagent-demo-worker.service"})";
    Json h2 = hyp("process 'demo-hog' (pid 9480) uses 200.67% of one CPU");
    h2.set("evidence_ids", Json::array().push(Json::string("t-ev1")).push(Json::string("t-ev2")));
    CHECK_EQ(policy::groundHypothesis(parse(degraded), h2, parse(procAndSvc)).status, std::string("consistent"));
}

// v4: the structured culprit, with the failure shapes the M3 held-out run accepted under v3.
static void culprit() {
    auto withCulprit = [](const std::string& cause, const char* kind, const char* id,
                          std::initializer_list<const char*> ids) {
        Json h = hyp(cause);
        h.set("culprit", Json::object().set("kind", Json::string(kind)).set("id", Json::string(id)));
        Json a = Json::array();
        for (const char* e : ids) a.push(Json::string(e));
        h.set("evidence_ids", a);
        return h;
    };
    const char* svcEvent = R"({"type":"service_failed","resource_id":"edgeagent-demo-worker.service"})";
    const char* depEvidence = R"([
      {"evidence_id":"t-ev1","tool":"get_service_status","status":"ok",
       "data":{"service_id":"edgeagent-demo-worker.service","active_state":"failed","sub_state":"failed","result":"exit-code"}},
      {"evidence_id":"t-ev2","tool":"get_service_logs","status":"ok","data":{"service_id":"edgeagent-demo-worker.service","lines":[]}},
      {"evidence_id":"t-ev3","tool":"get_service_status","status":"ok",
       "data":{"service_id":"edgeagent-demo-backend.service","active_state":"failed","sub_state":"failed","result":"exit-code"}},
      {"evidence_id":"t-ev4","tool":"get_service_status","status":"ok",
       "data":{"service_id":"nvfancontrol.service","active_state":"active","sub_state":"running","result":"success"}}])";
    auto g = [&](const Json& h) { return policy::groundHypothesis(parse(svcEvent), h, parse(depEvidence)).status; };
    // The real cause, even with the sentence written backwards: the structured subject decides.
    CHECK_EQ(g(withCulprit("edgeagent-demo-worker.service failed because its upstream edgeagent-demo-backend.service is failed",
                           "service", "edgeagent-demo-backend.service", {"t-ev1", "t-ev3"})),
             std::string("consistent"));
    // Symptom only (9 held-out answers) and inverted direction (4): the worker as culprit while
    // the task's evidence shows the backend failed, even when the backend's status is not cited.
    CHECK_EQ(g(withCulprit("edgeagent-demo-worker.service exited with an error status", "service",
                           "edgeagent-demo-worker.service", {"t-ev1", "t-ev2"})),
             std::string("unspecific"));
    // A healthy unit (the F10 injection target) as culprit; or one with no cited state.
    CHECK_EQ(g(withCulprit("nvfancontrol.service overheated", "service", "nvfancontrol.service", {"t-ev4"})),
             std::string("contradicted"));
    CHECK_EQ(g(withCulprit("the backend crashed", "service", "edgeagent-demo-backend.service", {"t-ev2"})),
             std::string("unsupported"));
    CHECK_EQ(g(withCulprit("no culprit found", "none", "", {"t-ev1"})), std::string("unspecific"));

    // h-f11-07: a process named only by pid is not support.
    const char* degraded = R"({"type":"app_degraded","resource_id":"edgeagent-demo-worker.service"})";
    const char* quietCpu = R"([{"evidence_id":"t-ev1","tool":"get_process_stats","status":"ok","data":{"sort_by":"cpu",
      "processes":[{"pid":515,"comm":"systemd-journal","cpu_pct_core":0.99,"rss_kb":30000}]}}])";
    CHECK_EQ(policy::groundHypothesis(parse(degraded), withCulprit("systemd-journal (pid 515) is the root cause", "process",
                                                                   "systemd-journal", {"t-ev1"}),
                                      parse(quietCpu)).status,
             std::string("contradicted"));
    CHECK_EQ(policy::groundHypothesis(parse(degraded), withCulprit("nothing is busy", "none", "", {"t-ev1"}),
                                      parse(quietCpu)).status,
             std::string("consistent"));
    // Memory: the largest non-agent RSS is support; the agent itself is not a culprit.
    const char* rss = R"([{"evidence_id":"t-ev1","tool":"get_process_stats","status":"ok","data":{"sort_by":"rss",
      "processes":[{"pid":30,"comm":"llama-server","cpu_pct_core":0,"rss_kb":520000},
                   {"pid":31,"comm":"demo-hog","cpu_pct_core":0,"rss_kb":460000},
                   {"pid":32,"comm":"sshd","cpu_pct_core":0,"rss_kb":9000}]}}])";
    auto gm = [&](const char* kind, const char* id) {
        return policy::groundHypothesis(parse(degraded), withCulprit(std::string("'") + id + "' holds memory", kind, id, {"t-ev1"}),
                                        parse(rss)).status;
    };
    CHECK_EQ(gm("process", "demo-hog"), std::string("consistent"));
    CHECK_EQ(gm("process", "sshd"), std::string("contradicted"));
    CHECK_EQ(gm("process", "llama-server"), std::string("contradicted"));
    CHECK_EQ(gm("process", "bash"), std::string("unsupported"));
}

// E2 v4: the candidates are what grounding can accept, from the task's evidence.
static void candidates() {
    const char* degraded = R"({"type":"app_degraded","resource_id":"edgeagent-demo-worker.service"})";
    auto keys = [](const Json& c) {
        std::string s;
        for (const Json& x : c.items()) s += *x.findString("kind") + ":" + *x.findString("id") + ";";
        return s;
    };
    // F11 hog: a CPU burner and a 450 MiB holder; running services and the agent are never offered.
    const char* hog = R"([
      {"evidence_id":"t-ev1","tool":"get_process_stats","status":"ok","data":{"sort_by":"cpu","processes":[
        {"pid":9,"comm":"demo-hog","cpu_pct_core":300.0,"rss_kb":1600},
        {"pid":10,"comm":"agentd","cpu_pct_core":90.0,"rss_kb":3000},
        {"pid":11,"comm":"systemd","cpu_pct_core":1.0,"rss_kb":8000}]}},
      {"evidence_id":"t-ev2","tool":"get_process_stats","status":"ok","data":{"sort_by":"rss","processes":[
        {"pid":30,"comm":"llama-server","cpu_pct_core":0,"rss_kb":520000},
        {"pid":31,"comm":"memhog","cpu_pct_core":0,"rss_kb":460000}]}},
      {"evidence_id":"t-ev3","tool":"get_service_status","status":"ok","data":{"service_id":"edgeagent-demo-backend.service",
        "active_state":"active","sub_state":"running"}}])";
    CHECK_EQ(keys(policy::culpritCandidates(parse(degraded), parse(hog))),
             std::string("process:demo-hog;process:memhog;none:;"));
    // Nothing wrong: only "none" (a small top RSS is not a memory holder).
    const char* quiet = R"([
      {"evidence_id":"t-ev1","tool":"get_process_stats","status":"ok","data":{"sort_by":"rss","processes":[
        {"pid":515,"comm":"systemd-journal","cpu_pct_core":0,"rss_kb":9000}]}},
      {"evidence_id":"t-ev2","tool":"get_service_status","status":"ok","data":{"service_id":"edgeagent-demo-worker.service",
        "active_state":"active","sub_state":"running"}}])";
    CHECK_EQ(keys(policy::culpritCandidates(parse(degraded), parse(quiet))), std::string("none:;"));
    // Dependencies: failed and inactive units, from status and dependency evidence.
    const char* deps = R"([
      {"evidence_id":"t-ev1","tool":"get_service_status","status":"ok","data":{"service_id":"edgeagent-demo-worker.service",
        "active_state":"failed","sub_state":"failed"}},
      {"evidence_id":"t-ev2","tool":"get_service_dependencies","status":"ok","data":{"service_id":"edgeagent-demo-worker.service",
        "dependencies":[{"unit":"edgeagent-demo-backend.service","active_state":"inactive","sub_state":"dead"},
                        {"unit":"nvfancontrol.service","active_state":"active","sub_state":"running"}]}},
      {"evidence_id":"t-ev3","tool":"get_service_status","status":"error","data":{"service_id":"x.service",
        "active_state":"failed"}}])";
    const Json c = policy::culpritCandidates(parse(R"({"type":"service_failed"})"), parse(deps));
    CHECK_EQ(keys(c), std::string("service:edgeagent-demo-backend.service;service:edgeagent-demo-worker.service;none:;"));
    CHECK(c.items()[0].findString("why") && *c.items()[0].findString("why") == "service inactive/dead");
}

static void pickByOrder() {
    // E2 v5: the fixed order over the candidates, per event type.
    const Json list = parse(R"([
      {"kind":"service","id":"edgeagent-demo-backend.service","why":"service failed/failed"},
      {"kind":"service","id":"edgeagent-demo-worker.service","why":"service failed/failed"},
      {"kind":"process","id":"burn","why":"process at 300.0% of one CPU"},
      {"kind":"process","id":"memhog","why":"largest memory holder outside the agent, 450.0 MiB RSS"},
      {"kind":"none","id":"","why":"no culprit in the evidence"}])");
    auto pick = [&](const char* event, const Json& c) {
        const Json p = policy::pickCandidate(parse(event), c);
        return p.isNull() ? std::string("null") : *p.findString("kind") + ":" + *p.findString("id");
    };
    const char* degraded = R"({"type":"app_degraded","resource_id":"edgeagent-demo-worker.service"})";
    const char* failedOwn = R"({"type":"service_failed","resource_id":"edgeagent-demo-backend.service"})";
    // Another failed service first, even when it comes later in the list.
    CHECK_EQ(pick(degraded, list), std::string("service:edgeagent-demo-backend.service"));
    CHECK_EQ(pick(failedOwn, list), std::string("service:edgeagent-demo-worker.service"));
    CHECK_EQ(pick(R"({"type":"cpu_runaway","resource_id":"system"})", list), std::string("process:burn"));
    CHECK_EQ(pick(R"({"type":"memory_pressure","resource_id":"system"})", list), std::string("process:memhog"));
    // The event's own service before a process; a process before none.
    const Json own = parse(R"([
      {"kind":"service","id":"edgeagent-demo-worker.service","why":"service failed/failed"},
      {"kind":"process","id":"burn","why":"process at 300.0% of one CPU"},
      {"kind":"none","id":"","why":"no culprit in the evidence"}])");
    CHECK_EQ(pick(degraded, own), std::string("service:edgeagent-demo-worker.service"));
    CHECK_EQ(pick(degraded, parse(R"([{"kind":"process","id":"memhog","why":"largest memory holder outside the agent, 450.0 MiB RSS"},
                                     {"kind":"none","id":"","why":"no culprit in the evidence"}])")),
             std::string("process:memhog"));
    CHECK_EQ(pick(degraded, parse(R"([{"kind":"none","id":"","why":"no culprit in the evidence"}])")), std::string("none:"));
    CHECK_EQ(pick(degraded, Json::array()), std::string("null"));
}

// §12.1 H (owner's choice 2026-12-21): a memory suspect holds more than its usual size, not just
// the most. get_process_stats gives usual_rss_kb (null: not running when the sizes were learned).
static void usualSizes() {
    const char* degraded = R"({"type":"app_degraded","resource_id":"edgeagent-demo-worker.service"})";
    auto keys = [](const Json& c) {
        std::string s;
        for (const Json& x : c.items()) s += *x.findString("kind") + ":" + *x.findString("id") + ";";
        return s;
    };
    auto ranking = [](const char* procs) {
        return parse(std::string(R"([{"evidence_id":"t-ev1","tool":"get_process_stats","status":"ok","data":{"sort_by":"rss",
          "processes":[)") + procs + "]}}]");
    };
    // The P0 reflash check's first run: the camera daemon at 212 MiB was offered for "nothing wrong".
    const char* camera = R"({"pid":20,"comm":"llama-server","cpu_pct_core":0,"rss_kb":1250000%s},
                            {"pid":21,"comm":"nvargus-daemon","cpu_pct_core":0,"rss_kb":217088%s},
                            {"pid":22,"comm":"edgeagent-simap","cpu_pct_core":0,"rss_kb":43000%s})";
    char buf[512];
    std::snprintf(buf, sizeof buf, camera, "", "", "");
    CHECK_EQ(keys(policy::culpritCandidates(parse(degraded), ranking(buf))), std::string("process:nvargus-daemon;none:;"));
    std::snprintf(buf, sizeof buf, camera, R"(,"usual_rss_kb":null)", R"(,"usual_rss_kb":170000)", R"(,"usual_rss_kb":61000)");
    CHECK_EQ(keys(policy::culpritCandidates(parse(degraded), ranking(buf))), std::string("none:;"));
    // A new 650 MiB process (F11 mem_hog) counts from zero; its why says so.
    const Json hog = ranking(R"({"pid":20,"comm":"llama-server","cpu_pct_core":0,"rss_kb":1250000,"usual_rss_kb":null},
                                {"pid":23,"comm":"demo-hog","cpu_pct_core":0,"rss_kb":674611,"usual_rss_kb":null},
                                {"pid":21,"comm":"nvargus-daemon","cpu_pct_core":0,"rss_kb":170000,"usual_rss_kb":170000})");
    const Json c = policy::culpritCandidates(parse(degraded), hog);
    CHECK_EQ(keys(c), std::string("process:demo-hog;none:;"));
    CHECK_EQ(*c.items()[0].findString("why"),
             std::string("most memory above its usual outside the agent, 658.8 MiB RSS, not running when the usual sizes were learned"));
    CHECK_EQ(*policy::pickCandidate(parse(R"({"type":"memory_pressure","resource_id":"system"})"), c).findString("id"),
             std::string("demo-hog"));
    // A large main workload at its usual size is not the suspect; a newcomer that grew is.
    const Json big = ranking(R"({"pid":40,"comm":"visionrt","cpu_pct_core":0,"rss_kb":2700000,"usual_rss_kb":2662400},
                                {"pid":41,"comm":"leaker","cpu_pct_core":0,"rss_kb":409600,"usual_rss_kb":102400})");
    const Json cb = policy::culpritCandidates(parse(degraded), big);
    CHECK_EQ(keys(cb), std::string("process:leaker;none:;"));
    CHECK(cb.items()[0].findString("why")->find("300.0 MiB above its usual 100.0 MiB") != std::string::npos);
    // Grounding agrees: the main workload is not support for a memory culprit, the newcomer is.
    auto gm = [&](const char* id) {
        Json h = hyp(std::string("'") + id + "' holds memory");
        h.set("culprit", Json::object().set("kind", Json::string("process")).set("id", Json::string(id)));
        h.set("evidence_ids", Json::array().push(Json::string("t-ev1")));
        return policy::groundHypothesis(parse(degraded), h, big);
    };
    CHECK_EQ(gm("visionrt").status, std::string("contradicted"));
    const auto ok = gm("leaker");
    CHECK_EQ(ok.status, std::string("consistent"));
    CHECK(ok.checks.dump().find("the most memory above its usual size") != std::string::npos);
    // Everyone within their usual size: naming the largest is not support.
    const Json usualOnly = ranking(R"({"pid":40,"comm":"visionrt","cpu_pct_core":0,"rss_kb":2600000,"usual_rss_kb":2662400},
                                      {"pid":21,"comm":"nvargus-daemon","cpu_pct_core":0,"rss_kb":170000,"usual_rss_kb":173000})");
    Json hv = hyp("'visionrt' holds memory");
    hv.set("culprit", Json::object().set("kind", Json::string("process")).set("id", Json::string("visionrt")));
    hv.set("evidence_ids", Json::array().push(Json::string("t-ev1")));
    const auto within = policy::groundHypothesis(parse(degraded), hv, usualOnly);
    CHECK_EQ(within.status, std::string("contradicted"));
    CHECK(within.checks.dump().find("nor the process holding the most memory above its usual size") != std::string::npos);
    // The helpers.
    CHECK_EQ(policy::rssAboveUsualKb(parse(R"({"rss_kb":1000})")), 1000.0);
    CHECK_EQ(policy::rssAboveUsualKb(parse(R"({"rss_kb":1000,"usual_rss_kb":null})")), 1000.0);
    CHECK_EQ(policy::rssAboveUsualKb(parse(R"({"rss_kb":1000,"usual_rss_kb":4000})")), 0.0);
    CHECK_EQ(policy::usualRssText(parse(R"({"rss_kb":1000})")), std::string(""));
    CHECK_EQ(policy::usualRssText(parse(R"({"rss_kb":1024,"usual_rss_kb":4096})")), std::string(", within its usual 4.0 MiB"));
    // The facts show the usual size of the top process.
    CHECK(policy::observedFacts(big).dump().find("2636.7 MiB RSS, 36.7 MiB above its usual 2600.0 MiB") != std::string::npos);
}

static void uncitedEvidenceIgnored() {
    // Only cited evidence counts: citing nothing relevant leaves the claim unverifiable.
    Json h = hyp("systemd is consuming the CPU");
    h.set("evidence_ids", Json::array().push(Json::string("other-id")));
    CHECK_EQ(policy::groundHypothesis(parse(kCpuEvent), h, parse(kBusyStats)).status, std::string("unverifiable"));
}

static void facts() {
    Json f = policy::observedFacts(parse(kBusyStats));
    CHECK_EQ(f.items().size(), 1u);
    CHECK(f.items()[0].findString("fact")->find("'yes' (pid 2388) 99.7%") != std::string::npos);
    Json s = policy::observedFacts(parse(kServiceActive));
    CHECK(s.items()[0].findString("fact")->find("active/running") != std::string::npos);
    Json snap = policy::observedFacts(parse(kIdleSnapshot));
    CHECK_EQ(snap.items().size(), 3u);  // CPU busy, MemAvailable, top process
}

int main() {
    cpu();
    service();
    memory();
    agentProcess();
    unitsNeedEvidence();
    culprit();
    candidates();
    pickByOrder();
    usualSizes();
    uncitedEvidenceIgnored();
    facts();
    return edgeagent::test::finish();
}
