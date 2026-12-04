#pragma once

// Investigation task for app_anomaly and peer_connection_anomaly (C1,
// docs/design/anomaly-investigation.md). Separate from TaskRunner, so the tool surface and the flow
// of every other event type stay as in F08-F11.
//
// The fixed workflow: agentd gathers the evidence the deviations point to (log check, service state,
// probes, connection timeline), writes the deterministic part of rd_report, derives the category
// candidates, and asks the model only for the assessment. The assessment must pass
// investigate::checkAssessment; a rejected one gets one retry with the reason, then the rule
// assessment is used. Without a worker, or with modelAssesses = false, the rule writes it.

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "edgeagent/investigate/appconf.hpp"
#include "edgeagent/investigate/applog.hpp"
#include "edgeagent/investigate/probes.hpp"
#include "edgeagent/ipc/worker.hpp"
#include "edgeagent/json.hpp"
#include "edgeagent/scheduler/task_runner.hpp"
#include "edgeagent/tools/registry.hpp"

namespace edgeagent::scheduler {

struct InvestigatedApp {
    investigate::AppConfig config;
    // Shared with the application monitor (it polls; the task reads). Null in one-shot mode: the
    // task then reads the journal itself.
    std::shared_ptr<investigate::AppLog> log;
};

struct InvestigationConfig {
    std::vector<InvestigatedApp> apps;
    std::string captureDir = "/var/lib/edgeagent-capture";
    std::string systemctl = "systemctl";
    investigate::ProbeEnv probe;
    int64_t minWallS = 0;            // probe_time: a clock before this is wrong (the build time)
    bool modelAssesses = true;       // false: the rule writes the assessment (no worker exchange)
    int64_t taskDeadlineMs = 120000;
    int64_t stepTimeoutMs = 60000;
    int64_t toolTimeoutMs = 10000;
};

bool isInvestigationEvent(const Json& event);

// The assessment step on its own: the model's answer (checked by grounding, one retry with the
// reason) or the rule's. InvestigationRunner::run calls it after gathering the evidence; the C1
// replay (tools/eval/c1_replay.cpp) calls it on recorded evidence, so both run the same code.
struct AssessmentStep {
    ipc::ReasoningChannel* channel = nullptr;  // null: the rule writes the assessment
    bool modelAssesses = true;
    int64_t deadlineMs = 0;  // monotonic; the task's deadline
    int64_t stepTimeoutMs = 60000;
    const ipc::CancelToken* cancel = nullptr;
};

struct AssessmentOutcome {
    Json assessment;       // with "source" and "grounding" set
    std::string source;    // "model" or "rule"
    std::string fallback;  // why the rule's assessment was used; "" when the model's was
    uint32_t exchanges = 0;
};

using AssessmentTrace = std::function<void(const char* kind, Json body)>;

AssessmentOutcome assessInvestigation(const Json& event, const Json& facts, const Json& candidates,
                                      const Json& observations, const Json& rule, const std::string& taskId,
                                      const AssessmentStep& step, const AssessmentTrace& trace);

class InvestigationRunner {
public:
    InvestigationRunner(const InvestigationConfig& config, ipc::ReasoningChannel* channel, tools::ToolExecutor& tools,
                        TraceSink trace, const ipc::CancelToken* cancel = nullptr)
        : config_(config), channel_(channel), tools_(tools), trace_(std::move(trace)), cancel_(cancel) {}

    Json run(const Json& event, const std::string& taskId);

private:
    const InvestigatedApp* appFor(const Json& event) const;
    tools::ToolResult runTool(const std::string& tool, const Json& args, const InvestigatedApp* app, int64_t deadlineMs);

    const InvestigationConfig& config_;
    ipc::ReasoningChannel* channel_;
    tools::ToolExecutor& tools_;
    TraceSink trace_;
    const ipc::CancelToken* cancel_;
};

}  // namespace edgeagent::scheduler
