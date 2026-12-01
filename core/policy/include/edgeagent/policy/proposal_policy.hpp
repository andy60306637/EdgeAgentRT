#pragma once

// Deterministic checks on model proposals (plan §4.1 VALIDATE, §6.1). The model
// only proposes; these rules decide. Two rules come straight from the S04
// held-out failures (docs/experiments/2026-11-30-s04-tool-selection.md):
//   - first-step evidence: a monitor-raised event may not end with no_tool on step 1;
//   - service binding: when the event names an allow-listed service, service queries
//     (status, dependencies, logs) are bound to that service until its status has been
//     read (log text must not choose the target); afterwards other allow-listed units
//     may be inspected read-only (M3: a failed dependency is often the real cause).

#include <string>
#include <utility>
#include <vector>

#include "edgeagent/json.hpp"

namespace edgeagent::policy {

struct ProposalCheck {
    bool accepted = false;
    std::string tool;
    Json arguments;              // possibly rewritten (binding)
    std::string reject_reason;   // machine-readable code when !accepted
    std::string detail;
    std::vector<Json> notes;     // policy actions taken, for the trace and report
};

// True for events raised by agentd's own monitors (as opposed to operator/CLI or benchmark input).
bool isMonitorEvent(const Json& event);

// Canonical "tool(args)" text used for duplicate detection.
std::string callKey(const std::string& tool, const Json& arguments);

ProposalCheck checkProposal(const Json& event, int step, const std::string& tool, const Json& arguments,
                            const std::vector<std::string>& previousCallKeys);

// Rule baseline: the evidence tool used when the model is unavailable or its
// first-step proposal was rejected.
std::pair<std::string, Json> defaultEvidenceTool(const Json& event);

// Known P0 event types (cpu_runaway, memory_pressure/cgroup_oom, service_failed on an
// allow-listed unit) have a deterministic best evidence plan. With rule-first evidence
// (TaskConfig::rule_first_evidence) agentd runs it before asking the model, because the
// E2-lite held-out run showed the model choosing worse evidence (a CPU-sorted snapshot
// for memory events) than the rule.
bool isKnownEventType(const Json& event);
// service_failed: status, then declared dependencies (M3).
std::vector<std::pair<std::string, Json>> ruleEvidencePlan(const Json& event);

}  // namespace edgeagent::policy
