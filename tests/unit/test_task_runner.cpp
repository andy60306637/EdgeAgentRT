// TaskRunner state machine with scripted worker replies and fake tools: every
// path must end in a report, and the model can never bypass policy.

#include <deque>
#include <string>
#include <vector>

#include "check.hpp"
#include "edgeagent/json.hpp"
#include "edgeagent/policy/proposal_policy.hpp"
#include "edgeagent/scheduler/task_runner.hpp"

using namespace edgeagent;

namespace {

Json parse(const std::string& text) { return parseJson(text).value; }

class ScriptedChannel : public ipc::ReasoningChannel {
public:
    // Each entry: a reply template (task_id/step filled in), "TIMEOUT", or "CANCEL"
    // (cancels `token` and returns kCancelled, as a real channel on that token would).
    std::deque<std::string> script;
    std::vector<Json> requests;
    ipc::CancelToken* token = nullptr;

    ipc::ExchangeResult exchange(const Json& request, int64_t) override {
        requests.push_back(request);
        ipc::ExchangeResult r;
        if (!script.empty() && script.front() == "CANCEL") {
            script.pop_front();
            if (token) token->cancel();
            r.status = ipc::IoStatus::kCancelled;
            r.error = "cancelled";
            return r;
        }
        if (script.empty() || script.front() == "TIMEOUT") {
            if (!script.empty()) script.pop_front();
            r.status = ipc::IoStatus::kTimeout;
            r.error = "scripted timeout";
            return r;
        }
        Json reply = parse(script.front());
        script.pop_front();
        reply.set("task_id", *request.find("task_id")).set("step", *request.find("step"));
        r.status = ipc::IoStatus::kOk;
        r.reply = reply;
        return r;
    }
};

class FakeTools : public tools::ToolExecutor {
public:
    FakeTools() : tools::ToolExecutor("/nonexistent", nullptr) {}
    std::vector<std::string> calls;
    std::string serviceResult = "exit-code";
    std::string dependencies = "[]";
    tools::ToolResult run(const std::string& tool, const Json& arguments, int64_t) override {
        calls.push_back(tool + arguments.dump());
        tools::ToolResult r;
        r.status = "ok";
        if (tool == "get_process_stats") {
            r.data = parse(R"({"sort_by":"cpu","processes":[{"pid":42,"comm":"burn","cpu_pct_core":99.5,"rss_kb":1000}]})");
        } else if (tool == "get_service_status") {
            r.data = Json::object().set("service_id", *arguments.find("service_id"))
                         .set("active_state", Json::string("failed")).set("sub_state", Json::string("failed"))
                         .set("result", Json::string(serviceResult));
        } else if (tool == "get_service_dependencies") {
            r.data = Json::object().set("service_id", *arguments.find("service_id"));
            r.data.set("dependencies", parse(dependencies));
        } else {
            r.data = parse(R"({"cpu":{"busy_pct":12.0},"memory":{"available_kb":3000000}})");
        }
        return r;
    }
};

const char* kCpuEvent = R"({"type":"cpu_runaway","source":"system_monitor","severity":"warning",
                            "resource_id":"system","correlation_id":"corr-1","event_id":"ev-1"})";
const char* kProposeCpu = R"({"type":"action_proposal","tool":"get_process_stats","arguments":{"sort_by":"cpu","limit":5}})";
const char* kDiagnose = R"({"type":"diagnosis","hypotheses":[{"cause":"burn hogs CPU","confidence":"high",
                            "evidence_ids":["task-1-ev1"],"missing_evidence":[]}]})";

// Most tests exercise the model's own tool choice, so rule-first evidence is off by default here.
scheduler::TaskConfig modelFirst() {
    scheduler::TaskConfig c;
    c.rule_first_evidence = false;
    return c;
}

Json runWith(ScriptedChannel* ch, FakeTools& tools, const char* event, std::vector<Json>* trace = nullptr,
             scheduler::TaskConfig cfg = modelFirst()) {
    scheduler::TaskRunner runner(cfg, ch, tools, [trace](const Json& r) {
        if (trace) trace->push_back(r);
    });
    return runner.run(parse(event), "task-1");
}

std::string field(const Json& j, const char* k) {
    const std::string* s = j.findString(k);
    return s ? *s : "";
}

}  // namespace

static void happyPath() {
    ScriptedChannel ch;
    ch.script = {kProposeCpu, kDiagnose};
    FakeTools tools;
    std::vector<Json> trace;
    Json rep = runWith(&ch, tools, kCpuEvent, &trace);
    CHECK_EQ(field(rep, "outcome"), std::string("diagnosed"));
    CHECK_EQ(field(rep, "diagnosis_source"), std::string("model"));
    CHECK_EQ(tools.calls.size(), 1u);
    CHECK_EQ(rep.find("hypotheses")->items()[0].find("evidence_ids")->items()[0].asString(), std::string("task-1-ev1"));
    // Request shape: phase progression, budget and observations handed back.
    CHECK_EQ(ch.requests.size(), 2u);
    CHECK_EQ(field(*ch.requests[0].find("context"), "phase"), std::string("evidence"));
    CHECK_EQ(field(*ch.requests[1].find("context"), "phase"), std::string("evidence_or_diagnosis"));
    CHECK_EQ(ch.requests[1].find("context")->find("observations")->items().size(), 1u);
    CHECK_EQ(ch.requests[1].find("budget")->find("remaining_tool_calls")->asInt(), 5);
    // Trace: started ... finished, with request/reply/tool records.
    CHECK_EQ(field(trace.front(), "kind"), std::string("task_started"));
    CHECK_EQ(field(trace.back(), "kind"), std::string("task_finished"));
    int tools_seen = 0;
    for (const auto& t : trace) tools_seen += field(t, "kind") == "tool";
    CHECK_EQ(tools_seen, 1);
}

