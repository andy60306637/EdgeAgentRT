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
    uncitedEvidenceIgnored();
    facts();
    return edgeagent::test::finish();
}
