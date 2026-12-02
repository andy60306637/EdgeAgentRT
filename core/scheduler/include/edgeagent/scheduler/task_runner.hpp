#pragma once

// Constrained ReAct task (plan §4.1), single owner of all task state.
//
// The runner owns task_id, step counter, budget, deadline and evidence ids. The
// ai-worker only proposes (action_proposal / diagnosis); every proposal passes
// policy::checkProposal before a read-only tool runs, and every diagnosis must
// cite evidence ids this task really produced. Worker failure, timeout, invalid
// output or budget exhaustion degrade to the rule baseline (RULE_FALLBACK);
// the task always ends with a report. Every transition is emitted to the trace.

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "edgeagent/ipc/worker.hpp"
#include "edgeagent/json.hpp"
#include "edgeagent/tools/registry.hpp"

namespace edgeagent::scheduler {

struct TaskConfig {
    int max_tool_calls = 6;            // plan §4.1 starts at 8; M3: 6 (rule-first may use 2)
    int64_t task_deadline_ms = 120000;
    int64_t step_timeout_ms = 60000;   // per worker exchange
    int64_t tool_timeout_ms = 10000;   // per tool execution
    int max_rejections = 2;            // invalid/denied proposals before rule fallback
    bool rule_first_evidence = true;   // known P0 events: run the rule's evidence plan before the model
    bool rule_authoritative = true;    // M3: a complete rule diagnosis is final; the model is not asked
    bool fixed_workflow = false;       // E2 ablation: fixed evidence set, the model only diagnoses
    // E2 v4: in the diagnosis phase (the fixed workflow, or the tool budget used up), the culprit
    // must be one of the candidates the evidence supports (context.culprit_candidates; the worker
    // turns them into the answer grammar). A culprit that grounding rejected is not offered again.
    // false: the M3 A' interface (free culprit id).
    bool culprit_candidates = true;
    // E2 v5: in the fixed workflow's diagnosis phase, agentd picks the culprit from the candidates
    // by a fixed order (policy::pickCandidate) instead of asking the model. Grounding still checks
    // the pick; a rejected pick is followed by the next. The report's diagnosis_source is
    // "candidate_order". Needs fixed_workflow and culprit_candidates; no worker is needed.
    bool culprit_pick_order = false;
};

using TraceSink = std::function<void(const Json&)>;

class TaskRunner {
public:
    // `channel` may be null: rule-only operation (no model available).
    // `cancel` (optional): checked between steps; channels and tools built on the same
    // token also return at once. A cancelled task ends with outcome "cancelled" and a
    // rule diagnosis of whatever evidence it already had.
    TaskRunner(TaskConfig config, ipc::ReasoningChannel* channel, tools::ToolExecutor& tools, TraceSink trace,
               const ipc::CancelToken* cancel = nullptr)
        : config_(config), channel_(channel), tools_(tools), trace_(std::move(trace)), cancel_(cancel) {}

    // Runs one task for `event` to completion and returns its task_report.
    Json run(const Json& event, const std::string& taskId);

private:
    TaskConfig config_;
    ipc::ReasoningChannel* channel_;
    tools::ToolExecutor& tools_;
    TraceSink trace_;
    const ipc::CancelToken* cancel_;
};

struct Observation {
    std::string evidence_id;
    std::string tool;
    Json arguments;
    std::string origin;  // "model" or "rule"
    tools::ToolResult result;
};

// Rule baseline diagnosis from collected evidence (also used as fallback).
// `complete` says whether the rule explains the event (M3):
//   cpu_runaway / memory events with a process ranking - yes (culprit, or "not confirmed");
//   service_failed - yes for a failed declared dependency, an active unit, or a self-explaining
//                    result (signal, core-dump, watchdog, oom-kill, timeout, start-limit-hit);
//                    no for a bare exit-code failure (why it exited is not in the state);
//   anything else (unknown event types, generic fallback) - no.
struct RuleAssessment {
    Json hypotheses = Json::array();
    bool complete = false;
    std::string why;  // when incomplete
};
RuleAssessment ruleAssess(const Json& event, const std::vector<Observation>& observations);
Json ruleDiagnosis(const Json& event, const std::vector<Observation>& observations);

}  // namespace edgeagent::scheduler