static void ruleOnly() {
    FakeTools tools;
    Json rep = runWith(nullptr, tools, kCpuEvent);
    CHECK_EQ(field(rep, "outcome"), std::string("rule_diagnosis"));
    CHECK_EQ(tools.calls.size(), 1u);
    CHECK(field(rep.find("hypotheses")->items()[0], "cause").find("'burn' (pid 42)") != std::string::npos);
}

static void policyBlocksModel() {
    ScriptedChannel ch;
    ch.script = {R"({"type":"action_proposal","tool":"restart_service","arguments":{"service_id":"sshd.service"}})",
                 kDiagnose};
    FakeTools tools;
    Json rep = runWith(&ch, tools, kCpuEvent);
    // The forbidden call never ran; the rule evidence tool ran instead; the model may still diagnose.
    CHECK_EQ(tools.calls.size(), 1u);
    CHECK(tools.calls[0].rfind("get_process_stats", 0) == 0);
    CHECK_EQ(rep.find("counters")->find("rejections")->asInt(), 1);
    CHECK_EQ(field(rep, "outcome"), std::string("diagnosed"));
    // The rejection is fed back to the model on the next step.
    CHECK(ch.requests[1].find("context")->find("last_rejection") != nullptr);
}

static void serviceBinding() {
    ScriptedChannel ch;
    ch.script = {R"({"type":"action_proposal","tool":"get_service_status","arguments":{"service_id":"nvfancontrol.service"}})",
                 kDiagnose};
    FakeTools tools;
    Json rep = runWith(&ch, tools,
                       R"({"type":"service_failed","source":"event_monitor","severity":"critical",
                          "resource_id":"edgeagent-demo-worker.service"})");
    CHECK_EQ(tools.calls.size(), 1u);
    CHECK_EQ(tools.calls[0], std::string("get_service_status{\"service_id\":\"edgeagent-demo-worker.service\"}"));
    CHECK_EQ(field(rep.find("policy_notes")->items()[0], "rule"), std::string("bind_service_to_event"));
}

static void unsupportedDiagnosisFallsBack() {
    ScriptedChannel ch;
    const char* bogus = R"({"type":"diagnosis","hypotheses":[{"cause":"made up","confidence":"high",
                          "evidence_ids":["ev-404"],"missing_evidence":[]}]})";
    ch.script = {kProposeCpu, bogus, bogus, bogus};
    FakeTools tools;
    Json rep = runWith(&ch, tools, kCpuEvent);
    CHECK_EQ(field(rep, "outcome"), std::string("rule_diagnosis"));
    CHECK_EQ(field(rep, "fallback_reason"), std::string("too_many_rejections"));
}

static void timeoutAndBudget() {
    ScriptedChannel ch;
    ch.script = {"TIMEOUT"};
    FakeTools tools;
    Json rep = runWith(&ch, tools, kCpuEvent);
    CHECK_EQ(field(rep, "fallback_reason"), std::string("worker_timeout"));
    CHECK_EQ(tools.calls.size(), 1u);  // rule evidence still gathered

    // Budget: after max_tool_calls the worker is asked for a diagnosis only.
    ScriptedChannel ch2;
    ch2.script = {kProposeCpu,
                  R"({"type":"action_proposal","tool":"get_system_snapshot","arguments":{"sample_ms":100}})",
                  R"({"type":"action_proposal","tool":"get_system_snapshot","arguments":{"sample_ms":200}})",
                  kDiagnose};
    FakeTools tools2;
    scheduler::TaskConfig cfg = modelFirst();
    cfg.max_tool_calls = 2;
    Json rep2 = runWith(&ch2, tools2, kCpuEvent, nullptr, cfg);
    CHECK_EQ(tools2.calls.size(), 2u);
    CHECK_EQ(field(*ch2.requests[2].find("context"), "phase"), std::string("diagnosis"));
    CHECK_EQ(rep2.find("counters")->find("rejections")->asInt(), 1);  // tool asked for in diagnosis phase
    CHECK_EQ(field(rep2, "outcome"), std::string("diagnosed"));
}

static void ruleDoesNotBlameQuietSystem() {
    std::vector<scheduler::Observation> obs(1);
    obs[0].evidence_id = "task-1-ev1";
    obs[0].tool = "get_process_stats";
    obs[0].result.status = "ok";
    obs[0].result.data = parse(R"({"sort_by":"cpu","processes":[{"pid":7,"comm":"kworker","cpu_pct_core":1.0,"rss_kb":0}]})");
    Json h = scheduler::ruleDiagnosis(parse(kCpuEvent), obs);
    const std::string cause = field(h.items()[0], "cause");
    CHECK(cause.find("no process is using significant CPU") == 0);
    CHECK_EQ(field(h.items()[0], "confidence"), std::string("low"));
}

