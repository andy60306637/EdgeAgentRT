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
    int max_tool_calls = 4;            // plan §4.1 starts at 8; the slice uses 4
    int64_t task_deadline_ms = 120000;
    int64_t step_timeout_ms = 60000;   // per worker exchange
    int64_t tool_timeout_ms = 10000;   // per tool execution
    int max_rejections = 2;            // invalid/denied proposals before rule fallback
    bool rule_first_evidence = true;   // known P0 events: run the rule's evidence plan before the model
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
Json ruleDiagnosis(const Json& event, const std::vector<Observation>& observations);

}  // namespace edgeagent::scheduler
