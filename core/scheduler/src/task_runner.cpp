#include "edgeagent/scheduler/task_runner.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/policy/grounding.hpp"
#include "edgeagent/policy/proposal_policy.hpp"
#include "edgeagent/version.hpp"

namespace edgeagent::scheduler {

namespace {

constexpr size_t kMaxHypotheses = 3;
constexpr size_t kMaxCauseBytes = 200;
constexpr size_t kRequestBudgetBytes = 60000;  // below the 64 KiB frame limit

Json str(const std::string& s) { return Json::string(s); }

std::string fmt1(double v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f", v);
    return buf;
}

Json hypothesis(const std::string& cause, const char* confidence, const std::vector<std::string>& evidence,
                const std::vector<std::string>& missing) {
    Json h = Json::object();
    h.set("cause", str(cause));
    h.set("confidence", str(confidence));
    Json ev = Json::array();
    for (const auto& e : evidence) ev.push(str(e));
    h.set("evidence_ids", std::move(ev));
    Json mi = Json::array();
    for (const auto& m : missing) mi.push(str(m));
    h.set("missing_evidence", std::move(mi));
    return h;
}

Json observationJson(const Observation& o, bool withData) {
    Json j = Json::object();
    j.set("evidence_id", str(o.evidence_id));
    j.set("tool", str(o.tool));
    j.set("arguments", o.arguments);
    j.set("origin", str(o.origin));
    j.set("status", str(o.result.status));
    if (o.result.status == "ok") {
        j.set("data", withData ? o.result.data : Json::object().set("truncated", Json::boolean(true)));
    } else {
        j.set("error", str(o.result.error));
    }
    return j;
}

// Validates a worker diagnosis against this task's evidence. Returns the
// sanitised hypotheses (empty on failure) and an error text.
Json checkDiagnosis(const Json& reply, const std::vector<Observation>& obs, std::string& error,
                    std::vector<Json>& notes) {
    Json out = Json::array();
    const Json* hyps = reply.find("hypotheses");
    if (!hyps || !hyps->isArray() || hyps->items().empty() || hyps->items().size() > kMaxHypotheses) {
        error = "hypotheses must be an array of 1..3 items";
        return out;
    }
    bool anySupported = false;
    for (const Json& h : hyps->items()) {
        const std::string* cause = h.isObject() ? h.findString("cause") : nullptr;
        const std::string* conf = h.isObject() ? h.findString("confidence") : nullptr;
        const Json* ids = h.isObject() ? h.find("evidence_ids") : nullptr;
        if (!cause || cause->empty() || cause->size() > kMaxCauseBytes || !conf ||
            (*conf != "low" && *conf != "medium" && *conf != "high") || !ids || !ids->isArray()) {
            error = "malformed hypothesis";
            return Json::array();
        }
        Json clean = Json::object();
        clean.set("cause", str(*cause));
        clean.set("confidence", str(*conf));
        Json verified = Json::array();
        for (const Json& id : ids->items()) {
            if (!id.isString()) continue;
            const bool known = std::any_of(obs.begin(), obs.end(), [&](const Observation& o) {
                return o.evidence_id == id.asString() && o.result.status == "ok";
            });
            if (known) {
                verified.push(id);
            } else {
                Json n = Json::object();
                n.set("rule", str("evidence_must_exist"));
                n.set("action", str("dropped unknown evidence id"));
                n.set("evidence_id", id);
                notes.push_back(std::move(n));
            }
        }
        if (!verified.items().empty()) anySupported = true;
        clean.set("evidence_ids", std::move(verified));
        const Json* missing = h.find("missing_evidence");
        Json m = Json::array();
        if (missing && missing->isArray()) {
            for (const Json& x : missing->items()) {
                if (x.isString() && x.asString().size() <= kMaxCauseBytes && m.items().size() < 5) m.push(x);
            }
        }
        clean.set("missing_evidence", std::move(m));
        out.push(std::move(clean));
    }
    if (!anySupported) {
        error = "no hypothesis cites evidence produced by this task";
        return Json::array();
    }
    return out;
}

}  // namespace

namespace {

// The agent's own processes are reported, never blamed, for memory events: the
// E2-lite run showed llama-server's RSS growing past a 500 MiB test leak.
bool isAgentProcess(const std::string& comm) { return comm == "llama-server" || comm == "agentd"; }

const Observation* latest(const std::vector<Observation>& obs, const std::string& tool, const char* sortBy = nullptr) {
    for (auto it = obs.rbegin(); it != obs.rend(); ++it) {
        if (it->tool != tool || it->result.status != "ok") continue;
        if (sortBy) {
            const std::string* s = it->result.data.findString("sort_by");
            if (!s || *s != sortBy) continue;
        }
        return &*it;
    }
    return nullptr;
}

// Process list of a process_stats result or of a snapshot (processes.top).
const Json* processList(const Observation& o) {
    const Json* list = o.result.data.find("processes");
    if (list && list->isObject()) list = list->find("top");
    return (list && list->isArray()) ? list : nullptr;
}

std::string procText(const Json& p) {
    const std::string comm = p.findString("comm") ? *p.findString("comm") : "?";
    const int64_t pid = p.find("pid") ? p.find("pid")->asInt() : -1;
    return "'" + comm + "' (pid " + std::to_string(pid) + ")";
}

bool cpuDiagnosis(const Observation& o, Json& hyps) {
    const Json* list = processList(o);
    if (!list || list->items().empty()) return false;
    const Json* top = &list->items().front();
    for (const Json& p : list->items()) {  // snapshot top lists are CPU-sorted; be explicit anyway
        if (p.find("cpu_pct_core") && top->find("cpu_pct_core") &&
            p.find("cpu_pct_core")->asDouble() > top->find("cpu_pct_core")->asDouble()) {
            top = &p;
        }
    }
    const double pct = top->find("cpu_pct_core") ? top->find("cpu_pct_core")->asDouble() : 0.0;
    if (pct >= 50.0) {
        hyps.push(hypothesis("process " + procText(*top) + " uses " + fmt1(pct) + "% of one CPU, the highest on the system",
                             "medium", {o.evidence_id}, {"whether this load is expected"}));
    } else {
        // Do not blame the busiest of a quiet system (F12). No process name in the sentence:
        // grounding's keyword checks would read "highest: 'x' at 1%" as naming x as the cause.
        hyps.push(hypothesis("no process is using significant CPU (the highest is at " + fmt1(pct) +
                                 "% of one CPU); the CPU event is not confirmed by the evidence",
                             "low", {o.evidence_id}, {"a CPU sample taken while the event was active"}));
    }
    return true;
}

bool memoryDiagnosis(const Observation& o, Json& hyps) {
    const Json* list = processList(o);
    if (!list || list->items().empty()) return false;
    const Json* culprit = nullptr;
    std::string agentNote;
    for (const Json& p : list->items()) {  // RSS-sorted
        const std::string comm = p.findString("comm") ? *p.findString("comm") : "";
        const double mib = p.find("rss_kb") ? static_cast<double>(p.find("rss_kb")->asInt()) / 1024.0 : 0.0;
        if (isAgentProcess(comm)) {
            if (!culprit && agentNote.empty()) {
                agentNote = "; the agent's own " + procText(p) + " holds " + fmt1(mib) + " MiB";
            }
            continue;
        }
        if (!culprit) culprit = &p;
    }
    if (!culprit) {
        hyps.push(hypothesis("only the agent's own processes hold significant memory" + agentNote, "low",
                             {o.evidence_id}, {"memory growth trend"}));
        return true;
    }
    const double mib = culprit->find("rss_kb") ? static_cast<double>(culprit->find("rss_kb")->asInt()) / 1024.0 : 0.0;
    hyps.push(hypothesis("process " + procText(*culprit) + " holds the most resident memory outside the agent, " +
                             fmt1(mib) + " MiB" + agentNote,
                         "medium", {o.evidence_id}, {"memory growth trend"}));
    return true;
}

bool serviceDiagnosis(const Observation& o, Json& hyps) {
    const auto get = [&](const char* k) {
        const std::string* s = o.result.data.findString(k);
        return s ? *s : std::string("?");
    };
    const Json* restarts = o.result.data.find("restarts");
    const Json* status = o.result.data.find("exec_main_status");
    std::string cause = "service " + get("service_id") + " is " + get("active_state") + "/" + get("sub_state") +
                        " (result " + get("result");
    if (status && status->isInt()) cause += ", exit status " + std::to_string(status->asInt());
    if (restarts && restarts->isInt()) cause += ", " + std::to_string(restarts->asInt()) + " restarts";
    cause += ")";
    hyps.push(hypothesis(cause, get("active_state") == "active" ? "low" : "medium", {o.evidence_id}, {"service logs"}));
    return true;
}

}  // namespace

Json ruleDiagnosis(const Json& event, const std::vector<Observation>& observations) {
    Json hyps = Json::array();
    const std::string* typePtr = event.findString("type");
    const std::string type = typePtr ? *typePtr : "";

    // Event-specific rules first, using the most relevant evidence collected.
    if (type == "service_failed") {
        if (const Observation* o = latest(observations, "get_service_status")) serviceDiagnosis(*o, hyps);
    } else if (type == "memory_pressure" || type == "cgroup_oom") {
        if (const Observation* o = latest(observations, "get_process_stats", "rss")) memoryDiagnosis(*o, hyps);
    } else if (type == "cpu_runaway") {
        const Observation* o = latest(observations, "get_process_stats", "cpu");
        if (!o) o = latest(observations, "get_system_snapshot");
        if (o) cpuDiagnosis(*o, hyps);
    }
    if (!hyps.items().empty()) return hyps;

    // Generic fallback: the most recent usable evidence.
    for (auto it = observations.rbegin(); it != observations.rend(); ++it) {
        const Observation& o = *it;
        if (o.result.status != "ok") continue;
        if (o.tool == "get_process_stats") {
            const std::string* sortBy = o.result.data.findString("sort_by");
            if (sortBy && *sortBy == "rss" ? memoryDiagnosis(o, hyps) : cpuDiagnosis(o, hyps)) break;
            continue;
        }
        if (o.tool == "get_service_status") {
            serviceDiagnosis(o, hyps);
            break;
        }
        if (o.tool == "get_system_snapshot") {
            const Json* cpu = o.result.data.find("cpu");
            const Json* mem = o.result.data.find("memory");
            std::string cause = "no single cause identified;";
            if (cpu && cpu->find("busy_pct")) cause += " CPU busy " + fmt1(cpu->find("busy_pct")->asDouble()) + "%";
            if (mem && mem->find("available_kb") && mem->find("available_kb")->isInt()) {
                cause += ", MemAvailable " + fmt1(static_cast<double>(mem->find("available_kb")->asInt()) / 1024.0) +
                         " MiB";
            }
            hyps.push(hypothesis(cause, "low", {o.evidence_id}, {"per-process breakdown"}));
            break;
        }
    }
    if (hyps.items().empty()) {
        hyps.push(hypothesis("unknown: no usable evidence was collected", "low", {}, {"any successful tool result"}));
    }
    return hyps;
}

Json TaskRunner::run(const Json& event, const std::string& taskId) {
    const int64_t t0 = ipc::monotonicMs();
    const int64_t deadline = t0 + config_.task_deadline_ms;
    const std::string* corr = event.findString("correlation_id");
    const std::string correlation = corr ? *corr : taskId;

    std::vector<Observation> obs;
    std::vector<std::string> callKeys;
    std::vector<Json> notes;
    Json lastRejection;
    Json diagnosis;
    std::string diagnosisSource;
    std::string outcome;
    std::string fallbackReason;
    int step = 0;
    int rejections = 0;
    uint32_t exchanges = 0;
    uint32_t staleDropped = 0;
    bool workerUsable = channel_ != nullptr;
    std::string workerError;

    auto isCancelled = [&] { return cancel_ && cancel_->cancelled(); };
    auto trace = [&](const char* kind, Json body) {
        body.set("kind", str(kind));
        body.set("task_id", str(taskId));
        body.set("correlation_id", str(correlation));
        body.set("t_ms", Json::integer(ipc::monotonicMs() - t0));
        if (trace_) trace_(body);
    };
    auto addNotes = [&](std::vector<Json>& ns) {
        for (auto& n : ns) {
            trace("policy", n);
            notes.push_back(std::move(n));
        }
        ns.clear();
    };
    auto execute = [&](const std::string& tool, const Json& args, const char* origin) {
        Observation o;
        o.evidence_id = taskId + "-ev" + std::to_string(obs.size() + 1);
        o.tool = tool;
        o.arguments = args;
        o.origin = origin;
        const int64_t start = ipc::monotonicMs();
        o.result = tools_.run(tool, args, std::min(deadline, start + config_.tool_timeout_ms));
        callKeys.push_back(policy::callKey(tool, args));
        Json t = observationJson(o, true);
        t.set("duration_ms", Json::integer(ipc::monotonicMs() - start));
        trace("tool", std::move(t));
        obs.push_back(std::move(o));
    };
    auto rejectProposal = [&](const std::string& tool, const Json& args, const std::string& reason,
                              const std::string& detail) {
        ++rejections;
        lastRejection = Json::object();
        lastRejection.set("tool", str(tool));
        lastRejection.set("arguments", args);
        lastRejection.set("reason", str(reason));
        lastRejection.set("detail", str(detail));
        Json n = Json::object();
        n.set("rule", str(reason));
        n.set("action", str("rejected proposal"));
        n.set("detail", str(detail));
        n.set("step", Json::integer(step));
        std::vector<Json> one{std::move(n)};
        addNotes(one);
        if (rejections > config_.max_rejections) {
            workerUsable = false;
            fallbackReason = "too_many_rejections";
        }
    };

    {
        Json t = Json::object();
        t.set("event", event);
        t.set("worker", Json::boolean(workerUsable));
        trace("task_started", std::move(t));
    }

    if (config_.rule_first_evidence && policy::isKnownEventType(event)) {
        // Known P0 event: gather the rule's evidence before the model is asked (E2-lite finding).
        Json n = Json::object();
        n.set("rule", str("rule_first_evidence")).set("action", str("ran the rule evidence plan before the model"));
        std::vector<Json> one{std::move(n)};
        addNotes(one);
        for (const auto& [tool, args] : policy::ruleEvidencePlan(event)) {
            if (ipc::monotonicMs() < deadline && !isCancelled()) execute(tool, args, "rule");
        }
    }

    while (outcome.empty()) {
        if (isCancelled()) {
            // Stop now: no more tools or exchanges. Report what was gathered (no I/O needed).
            fallbackReason = "cancelled";
            diagnosis = ruleDiagnosis(event, obs);
            diagnosisSource = "rule";
            outcome = "cancelled";
            break;
        }
        const int64_t now = ipc::monotonicMs();
        if (now >= deadline) {
            if (fallbackReason.empty()) fallbackReason = "task_deadline";
            workerUsable = false;
        }

        if (!workerUsable) {
            // RULE path: guarantee at least one piece of evidence, then a rule diagnosis.
            if (obs.empty() && now < deadline) {
                for (const auto& [tool, args] : policy::ruleEvidencePlan(event)) {
                    if (!isCancelled()) execute(tool, args, "rule");
                }
                continue;
            }
            diagnosis = ruleDiagnosis(event, obs);
            diagnosisSource = "rule";
            outcome = "rule_diagnosis";
            break;
        }

        ++step;
        const int toolCalls = static_cast<int>(obs.size());
        const char* phase = obs.empty() ? "evidence"
                            : toolCalls >= config_.max_tool_calls ? "diagnosis"
                                                                  : "evidence_or_diagnosis";

        Json budget = Json::object();
        budget.set("remaining_tool_calls", Json::integer(std::max(0, config_.max_tool_calls - toolCalls)));
        budget.set("deadline_ms", Json::integer(deadline - now));
        Json context = Json::object();
        context.set("event", event);
        context.set("phase", str(phase));
        context.set("monitor_event", Json::boolean(policy::isMonitorEvent(event)));
        Json obsArr = Json::array();
        for (const auto& o : obs) obsArr.push(observationJson(o, true));
        context.set("observations", std::move(obsArr));
        if (!lastRejection.isNull()) context.set("last_rejection", lastRejection);

        Json req = Json::object();
        req.set("version", Json::integer(kIpcProtocolVersion));
        req.set("type", str("reasoning_request"));
        req.set("task_id", str(taskId));
        req.set("step", Json::integer(step));
        req.set("budget", std::move(budget));
        req.set("context", context);
        // Keep the frame bounded: drop the payload of the oldest observations first.
        for (size_t drop = 0; req.dump().size() > kRequestBudgetBytes && drop < obs.size(); ++drop) {
            Json trimmed = Json::array();
            for (size_t i = 0; i < obs.size(); ++i) trimmed.push(observationJson(obs[i], i > drop));
            context.set("observations", std::move(trimmed));
            req.set("context", context);
        }

        const int64_t exDeadline = std::min(deadline, now + config_.step_timeout_ms);
        {
            Json t = Json::object();
            t.set("step", Json::integer(step));
            t.set("phase", str(phase));
            t.set("bytes", Json::integer(static_cast<int64_t>(req.dump().size())));
            trace("request", std::move(t));
        }
        const int64_t exStart = ipc::monotonicMs();
        ipc::ExchangeResult ex = channel_->exchange(req, exDeadline);
        ++exchanges;
        staleDropped += ex.stale_dropped;
        {
            Json t = Json::object();
            t.set("step", Json::integer(step));
            t.set("status", str(ipc::ioStatusName(ex.status)));
            t.set("duration_ms", Json::integer(ipc::monotonicMs() - exStart));
            if (ex.stale_dropped) t.set("stale_dropped", Json::integer(ex.stale_dropped));
            if (ex.status == ipc::IoStatus::kOk) {
                t.set("reply", ex.reply);
            } else {
                t.set("error", str(ex.error));
            }
            trace("reply", std::move(t));
        }
        if (ex.status != ipc::IoStatus::kOk) {
            workerUsable = false;
            workerError = std::string(ipc::ioStatusName(ex.status)) + ": " + ex.error;
            fallbackReason = ex.status == ipc::IoStatus::kTimeout     ? "worker_timeout"
                             : ex.status == ipc::IoStatus::kCancelled ? "cancelled"
                                                                      : "worker_failure";
            continue;
        }

        const std::string* type = ex.reply.findString("type");
        const std::string replyType = type ? *type : "";
        if (replyType == "worker_error") {
            const std::string* msg = ex.reply.findString("message");
            workerUsable = false;
            workerError = msg ? *msg : "worker_error";
            fallbackReason = "worker_error";
            continue;
        }

        if (replyType == "action_proposal") {
            const std::string* tool = ex.reply.findString("tool");
            const Json* args = ex.reply.find("arguments");
            const std::string toolName = tool ? *tool : "";
            const Json argsJson = args ? *args : Json();
            if (std::string(phase) == "diagnosis") {
                rejectProposal(toolName, argsJson, "diagnosis_required", "tool budget exhausted");
                continue;
            }
            policy::ProposalCheck chk = policy::checkProposal(event, step, toolName, argsJson, callKeys);
            addNotes(chk.notes);
            if (!chk.accepted) {
                rejectProposal(toolName, argsJson, chk.reject_reason, chk.detail);
                if (obs.empty()) {
                    // First-step evidence policy: gather the rule baseline's evidence instead.
                    auto [rt, ra] = policy::defaultEvidenceTool(event);
                    Json n = Json::object();
                    n.set("rule", str("first_step_default_tool"));
                    n.set("action", str("ran rule evidence tool"));
                    n.set("tool", str(rt));
                    std::vector<Json> one{std::move(n)};
                    addNotes(one);
                    execute(rt, ra, "rule");
                }
                continue;
            }
            lastRejection = Json();
            if (tools::findTool(chk.tool)->terminal) {
                const std::string* reason = chk.arguments.findString("reason");
                if (obs.empty()) {
                    // Allowed only for non-monitor input (e.g. an out-of-scope operator request).
                    diagnosis = Json::array();
                    diagnosis.push(hypothesis(std::string("declined: ") + (reason ? *reason : ""), "low", {}, {}));
                    diagnosisSource = "model";
                    outcome = "declined";
                } else {
                    workerUsable = false;
                    fallbackReason = "model_gave_up";
                }
                continue;
            }
            execute(chk.tool, chk.arguments, "model");
            continue;
        }

        if (replyType == "diagnosis") {
            if (obs.empty()) {
                rejectProposal("diagnosis", Json(), "evidence_required", "diagnosis before any evidence");
                auto [rt, ra] = policy::defaultEvidenceTool(event);
                execute(rt, ra, "rule");
                continue;
            }
            std::string err;
            std::vector<Json> dnotes;
            Json clean = checkDiagnosis(ex.reply, obs, err, dnotes);
            addNotes(dnotes);
            if (!err.empty()) {
                rejectProposal("diagnosis", Json(), "unsupported_diagnosis", err);
                continue;
            }
            // Grounding: the claim must agree with the evidence it cites.
            Json obsJson = Json::array();
            for (const auto& o : obs) obsJson.push(observationJson(o, true));
            Json grounded = Json::array();
            std::string groundReject, groundDetail;
            for (const Json& h : clean.items()) {
                policy::GroundingResult g = policy::groundHypothesis(event, h, obsJson);
                Json hh = h;
                hh.set("grounding", Json::object().set("status", str(g.status)).set("checks", g.checks));
                grounded.push(std::move(hh));
                if (groundReject.empty() && (g.status == "contradicted" || g.status == "unspecific")) {
                    groundReject = g.status == "contradicted" ? "contradicted_by_evidence" : "unspecific_diagnosis";
                    groundDetail = g.summary;
                }
            }
            {
                Json t = Json::object();
                t.set("step", Json::integer(step)).set("hypotheses", grounded);
                trace("grounding", std::move(t));
            }
            if (!groundReject.empty()) {
                rejectProposal("diagnosis", Json(), groundReject, groundDetail);
                continue;
            }
            diagnosis = std::move(grounded);
            diagnosisSource = "model";
            outcome = "diagnosed";
            continue;
        }

        rejectProposal(replyType, Json(), "unknown_reply_type", "expected action_proposal or diagnosis");
    }

    Json report = Json::object();
    report.set("version", Json::integer(1));
    report.set("type", str("task_report"));
    report.set("task_id", str(taskId));
    report.set("correlation_id", str(correlation));
    if (const std::string* id = event.findString("event_id")) report.set("event_id", str(*id));
    if (const std::string* t = event.findString("type")) report.set("event_type", str(*t));
    if (const std::string* r = event.findString("resource_id")) report.set("resource_id", str(*r));
    report.set("outcome", str(outcome));
    report.set("diagnosis_source", str(diagnosisSource));
    if (!fallbackReason.empty()) report.set("fallback_reason", str(fallbackReason));
    Json obsAll = Json::array();
    for (const auto& o : obs) obsAll.push(observationJson(o, true));
    if (diagnosisSource == "rule") {
        // Rule hypotheses are built from the evidence; ground them too, for a uniform report.
        Json grounded = Json::array();
        for (const Json& h : diagnosis.items()) {
            policy::GroundingResult g = policy::groundHypothesis(event, h, obsAll);
            Json hh = h;
            hh.set("grounding", Json::object().set("status", str(g.status)).set("checks", g.checks));
            grounded.push(std::move(hh));
        }
        diagnosis = std::move(grounded);
    }
    report.set("observed_facts", policy::observedFacts(obsAll));
    report.set("hypotheses", diagnosis);
    Json obsArr = Json::array();
    for (const auto& o : obs) obsArr.push(observationJson(o, true));
    report.set("observations", std::move(obsArr));
    Json pn = Json::array();
    for (const auto& n : notes) pn.push(n);
    report.set("policy_notes", std::move(pn));
    Json counters = Json::object();
    counters.set("steps", Json::integer(step));
    counters.set("tool_calls", Json::integer(static_cast<int64_t>(obs.size())));
    counters.set("rejections", Json::integer(rejections));
    counters.set("worker_exchanges", Json::integer(exchanges));
    counters.set("stale_replies_dropped", Json::integer(staleDropped));
    report.set("counters", std::move(counters));
    if (!workerError.empty()) report.set("worker_error", str(workerError));
    report.set("duration_ms", Json::integer(ipc::monotonicMs() - t0));
    {
        Json t = Json::object();
        t.set("outcome", str(outcome)).set("diagnosis_source", str(diagnosisSource)).set("hypotheses", diagnosis);
        trace("task_finished", std::move(t));
    }
    return report;
}

}  // namespace edgeagent::scheduler