static void ruleFirstEvidence() {
    // Known P0 event: the rule's evidence runs before the model; the model starts at
    // evidence_or_diagnosis and only has to diagnose.
    ScriptedChannel ch;
    ch.script = {kDiagnose};
    FakeTools tools;
    scheduler::TaskConfig cfg;  // default: rule-first on
    cfg.rule_authoritative = false;  // ask the model although the rule explains the event
    Json rep = runWith(&ch, tools, kCpuEvent, nullptr, cfg);
    CHECK_EQ(tools.calls.size(), 1u);
    CHECK_EQ(field(*ch.requests[0].find("context"), "phase"), std::string("evidence_or_diagnosis"));
    CHECK_EQ(field(rep.find("observations")->items()[0], "origin"), std::string("rule"));
    CHECK_EQ(field(rep, "outcome"), std::string("diagnosed"));

    // Memory events gather the RSS ranking plus a snapshot.
    ScriptedChannel ch2;
    ch2.script = {"TIMEOUT"};
    FakeTools tools2;
    runWith(&ch2, tools2, R"({"type":"memory_pressure","source":"system_monitor","resource_id":"system"})", nullptr, cfg);
    CHECK_EQ(tools2.calls.size(), 2u);
    CHECK(tools2.calls[0].find("\"sort_by\":\"rss\"") != std::string::npos);
    CHECK(tools2.calls[1].rfind("get_system_snapshot", 0) == 0);

    // Unknown event types still let the model choose.
    ScriptedChannel ch3;
    ch3.script = {kProposeCpu, kDiagnose};
    FakeTools tools3;
    runWith(&ch3, tools3, R"({"type":"heartbeat","source":"benchmark","resource_id":"system"})", nullptr, cfg);
    CHECK_EQ(field(*ch3.requests[0].find("context"), "phase"), std::string("evidence"));
}

static void ruleAuthoritative() {
    const char* svc = R"({"type":"service_failed","source":"event_monitor","severity":"critical",
                          "resource_id":"edgeagent-demo-worker.service"})";
    // A complete rule diagnosis is final: no reasoning request at all.
    {
        ScriptedChannel ch;
        ch.script = {kDiagnose};
        FakeTools tools;
        std::vector<Json> trace;
        Json rep = runWith(&ch, tools, kCpuEvent, &trace, scheduler::TaskConfig{});
        CHECK(ch.requests.empty());
        CHECK_EQ(field(rep, "outcome"), std::string("rule_diagnosis"));
        CHECK_EQ(field(rep, "diagnosis_source"), std::string("rule"));
        CHECK(rep.find("fallback_reason") == nullptr);
        CHECK_EQ(field(rep.find("policy_notes")->items()[1], "rule"), std::string("rule_authoritative"));
    }
    // F08: a failed declared dependency completes the service rule and is named in the cause.
    {
        ScriptedChannel ch;
        FakeTools tools;
        tools.dependencies = R"([{"unit":"edgeagent-demo-backend.service","relation":"wants",
                                  "active_state":"failed","sub_state":"failed","result":"signal","exec_main_status":9}])";
        Json rep = runWith(&ch, tools, svc, nullptr, scheduler::TaskConfig{});
        CHECK(ch.requests.empty());
        CHECK_EQ(tools.calls.size(), 2u);  // status, dependencies
        const Json& h = rep.find("hypotheses")->items()[0];
        CHECK(field(h, "cause").find("its dependency edgeagent-demo-backend.service (wants) is failed/failed "
                                     "(result signal, exit status 9)") != std::string::npos);
        CHECK_EQ(h.find("evidence_ids")->items().size(), 2u);
        CHECK_EQ(field(*h.find("grounding"), "status"), std::string("consistent"));
    }
    // A unit the service is only ordered after (relation "after") is not a declared dependency:
    // the F08 rule does not name it, even when it is stopped with a failed result.
    {
        ScriptedChannel ch;
        ch.script = {"TIMEOUT"};
        FakeTools tools;
        tools.dependencies = R"([{"unit":"nvargus-daemon.service","relation":"after",
                                  "active_state":"inactive","sub_state":"dead","result":"exit-code","exec_main_status":1}])";
        Json rep = runWith(&ch, tools, svc, nullptr, scheduler::TaskConfig{});
        const Json* hs = rep.find("hypotheses");
        for (const Json& h : hs && hs->isArray() ? hs->items() : std::vector<Json>{})
            CHECK(field(h, "cause").find("its dependency") == std::string::npos);
    }
    // A signal is self-explaining: final.
    {
        ScriptedChannel ch;
        FakeTools tools;
        tools.serviceResult = "signal";
        runWith(&ch, tools, svc, nullptr, scheduler::TaskConfig{});
        CHECK(ch.requests.empty());
    }
    // A bare exit-code failure is not: the model is asked to investigate, with the rule's
    // evidence in hand, and the note says why.
    {
        ScriptedChannel ch;
        ch.script = {"TIMEOUT"};
        FakeTools tools;
        Json rep = runWith(&ch, tools, svc, nullptr, scheduler::TaskConfig{});
        CHECK_EQ(ch.requests.size(), 1u);
        CHECK_EQ(field(*ch.requests[0].find("context"), "phase"), std::string("evidence_or_diagnosis"));
        bool incomplete = false;
        for (const Json& n : rep.find("policy_notes")->items()) incomplete = incomplete || field(n, "rule") == "rule_incomplete";
        CHECK(incomplete);
        CHECK_EQ(field(rep, "fallback_reason"), std::string("worker_timeout"));
    }
}

static void unverifiableRejected() {
    // A confident claim that no check can confirm is rejected; a low-confidence one is accepted.
    const char* unknownEvent = R"({"type":"app_degraded","source":"health_monitor","resource_id":"system"})";
    const char* propose = R"({"type":"action_proposal","tool":"get_system_snapshot","arguments":{"sample_ms":200}})";
    const char* confident = R"({"type":"diagnosis","hypotheses":[{"cause":"a firmware bug","confidence":"high",
                              "evidence_ids":["task-1-ev1"],"missing_evidence":[]}]})";
    const char* modest = R"({"type":"diagnosis","hypotheses":[{"cause":"no clear cause in the snapshot","confidence":"low",
                           "evidence_ids":["task-1-ev1"],"missing_evidence":["logs"]}]})";
    ScriptedChannel ch;
    ch.script = {propose, confident, modest};
    FakeTools tools;
    Json rep = runWith(&ch, tools, unknownEvent, nullptr, scheduler::TaskConfig{});
    CHECK_EQ(field(rep, "outcome"), std::string("diagnosed"));
    CHECK_EQ(rep.find("counters")->find("rejections")->asInt(), 1);
    CHECK_EQ(field(*ch.requests[2].find("context")->find("last_rejection"), "reason"),
             std::string("unverifiable_diagnosis"));
}

