// TaskRunner state machine with scripted worker replies and fake tools: every
// path must end in a report, and the model can never bypass policy.

#include <deque>
#include <string>
#include <vector>

#include "check.hpp"
#include "edgeagent/json.hpp"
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
    tools::ToolResult run(const std::string& tool, const Json& arguments, int64_t) override {
        calls.push_back(tool + arguments.dump());
        tools::ToolResult r;
        r.status = "ok";
        if (tool == "get_process_stats") {
            r.data = parse(R"({"sort_by":"cpu","processes":[{"pid":42,"comm":"burn","cpu_pct_core":99.5,"rss_kb":1000}]})");
        } else if (tool == "get_service_status") {
            r.data = Json::object().set("service_id", *arguments.find("service_id"))
                         .set("active_state", Json::string("failed")).set("sub_state", Json::string("failed"))
                         .set("result", Json::string("exit-code"));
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
    CHECK_EQ(ch.requests[1].find("budget")->find("remaining_tool_calls")->asInt(), 3);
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
        scheduler::TaskRunner runner(scheduler::TaskConfig{}, &ch, tools, nullptr, &token);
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
    memoryRuleExcludesAgent();
    ruleReadsSnapshotTop();
    ruleDoesNotBlameQuietSystem();
    happyPath();
    ruleOnly();
    policyBlocksModel();
    serviceBinding();
    unsupportedDiagnosisFallsBack();
    timeoutAndBudget();
    return edgeagent::test::finish();
}
