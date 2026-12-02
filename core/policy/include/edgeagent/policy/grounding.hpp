#pragma once

// Diagnosis grounding (plan §4.2: "the runtime checks evidence; do not act just
// because the model's text sounds plausible").
//
// Checking that cited evidence ids exist (TaskRunner) is necessary but not
// sufficient: on the device, the model cited real evidence and still claimed
// causes the evidence contradicts, or stayed vague when the evidence named a
// clear culprit (docs/experiments/2026-11-30-s06-vertical-slice.md).
//
// These checks are deterministic and deliberately conservative: they only
// flag what the cited evidence can decide, and say "unverifiable" otherwise.
//   contradicted - a check found the claim inconsistent with the cited evidence
//   unsupported  - (v3) the claim names a unit whose state no cited structured evidence shows
//                  (log lines do not count: they are text written by the service)
//   unspecific   - the evidence names a dominant culprit and the claim names none
//   consistent   - at least one check passed and none failed
//   unverifiable - no check applied

#include <string>
#include <vector>

#include "edgeagent/json.hpp"

namespace edgeagent::policy {

// v3 additions (M3): the agent's own processes (llama-server, agentd) may not be the
// subject of a CPU/memory cause while another process is in the evidence; every unit a
// cause names must have its state in cited get_service_status/get_service_dependencies
// evidence; blaming a unit the evidence shows active is a contradiction.

// v4 (M3 follow-up): when the hypothesis carries a structured culprit {kind, id}, it is checked
// exactly. A process must be in the cited evidence and either dominate the CPU (>= 50 % of a
// core) or be the largest non-agent RSS of an RSS ranking. A service must be failed/inactive in
// cited structured evidence, and is not the root cause while the task's evidence shows another
// unit failed. "none" is unspecific while the task's evidence shows a dominant process or a
// failed unit. The free-text checks still apply to the cause sentence.

struct GroundingResult {
    std::string status = "unverifiable";
    Json checks = Json::array();  // [{check, result: pass|fail|unsupported|unspecific, detail}]
    std::string summary;          // first failing check's detail (for rejection feedback)
};

// `hypothesis`: {cause, confidence, evidence_ids, ...} with ids already verified to exist.
// `observations`: the task's observations as in task_report (evidence_id, tool, status, data).
GroundingResult groundHypothesis(const Json& event, const Json& hypothesis, const Json& observations);

// Facts read directly from evidence (no model involved), for the report.
Json observedFacts(const Json& observations);

// (E2 v4) The culprits this task's evidence could support, for the model to choose from:
// [{kind, id, why}]. A service the evidence shows failed or inactive; a process outside the agent
// at >= 50 % of a core in a CPU sample; the largest process outside the agent in an RSS ranking,
// if it holds at least kMemHolderMib; and always {"none", ""}. Every entry except "none" is one
// that groundHypothesis can accept (it may still call it unspecific: e.g. the event's own service
// while another unit failed). The model picks; grounding still checks the pick.
inline constexpr double kMemHolderMib = 200.0;
Json culpritCandidates(const Json& event, const Json& observations);

// (E2 v5) A fixed order over the candidates, with no model: the culprit a rule would pick.
// Tiers, first non-empty wins; within a tier, the list order:
//  - cpu_runaway: a busy process, a failed service other than the event's resource, the event's
//    own service, a memory holder, none;
//  - memory_pressure / cgroup_oom: a memory holder, a busy process, another failed service, the
//    event's own service, none;
//  - any other event: another failed service, the event's own service, a busy process, a memory
//    holder, none.
// Returns the chosen {kind, id, why}; null for an empty list.
Json pickCandidate(const Json& event, const Json& candidates);

}  // namespace edgeagent::policy