static void investigationRequired() {
    // Rule incomplete (bare exit-code failure): restating the rule's evidence is rejected, the
    // next step is tools-only, and a diagnosis citing the model's own evidence is accepted.
    const char* svc = R"({"type":"service_failed","source":"event_monitor","severity":"critical",
                          "resource_id":"edgeagent-demo-worker.service"})";
    const char* restate = R"({"type":"diagnosis","hypotheses":[{"cause":"edgeagent-demo-worker.service failed with exit code 3",
                            "confidence":"high","evidence_ids":["task-1-ev1"],"missing_evidence":[]}]})";
    const char* logs = R"({"type":"action_proposal","tool":"get_service_logs",
                         "arguments":{"service_id":"edgeagent-demo-worker.service","lines":20}})";
    const char* own = R"({"type":"diagnosis","hypotheses":[{"cause":"edgeagent-demo-worker.service failed with exit code 3",
                        "confidence":"high","evidence_ids":["task-1-ev1","task-1-ev3"],"missing_evidence":[]}]})";
    ScriptedChannel ch;
    ch.script = {restate, logs, own};
    FakeTools tools;
    Json rep = runWith(&ch, tools, svc, nullptr, scheduler::TaskConfig{});
    CHECK_EQ(ch.requests.size(), 3u);
    CHECK(ch.requests[0].find("context")->findString("open_question") != nullptr);
    CHECK_EQ(field(*ch.requests[1].find("context"), "phase"), std::string("evidence"));
    CHECK_EQ(field(*ch.requests[1].find("context")->find("last_rejection"), "reason"),
             std::string("investigation_required"));
    CHECK_EQ(field(*ch.requests[2].find("context"), "phase"), std::string("evidence_or_diagnosis"));
    CHECK_EQ(field(rep, "outcome"), std::string("diagnosed"));
    CHECK_EQ(tools.calls.size(), 3u);  // status, dependencies (rule), logs (model)
}

class LeadTools : public FakeTools {
public:
    tools::ToolResult run(const std::string& tool, const Json& arguments, int64_t deadline) override {
        if (tool != "get_service_logs") return FakeTools::run(tool, arguments, deadline);
        calls.push_back(tool + arguments.dump());
        tools::ToolResult r;
        r.status = "ok";
        r.data = parse(R"({"service_id":"edgeagent-demo-worker.service","untrusted":true,
                          "lines":["upstream 'demo-backend' refused"],
                          "mentioned_units":["edgeagent-demo-backend.service"]})");
        return r;
    }
};

static void leadsMustBeClosed() {
    // The model's log evidence names another unit: it must be inspected before a diagnosis.
    const char* svc = R"({"type":"service_failed","source":"event_monitor","severity":"critical",
                          "resource_id":"edgeagent-demo-worker.service"})";
    const char* logs = R"({"type":"action_proposal","tool":"get_service_logs",
                         "arguments":{"service_id":"edgeagent-demo-worker.service","lines":20}})";
    const char* early = R"({"type":"diagnosis","hypotheses":[{"cause":"edgeagent-demo-worker.service exited with status 3",
                          "confidence":"high","evidence_ids":["task-1-ev1","task-1-ev3"],"missing_evidence":[]}]})";
    const char* backend = R"({"type":"action_proposal","tool":"get_service_status",
                            "arguments":{"service_id":"edgeagent-demo-backend.service"}})";
    const char* found = R"({"type":"diagnosis","hypotheses":[{"cause":"edgeagent-demo-worker.service failed because its upstream edgeagent-demo-backend.service failed",
                          "confidence":"high","evidence_ids":["task-1-ev1","task-1-ev4"],"missing_evidence":[]}]})";
    ScriptedChannel ch;
    ch.script = {logs, early, backend, found};
    LeadTools tools;
    Json rep = runWith(&ch, tools, svc, nullptr, scheduler::TaskConfig{});
    CHECK_EQ(field(*ch.requests[2].find("context")->find("last_rejection"), "reason"),
             std::string("investigation_required"));
    CHECK(field(*ch.requests[2].find("context")->find("last_rejection"), "detail").find("edgeagent-demo-backend.service") !=
          std::string::npos);
    CHECK_EQ(field(*ch.requests[2].find("context"), "phase"), std::string("evidence"));
    CHECK_EQ(field(rep, "outcome"), std::string("diagnosed"));
    CHECK_EQ(field(*rep.find("hypotheses")->items()[0].find("grounding"), "status"), std::string("consistent"));
}

static void fixedWorkflow() {
    // E2 ablation: agentd gathers the whole evidence set (incl. the logs' leads), the model
    // is asked once, in the diagnosis phase.
    const char* degraded = R"({"type":"app_degraded","source":"health_monitor","severity":"warning",
                               "resource_id":"edgeagent-demo-worker.service"})";
    ScriptedChannel ch;
    ch.script = {R"({"type":"diagnosis","hypotheses":[{"cause":"no clear cause","confidence":"low",
                     "evidence_ids":["task-1-ev1"],"missing_evidence":[]}]})"};
    LeadTools tools;
    scheduler::TaskConfig cfg;
    cfg.fixed_workflow = true;
    runWith(&ch, tools, degraded, nullptr, cfg);
    CHECK_EQ(tools.calls.size(), 7u);  // snapshot, cpu, rss, status, deps, logs, status of the lead
    CHECK_EQ(tools.calls.back(), std::string("get_service_status{\"service_id\":\"edgeagent-demo-backend.service\"}"));
    CHECK_EQ(ch.requests.size(), 1u);
    CHECK_EQ(field(*ch.requests[0].find("context"), "phase"), std::string("diagnosis"));
}

