#pragma once

// Anomaly assessment for app_anomaly and peer_connection_anomaly (C1): from the task's
// observations to the deterministic part of the R&D report, the category candidates the evidence
// supports, the rule assessment, and the checks a model assessment must pass.
//
// Observations are in task-report form: {evidence_id, tool, arguments, status, data}. The tools:
//   get_app_log_deviation   data {unit, run_pid, run_start_boot_ms, check: logbase::check result,
//                                 lines: [{t_boot_ms, text}], untrusted}
//   get_connection_timeline data: netcap::traceCaptureDir trace
//   probe_network | probe_storage | probe_video | probe_time | probe_kernel_log   data: probes.hpp
//   get_service_status, get_process_stats, get_system_snapshot   as in the v2 tool surface
//
// Pure functions: no I/O, unit-tested directly.

#include <string>
#include <vector>

#include "edgeagent/json.hpp"

namespace edgeagent::investigate {

const std::vector<std::string>& allCategories();
const std::vector<std::string>& allSides();
// The sides a category can be on; the first is the rule's default. side is where the cause starts
// (owner, 2026-12-09): a symptom category (app_*) or "other" may take any side, but checkAssessment
// keeps local_system, peer or environment only if the cause cites evidence of that origin and
// otherwise lowers the side to unknown (check "side_origin").
std::vector<std::string> sidesFor(const std::string& category);

// Areas (network, storage, video, memory, time) one logbase deviation is about.
std::vector<std::string> deviationAreas(const Json& deviation);

// The areas to probe for a logbase check result (null: none known).
std::vector<std::string> areasToProbe(const Json* check);

// [{category, sides: [...], why, evidence_ids: [...]}]; "unknown" is always last.
Json categoryCandidates(const Json& event, const Json& observations);

// C2 open mode: the candidates plus "other" (any side but unknown, no evidence of its own), placed
// before "unknown". The model may then state a cause outside the known families; checkAssessment
// still requires its text to cite this task's evidence and to name only what that evidence shows.
Json withOtherCategory(const Json& candidates);

// The rule assessment: the first candidate in a fixed priority order, its default side (or the
// side the evidence shows), template texts, citing the candidate's evidence.
Json ruleAssessment(const Json& event, const Json& candidates, const Json& observations);

// Checks a model assessment against the candidates and the evidence. On success `assessment` is the
// sanitised copy; else `reason` says what to fix (sent back to the model once).
struct AssessmentCheck {
    bool ok = false;
    std::string reason;
    Json checks = Json::array();  // [{check, result: pass|fail|lowered, detail}]
    Json assessment;
};
AssessmentCheck checkAssessment(const Json& reply, const Json& candidates, const Json& observations);

// The deterministic part of rd_report: {summary, timeline, deviations, probes}.
Json rdFacts(const Json& event, const Json& observations);

// A small view of the evidence for the model: per observation its id, tool and the facts that
// matter (status and findings of probes, the check's spine summary and deviations, the
// connection findings), so the prompt stays near the size of the F08-F11 prompts. For an
// app_anomaly, connection findings from before the investigated run are left out and counted
// (findings_before_run).
Json compactEvidence(const Json& event, const Json& observations);

}  // namespace edgeagent::investigate
