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

}  // namespace edgeagent::policy