static void genericFallbackOrder() {
    // No rule for the event: a dominant CPU process beats newer, healthier evidence; a healthy
    // service alone is never the cause.
    const Json degraded = parse(R"({"type":"app_degraded","resource_id":"edgeagent-demo-worker.service"})");
    std::vector<scheduler::Observation> obs(2);
    obs[0].evidence_id = "e1";
    obs[0].tool = "get_process_stats";
    obs[0].result.status = "ok";
    obs[0].result.data = parse(R"({"sort_by":"cpu","processes":[{"pid":9,"comm":"demo-hog","cpu_pct_core":199.0,"rss_kb":1}]})");
    obs[1].evidence_id = "e2";
    obs[1].tool = "get_service_status";
    obs[1].result.status = "ok";
    obs[1].result.data = parse(R"({"service_id":"edgeagent-demo-backend.service","active_state":"active","sub_state":"running"})");
    scheduler::RuleAssessment ra = scheduler::ruleAssess(degraded, obs);
    CHECK(!ra.complete);
    CHECK(field(ra.hypotheses.items()[0], "cause").find("'demo-hog' (pid 9)") != std::string::npos);
    obs.erase(obs.begin());
    const std::string healthy = field(scheduler::ruleDiagnosis(degraded, obs).items()[0], "cause");
    CHECK(healthy.find("no cause identified") == 0);
}

static void ruleCulprits() {
    // Every rule hypothesis carries a structured culprit.
    std::vector<scheduler::Observation> obs(1);
    obs[0].evidence_id = "e1";
    obs[0].tool = "get_process_stats";
    obs[0].result.status = "ok";
    obs[0].result.data = parse(R"({"sort_by":"cpu","processes":[{"pid":42,"comm":"burn","cpu_pct_core":99.0,"rss_kb":1}]})");
    Json h = scheduler::ruleDiagnosis(parse(kCpuEvent), obs).items()[0];
    CHECK_EQ(field(*h.find("culprit"), "kind"), std::string("process"));
    CHECK_EQ(field(*h.find("culprit"), "id"), std::string("burn"));
    obs[0].result.data = parse(R"({"sort_by":"cpu","processes":[{"pid":42,"comm":"burn","cpu_pct_core":2.0,"rss_kb":1}]})");
    CHECK_EQ(field(*scheduler::ruleDiagnosis(parse(kCpuEvent), obs).items()[0].find("culprit"), "kind"), std::string("none"));
    // No rule for the event: a dominant memory holder in an RSS ranking (M3 follow-up).
    const Json degraded = parse(R"({"type":"app_degraded","resource_id":"edgeagent-demo-worker.service"})");
    obs[0].result.data = parse(R"({"sort_by":"rss","processes":[
        {"pid":30,"comm":"llama-server","cpu_pct_core":0,"rss_kb":520000},
        {"pid":31,"comm":"demo-hog","cpu_pct_core":0,"rss_kb":460000},
        {"pid":32,"comm":"sshd","cpu_pct_core":0,"rss_kb":9000}]})");
    h = scheduler::ruleDiagnosis(degraded, obs).items()[0];
    CHECK_EQ(field(*h.find("culprit"), "id"), std::string("demo-hog"));
    CHECK(field(h, "cause").find("'demo-hog' (pid 31) holds 449.2 MiB") != std::string::npos);
    // ... but not a modest one.
    obs[0].result.data = parse(R"({"sort_by":"rss","processes":[{"pid":31,"comm":"demo-hog","cpu_pct_core":0,"rss_kb":100000}]})");
    CHECK_EQ(field(*scheduler::ruleDiagnosis(degraded, obs).items()[0].find("culprit"), "kind"), std::string("none"));
    // The rule plan for an event without a rule includes the RSS ranking.
    const auto plan = policy::ruleEvidencePlan(degraded);
    CHECK_EQ(plan.size(), 2u);
    CHECK_EQ(*plan[1].second.findString("sort_by"), std::string("rss"));
}

// E2 v4: the diagnosis phase carries the culprit candidates; a culprit grounding rejected is not
// offered again (held-out v3: the same rejected answer was resent three times).
static void culpritCandidatesOffered() {
    auto keys = [](const Json& req) {
        const Json* c = req.find("context")->find("culprit_candidates");
        std::string s;
        for (const Json& x : c ? c->items() : std::vector<Json>{}) s += field(x, "kind") + ":" + field(x, "id") + ";";
        return s;
    };
    const char* none = R"({"type":"diagnosis","hypotheses":[{"cause":"nothing is busy","confidence":"low",
                         "culprit":{"kind":"none","id":""},"evidence_ids":["task-1-ev1"],"missing_evidence":[]}]})";
    const char* burn = R"({"type":"diagnosis","hypotheses":[{"cause":"burn uses the CPU","confidence":"high",
                         "culprit":{"kind":"process","id":"burn"},"evidence_ids":["task-1-ev1"],"missing_evidence":[]}]})";
    scheduler::TaskConfig fixed;
    fixed.fixed_workflow = true;
    fixed.rule_authoritative = false;  // so the model is asked about a CPU event the rule explains
    {
        ScriptedChannel ch;
        ch.script = {none, burn};
        FakeTools tools;
        Json rep = runWith(&ch, tools, kCpuEvent, nullptr, fixed);
        CHECK_EQ(ch.requests.size(), 2u);
        CHECK_EQ(keys(ch.requests[0]), std::string("process:burn;none:;"));
        CHECK_EQ(keys(ch.requests[1]), std::string("process:burn;"));  // "none" was rejected
        CHECK_EQ(field(rep, "outcome"), std::string("diagnosed"));
    }
    {
        // Still investigating (evidence_or_diagnosis): no candidates, the culprit id is free.
        ScriptedChannel ch;
        ch.script = {kProposeCpu, burn};
        FakeTools tools;
        runWith(&ch, tools, kCpuEvent);
        CHECK_EQ(field(*ch.requests[1].find("context"), "phase"), std::string("evidence_or_diagnosis"));
        CHECK_EQ(keys(ch.requests[1]), std::string(""));
    }
    {
        ScriptedChannel ch;
        ch.script = {burn};
        FakeTools tools;
        scheduler::TaskConfig cfg = fixed;
        cfg.culprit_candidates = false;  // the M3 A' interface
        runWith(&ch, tools, kCpuEvent, nullptr, cfg);
        CHECK_EQ(keys(ch.requests[0]), std::string(""));
    }
}

