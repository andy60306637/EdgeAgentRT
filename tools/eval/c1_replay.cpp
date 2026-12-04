// edgeagent-c1-replay: the C1 model-3b arm (docs/experiments/2026-12-03-c1-anomaly-reports.md).
//
// Replays recorded C1 tasks through agentd's own assessment step (scheduler::assessInvestigation:
// same context, candidates, grounding check, one retry, rule fallback) with a given worker, so a
// second model assesses exactly the evidence the product model saw.
//
//   edgeagent-c1-replay --in RECORDS.jsonl --out OUT.jsonl --apps-dir /etc/edgeagentrt/apps.d
//                       --worker "python3 -m ai_worker serve --fd 3 --llm-url URL"
//                       [--task-deadline-ms 120000] [--step-timeout-ms 60000]
//
// --apps-dir is agentd's: the apps' interface and storage paths mark log areas (markAppAreas),
// which the rule assessment and the grounding check depend on.
//
// One input line per task (written by tools/eval/c1_replay.py prepare):
//   {"task_id", "event": the event as agentd traced it (task_started), "observations": the report's,
//    "pre_assessment_ms": time the live task had spent before its assessment step}
// One output line per task: the recomputed candidates and rule assessment (to check against the
// recording), the assessment, its source, the fallback reason, exchanges and the step's trace.
// A worker is started per task, as agentd does. The model server is the caller's business.

#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "edgeagent/investigate/appconf.hpp"
#include "edgeagent/investigate/assess.hpp"
#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/ipc/worker.hpp"
#include "edgeagent/json.hpp"
#include "edgeagent/runtime/agent.hpp"
#include "edgeagent/scheduler/investigation_runner.hpp"

using edgeagent::Json;
namespace ipc = edgeagent::ipc;
namespace sched = edgeagent::scheduler;
namespace inv = edgeagent::investigate;

namespace {

int usage(const char* argv0) {
    std::fprintf(stderr,
                 "Usage: %s --in RECORDS.jsonl --out OUT.jsonl --apps-dir DIR --worker \"CMD ARGS\" "
                 "[--task-deadline-ms N] [--step-timeout-ms N]\n",
                 argv0);
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    std::string inPath, outPath, worker, appsDir;
    int64_t taskDeadlineMs = 120000;  // InvestigationConfig defaults, as in agentd.service
    int64_t stepTimeoutMs = 60000;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (i + 1 >= argc) return usage(argv[0]);
        const std::string v = argv[++i];
        if (a == "--in") inPath = v;
        else if (a == "--out") outPath = v;
        else if (a == "--worker") worker = v;
        else if (a == "--apps-dir") appsDir = v;
        else if (a == "--task-deadline-ms") taskDeadlineMs = std::stoll(v);
        else if (a == "--step-timeout-ms") stepTimeoutMs = std::stoll(v);
        else return usage(argv[0]);
    }
    if (inPath.empty() || outPath.empty() || worker.empty() || appsDir.empty()) return usage(argv[0]);
    std::vector<std::string> errors;
    const auto apps = inv::loadAppConfigs(appsDir, errors);
    for (const auto& e : errors) std::fprintf(stderr, "c1-replay: %s: %s\n", appsDir.c_str(), e.c_str());
    if (apps.empty()) {
        std::fprintf(stderr, "c1-replay: no app config in %s\n", appsDir.c_str());
        return 2;
    }
    for (const auto& c : apps) inv::markAppAreas(c);  // as agentd does when it loads them
    std::ifstream in(inPath);
    if (!in) {
        std::fprintf(stderr, "c1-replay: cannot read %s\n", inPath.c_str());
        return 2;
    }
    std::ofstream out(outPath, std::ios::app);
    if (!out) {
        std::fprintf(stderr, "c1-replay: cannot write %s\n", outPath.c_str());
        return 2;
    }
    edgeagent::JsonLimits limits;
    limits.max_string_bytes = 1 << 20;
    std::string line;
    int n = 0;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        auto parsed = edgeagent::parseJson(line, limits);
        if (!parsed.ok) {
            std::fprintf(stderr, "c1-replay: bad record: %s\n", parsed.error.c_str());
            return 1;
        }
        const Json& rec = parsed.value;
        const std::string taskId = rec.findString("task_id") ? *rec.findString("task_id") : "";
        const Json& event = *rec.find("event");
        const Json& observations = *rec.find("observations");
        int64_t pre = 0;
        if (const Json* p = rec.find("pre_assessment_ms"); p && p->isInt()) pre = p->asInt();

        const Json facts = inv::rdFacts(event, observations);
        const Json candidates = inv::categoryCandidates(event, observations);
        const Json rule = inv::ruleAssessment(event, candidates, observations);

        Json trace = Json::array();
        const int64_t t0 = ipc::monotonicMs();
        ipc::SpawningChannel channel(edgeagent::runtime::splitArgs(worker), nullptr);
        sched::AssessmentStep step;
        step.channel = &channel;
        step.deadlineMs = t0 + taskDeadlineMs - pre;
        step.stepTimeoutMs = stepTimeoutMs;
        sched::AssessmentOutcome o = sched::assessInvestigation(
            event, facts, candidates, observations, rule, taskId, step, [&](const char* kind, Json body) {
                body.set("kind", Json::string(kind)).set("t_ms", Json::integer(ipc::monotonicMs() - t0));
                trace.push(std::move(body));
            });
        const std::string how = channel.stop(2000);

        Json r = Json::object();
        r.set("task_id", Json::string(taskId));
        r.set("recomputed", Json::object().set("category_candidates", candidates).set("rule_assessment", rule));
        r.set("assessment", o.assessment);
        r.set("diagnosis_source", Json::string(o.source));
        if (!o.fallback.empty()) r.set("fallback_reason", Json::string(o.fallback));
        r.set("exchanges", Json::integer(o.exchanges));
        r.set("duration_ms", Json::integer(ipc::monotonicMs() - t0));
        r.set("worker_stopped", Json::string(how));
        r.set("trace", std::move(trace));
        out << r.dump() << "\n";
        out.flush();
        ++n;
        std::fprintf(stderr, "c1-replay: %s %s %s/%s%s\n", taskId.c_str(), o.source.c_str(),
                     o.assessment.findString("category") ? o.assessment.findString("category")->c_str() : "?",
                     o.assessment.findString("side") ? o.assessment.findString("side")->c_str() : "?",
                     o.fallback.empty() ? "" : (" (" + o.fallback + ")").c_str());
    }
    std::fprintf(stderr, "c1-replay: %d task(s)\n", n);
    return 0;
}