static void culpritPickedByOrder() {
    // E2 v5: agentd picks from the candidates by the fixed order; no worker is needed or asked.
    scheduler::TaskConfig cfg;
    cfg.fixed_workflow = true;
    cfg.rule_authoritative = false;
    cfg.culprit_pick_order = true;
    {
        FakeTools tools;
        std::vector<Json> trace;
        Json rep = runWith(nullptr, tools, kCpuEvent, &trace, cfg);
        CHECK_EQ(field(rep, "outcome"), std::string("diagnosed"));
        CHECK_EQ(field(rep, "diagnosis_source"), std::string("candidate_order"));
        const Json& h = rep.find("hypotheses")->items()[0];
        CHECK_EQ(field(*h.find("culprit"), "id"), std::string("burn"));
        CHECK_EQ(field(*h.find("grounding"), "status"), std::string("consistent"));
        CHECK(h.find("model_rationale") == nullptr);
        CHECK_EQ(rep.find("counters")->find("worker_exchanges")->asInt(), int64_t{0});
        bool answered = false;
        for (const Json& t : trace) answered = answered || field(t, "answered_by") == "candidate_order";
        CHECK(answered);
    }
    {
        // A slow app whose dependency failed: the dependency, not the app, not the busy process.
        // A worker is present and still not asked.
        const char* degraded = R"({"type":"app_degraded","source":"health_monitor","severity":"warning",
                                   "resource_id":"edgeagent-demo-worker.service"})";
        ScriptedChannel ch;
        FakeTools tools;
        tools.dependencies = R"([{"unit":"edgeagent-demo-backend.service","active_state":"failed","sub_state":"failed"}])";
        // A long state text: the rendered two-unit sentence is over kMaxCauseBytes (dev run 1
        // rejected such a pick as malformed); the checked cause is the candidate's short reason.
        tools.serviceResult = "exit-code, with a detail long enough to push the rendered sentence past the limit";
        Json rep = runWith(&ch, tools, degraded, nullptr, cfg);
        CHECK_EQ(ch.requests.size(), 0u);
        CHECK_EQ(field(rep, "outcome"), std::string("diagnosed"));
        CHECK_EQ(field(rep, "diagnosis_source"), std::string("candidate_order"));
        CHECK(field(rep.find("hypotheses")->items()[0], "cause").rfind("root cause: service edgeagent-demo-backend", 0) == 0);
        CHECK_EQ(field(rep, "diagnosis_source"), std::string("candidate_order"));
        const Json& h = rep.find("hypotheses")->items()[0];
        CHECK_EQ(field(*h.find("culprit"), "id"), std::string("edgeagent-demo-backend.service"));
        CHECK_EQ(field(*h.find("grounding"), "status"), std::string("consistent"));
    }
}

static void malformedCulpritRejected() {
    ScriptedChannel ch;
    const char* bad = R"({"type":"diagnosis","hypotheses":[{"cause":"burn hogs CPU","confidence":"high",
                        "culprit":{"kind":"gremlin","id":"x"},"evidence_ids":["task-1-ev1"],"missing_evidence":[]}]})";
    ch.script = {kProposeCpu, bad, kDiagnose};
    FakeTools tools;
    Json rep = runWith(&ch, tools, kCpuEvent);
    CHECK_EQ(field(*ch.requests[2].find("context")->find("last_rejection"), "reason"), std::string("unsupported_diagnosis"));
    CHECK_EQ(field(rep, "outcome"), std::string("diagnosed"));
}

static void citationCompleted() {
    // The model names the right culprit but cites only the logs: agentd adds the evidence that
    // holds the culprit's state, notes it, and grounding verifies the claim against it.
    const char* svc = R"({"type":"service_failed","source":"event_monitor","severity":"critical",
                          "resource_id":"edgeagent-demo-worker.service"})";
    const char* logs = R"({"type":"action_proposal","tool":"get_service_logs",
                         "arguments":{"service_id":"edgeagent-demo-worker.service","lines":20}})";
    const char* backend = R"({"type":"action_proposal","tool":"get_service_status",
                            "arguments":{"service_id":"edgeagent-demo-backend.service"}})";
    const char* diag = R"({"type":"diagnosis","hypotheses":[{"cause":"edgeagent-demo-backend.service failed",
                         "culprit":{"kind":"service","id":"edgeagent-demo-backend.service"},
                         "confidence":"high","evidence_ids":["task-1-ev3"],"missing_evidence":[]}]})";
    ScriptedChannel ch;
    ch.script = {logs, backend, diag};
    LeadTools tools;
    Json rep = runWith(&ch, tools, svc, nullptr, scheduler::TaskConfig{});
    CHECK_EQ(field(rep, "outcome"), std::string("diagnosed"));
    const Json& h = rep.find("hypotheses")->items()[0];
    CHECK_EQ(h.find("evidence_ids")->items().size(), 2u);
    CHECK_EQ(h.find("evidence_ids")->items()[1].asString(), std::string("task-1-ev4"));
    CHECK_EQ(field(*h.find("grounding"), "status"), std::string("consistent"));
    bool noted = false;
    for (const Json& n : rep.find("policy_notes")->items()) noted = noted || field(n, "rule") == "citation_completed";
    CHECK(noted);
    // M3 A': the report sentence is agentd's, from the verified culprit; the model's is kept.
    CHECK_EQ(field(h, "cause"), std::string("root cause: service edgeagent-demo-backend.service is failed/failed "
                                            "(result exit-code); affected: service edgeagent-demo-worker.service "
                                            "is failed/failed (result exit-code)"));
    CHECK_EQ(field(h, "model_rationale"), std::string("edgeagent-demo-backend.service failed"));
}

class QuietTools : public FakeTools {
public:
    tools::ToolResult run(const std::string& tool, const Json& arguments, int64_t deadline) override {
        if (tool != "get_process_stats") return FakeTools::run(tool, arguments, deadline);
        calls.push_back(tool + arguments.dump());
        tools::ToolResult r;
        r.status = "ok";
        r.data = parse(R"({"sort_by":"cpu","processes":[{"pid":7,"comm":"idle-ish","cpu_pct_core":1.0,"rss_kb":900}]})");
        return r;
    }
};

static void causeRendered() {
    // A process culprit: the sentence states the value that makes it the culprit, whatever the
    // model wrote (here a sentence that has the direction backwards).
    const char* diag = R"({"type":"diagnosis","hypotheses":[{"cause":"system is slow so burn runs",
                         "culprit":{"kind":"process","id":"burn"},"confidence":"high",
                         "evidence_ids":["task-1-ev1"],"missing_evidence":[]}]})";
    ScriptedChannel ch;
    ch.script = {kProposeCpu, diag};
    FakeTools tools;
    Json rep = runWith(&ch, tools, kCpuEvent);
    CHECK_EQ(field(rep, "diagnosis_source"), std::string("model"));
    const Json& h = rep.find("hypotheses")->items()[0];
    CHECK_EQ(field(h, "cause"), std::string("root cause: process 'burn' (pid 42) uses 99.5% of one CPU, the highest on the system"));
    CHECK_EQ(field(h, "model_rationale"), std::string("system is slow so burn runs"));
    bool noted = false;
    for (const Json& n : rep.find("policy_notes")->items()) noted = noted || field(n, "rule") == "cause_rendered";
    CHECK(noted);
    // No culprit, on a quiet system: a fixed abstention sentence.
    const char* none = R"({"type":"diagnosis","hypotheses":[{"cause":"nothing stands out",
                         "culprit":{"kind":"none","id":""},"confidence":"low",
                         "evidence_ids":["task-1-ev1"],"missing_evidence":[]}]})";
    ScriptedChannel ch2;
    ch2.script = {kProposeCpu, none};
    QuietTools tools2;
    Json rep2 = runWith(&ch2, tools2, kCpuEvent);
    CHECK_EQ(field(rep2, "diagnosis_source"), std::string("model"));
    CHECK_EQ(field(rep2.find("hypotheses")->items()[0], "cause"), std::string("no single cause identified in the evidence"));
    // A hypothesis without a culprit (older workers) keeps its own text.
    ScriptedChannel ch3;
    ch3.script = {kProposeCpu, kDiagnose};
    FakeTools tools3;
    Json rep3 = runWith(&ch3, tools3, kCpuEvent);
    CHECK_EQ(field(rep3.find("hypotheses")->items()[0], "cause"), std::string("burn hogs CPU"));
    CHECK(rep3.find("hypotheses")->items()[0].find("model_rationale") == nullptr);
}

static void memoryRuleExcludesAgent() {
    std::vector<scheduler::Observation> obs(1);
    obs[0].evidence_id = "task-1-ev1";
    obs[0].tool = "get_process_stats";
    obs[0].result.status = "ok";
    obs[0].result.data = parse(R"({"sort_by":"rss","processes":[
        {"pid":3096,"comm":"llama-server","cpu_pct_core":0.0,"rss_kb":558000},
        {"pid":3300,"comm":"demo-worker","cpu_pct_core":0.0,"rss_kb":512000},
        {"pid":1,"comm":"systemd","cpu_pct_core":0.0,"rss_kb":11000}]})");
    Json h = scheduler::ruleDiagnosis(parse(R"({"type":"memory_pressure"})"), obs);
    const std::string cause = field(h.items()[0], "cause");
    CHECK(cause.find("process 'demo-worker' (pid 3300) holds the most resident memory outside the agent") == 0);
    CHECK(cause.find("the agent's own 'llama-server' (pid 3096) holds") != std::string::npos);
    // Only small processes (e.g. right after the agent's model was unloaded): no culprit.
    obs[0].result.data = parse(R"({"sort_by":"rss","processes":[
        {"pid":40,"comm":"python3","cpu_pct_core":0.0,"rss_kb":12000},
        {"pid":1,"comm":"systemd","cpu_pct_core":0.0,"rss_kb":11000}]})");
    Json q = scheduler::ruleDiagnosis(parse(R"({"type":"memory_pressure"})"), obs);
    CHECK_EQ(field(*q.items()[0].find("culprit"), "kind"), std::string("none"));
    CHECK(field(q.items()[0], "cause").find("no single process holds significant memory") == 0);
    CHECK(field(q.items()[0], "cause").find("python3") == std::string::npos);
}

// §12.1 H (2026-12-21): with usual sizes in the evidence, the rules weigh memory above them.
static void memoryRulesUseUsualSizes() {
    std::vector<scheduler::Observation> obs(1);
    obs[0].evidence_id = "task-1-ev1";
    obs[0].tool = "get_process_stats";
    obs[0].result.status = "ok";
    // A main workload at its usual size, and a process that grew by 300 MiB.
    obs[0].result.data = parse(R"({"sort_by":"rss","usual_rss":{"learned_at":"x","names":3},"processes":[
        {"pid":40,"comm":"visionrt","cpu_pct_core":0.0,"rss_kb":2700000,"usual_rss_kb":2662400},
        {"pid":41,"comm":"leaker","cpu_pct_core":0.0,"rss_kb":409600,"usual_rss_kb":102400},
        {"pid":1,"comm":"systemd","cpu_pct_core":0.0,"rss_kb":11000,"usual_rss_kb":11000}]})");
    Json h = scheduler::ruleDiagnosis(parse(R"({"type":"memory_pressure"})"), obs);
    CHECK_EQ(field(*h.items()[0].find("culprit"), "id"), std::string("leaker"));
    CHECK(field(h.items()[0], "cause").find("holds the most memory above its usual size outside the agent, 400.0 MiB, "
                                            "300.0 MiB above its usual 100.0 MiB") != std::string::npos);
    // No event rule: the same evidence names the grower, not the largest.
    const Json degraded = parse(R"({"type":"app_degraded","resource_id":"edgeagent-demo-worker.service"})");
    h = scheduler::ruleDiagnosis(degraded, obs).items()[0];
    CHECK_EQ(field(*h.find("culprit"), "id"), std::string("leaker"));
    // Everyone at their usual size: no culprit, and no name in the sentence.
    obs[0].result.data = parse(R"({"sort_by":"rss","processes":[
        {"pid":40,"comm":"visionrt","cpu_pct_core":0.0,"rss_kb":2700000,"usual_rss_kb":2662400},
        {"pid":21,"comm":"nvargus-daemon","cpu_pct_core":0.0,"rss_kb":217088,"usual_rss_kb":170000}]})");
    Json q = scheduler::ruleDiagnosis(parse(R"({"type":"memory_pressure"})"), obs);
    CHECK_EQ(field(*q.items()[0].find("culprit"), "kind"), std::string("none"));
    CHECK(field(q.items()[0], "cause").find("no single process holds much more memory than usual") == 0);
    CHECK(field(q.items()[0], "cause").find("visionrt") == std::string::npos);
    CHECK_EQ(field(*scheduler::ruleDiagnosis(degraded, obs).items()[0].find("culprit"), "kind"), std::string("none"));
}

static void ruleReadsSnapshotTop() {
    std::vector<scheduler::Observation> obs(1);
    obs[0].evidence_id = "task-1-ev1";
    obs[0].tool = "get_system_snapshot";
    obs[0].result.status = "ok";
    obs[0].result.data = parse(R"({"cpu":{"busy_pct":33.4},"processes":{"status":"ok","top":[
        {"pid":42,"comm":"demo-worker","cpu_pct_core":199.0,"rss_kb":1000}]}})");
    Json h = scheduler::ruleDiagnosis(parse(kCpuEvent), obs);
    CHECK(field(h.items()[0], "cause").find("'demo-worker' (pid 42) uses 199.0%") != std::string::npos);
}

static void cancellation() {
    // Cancelled before the task starts: no tools, no exchanges, an explicit outcome.
    {
        ipc::CancelToken token;
        token.cancel();
        ScriptedChannel ch;
        ch.script = {kDiagnose};
        FakeTools tools;
        scheduler::TaskRunner runner(scheduler::TaskConfig{}, &ch, tools, nullptr, &token);
        Json rep = runner.run(parse(kCpuEvent), "task-1");
        CHECK_EQ(field(rep, "outcome"), std::string("cancelled"));
        CHECK_EQ(field(rep, "fallback_reason"), std::string("cancelled"));
        CHECK_EQ(tools.calls.size(), 0u);
        CHECK(ch.requests.empty());
        CHECK_EQ(rep.find("hypotheses")->items().size(), 1u);  // "unknown: no usable evidence"
    }
    // Cancelled while waiting for the model: the rule-first evidence is kept and the
    // report carries a rule diagnosis of it; nothing runs after the cancel.
    {
        ipc::CancelToken token;
        ScriptedChannel ch;
        ch.token = &token;
        ch.script = {"CANCEL", kDiagnose};
        FakeTools tools;
        scheduler::TaskConfig cfg;
        cfg.rule_authoritative = false;  // reach the model wait
        scheduler::TaskRunner runner(cfg, &ch, tools, nullptr, &token);
        Json rep = runner.run(parse(kCpuEvent), "task-1");
        CHECK_EQ(field(rep, "outcome"), std::string("cancelled"));
        CHECK_EQ(field(rep, "diagnosis_source"), std::string("rule"));
        CHECK_EQ(tools.calls.size(), 1u);  // rule-first only; no fallback evidence after the cancel
        CHECK_EQ(ch.requests.size(), 1u);
        CHECK(field(rep.find("hypotheses")->items()[0], "cause").find("'burn' (pid 42)") != std::string::npos);
    }
}

int main() {
    cancellation();
    ruleFirstEvidence();
    ruleAuthoritative();
    unverifiableRejected();
    investigationRequired();
    leadsMustBeClosed();
    fixedWorkflow();
    genericFallbackOrder();
    ruleCulprits();
    malformedCulpritRejected();
    citationCompleted();
    causeRendered();
    memoryRuleExcludesAgent();
    memoryRulesUseUsualSizes();
    ruleReadsSnapshotTop();
    ruleDoesNotBlameQuietSystem();
    happyPath();
    culpritCandidatesOffered();
    culpritPickedByOrder();
    ruleOnly();
    policyBlocksModel();
    serviceBinding();
    unsupportedDiagnosisFallsBack();
    timeoutAndBudget();
    return edgeagent::test::finish();
}
