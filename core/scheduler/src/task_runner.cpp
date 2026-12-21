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

// Structured root cause (M3 follow-up): kind process|service|none, id = comm or unit.
Json culprit(const char* kind, const std::string& id) {
    return Json::object().set("kind", Json::string(kind)).set("id", Json::string(id));
}

Json hypothesis(const std::string& cause, const char* confidence, const std::vector<std::string>& evidence,
                const std::vector<std::string>& missing, Json who = Json()) {
    Json h = Json::object();
    h.set("culprit", who.isNull() ? culprit("none", "") : std::move(who));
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
        if (const Json* c = h.find("culprit")) {
            const std::string* kind = c->isObject() ? c->findString("kind") : nullptr;
            const std::string* id = c->isObject() ? c->findString("id") : nullptr;
            if (!kind || !id || (*kind != "process" && *kind != "service" && *kind != "none") || id->size() > 64 ||
                (*kind != "none" && id->empty())) {
                error = "malformed culprit (kind process|service|none, id = comm or unit)";
                return Json::array();
            }
            clean.set("culprit", Json::object().set("kind", Json::string(*kind)).set("id", Json::string(*id)));
        }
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
                             "medium", {o.evidence_id}, {"whether this load is expected"},
                             culprit("process", top->findString("comm") ? *top->findString("comm") : "")));
    } else {
        // Do not blame the busiest of a quiet system (F12). No process name in the sentence:
        // grounding's keyword checks would read "highest: 'x' at 1%" as naming x as the cause.
        hyps.push(hypothesis("no process is using significant CPU (the highest is at " + fmt1(pct) +
                                 "% of one CPU); the CPU event is not confirmed by the evidence",
                             "low", {o.evidence_id}, {"a CPU sample taken while the event was active"}));
    }
    return true;
}

// §12.1 H (2026-12-21): processes are compared by resident memory above their usual size
// (policy::rssAboveUsualKb), which is their RSS when the evidence has no usual sizes (the rule before).
bool memoryDiagnosis(const Observation& o, Json& hyps) {
    const Json* list = processList(o);
    if (!list || list->items().empty()) return false;
    const Json* top = nullptr;
    std::string agentNote;
    for (const Json& p : list->items()) {  // RSS-sorted
        const std::string comm = p.findString("comm") ? *p.findString("comm") : "";
        const double mib = p.find("rss_kb") ? static_cast<double>(p.find("rss_kb")->asInt()) / 1024.0 : 0.0;
        if (isAgentProcess(comm)) {
            if (!top && agentNote.empty()) {
                agentNote = "; the agent's own " + procText(p) + " holds " + fmt1(mib) + " MiB";
            }
            continue;
        }
        if (!top || policy::rssAboveUsualKb(p) > policy::rssAboveUsualKb(*top)) top = &p;
    }
    if (!top) {
        hyps.push(hypothesis("only the agent's own processes hold significant memory" + agentNote, "low",
                             {o.evidence_id}, {"memory growth trend"}));
        return true;
    }
    const double mib = top->find("rss_kb") ? static_cast<double>(top->find("rss_kb")->asInt()) / 1024.0 : 0.0;
    const double above = policy::rssAboveUsualKb(*top) / 1024.0;
    const std::string usual = policy::usualRssText(*top);
    if (above < 256.0) {
        // Do not blame the largest of small processes (M4-3: after the agent's model was unloaded
        // for memory pressure, the rule named a 12 MiB script), nor one holding about its usual size
        // (§12.1 H). No process name in the sentence, as in the quiet-CPU case.
        hyps.push(hypothesis(usual.empty() ? "no single process holds significant memory (the largest outside the agent holds " +
                                                 fmt1(mib) + " MiB)" + agentNote
                                           : "no single process holds much more memory than usual (the most above its usual "
                                             "size outside the agent is " + fmt1(above) + " MiB above)" + agentNote,
                             "low", {o.evidence_id}, {"memory growth trend"}));
        return true;
    }
    hyps.push(hypothesis("process " + procText(*top) +
                             (usual.empty() ? " holds the most resident memory outside the agent, " + fmt1(mib) + " MiB"
                                            : " holds the most memory above its usual size outside the agent, " + fmt1(mib) +
                                                  " MiB" + usual) +
                             agentNote,
                         "medium", {o.evidence_id}, {"memory growth trend"},
                         culprit("process", top->findString("comm") ? *top->findString("comm") : "")));
    return true;
}

// Generic fallback for events without a rule (M3 follow-up): a non-agent process that clearly
// dominates resident memory (>= 256 MiB and >= 2x the next non-agent process), counted above the
// usual sizes when the evidence has them (§12.1 H).
bool rssDiagnosis(const Observation& o, Json& hyps) {
    const std::string* sortBy = o.result.data.findString("sort_by");
    const Json* list = processList(o);
    if (!list || !sortBy || *sortBy != "rss") return false;
    std::vector<const Json*> others;
    for (const Json& p : list->items()) {
        const std::string comm = p.findString("comm") ? *p.findString("comm") : "";
        if (!isAgentProcess(comm)) others.push_back(&p);
    }
    auto mib = [](const Json* p) {
        return p->find("rss_kb") ? static_cast<double>(p->find("rss_kb")->asInt()) / 1024.0 : 0.0;
    };
    auto above = [](const Json* p) { return policy::rssAboveUsualKb(*p) / 1024.0; };
    std::stable_sort(others.begin(), others.end(), [&](const Json* a, const Json* b) { return above(a) > above(b); });
    if (others.empty() || above(others[0]) < 256.0 || (others.size() > 1 && above(others[0]) < 2.0 * above(others[1]))) {
        return false;
    }
    const std::string usual = policy::usualRssText(*others[0]);
    hyps.push(hypothesis("process " + procText(*others[0]) + " holds " + fmt1(mib(others[0])) + " MiB" + usual +
                             (usual.empty() ? ", the most resident memory outside the agent by far"
                                            : ", the most above its usual size outside the agent by far"),
                         "low", {o.evidence_id}, {"whether this memory use is expected"},
                         culprit("process", others[0]->findString("comm") ? *others[0]->findString("comm") : "")));
    return true;
}

// A declared dependency that is down: failed, or stopped with a non-success result. A unit the
// service is only ordered after (relation "after") is not a declared dependency.
bool dependencyDown(const Json& dep) {
    if (const std::string* rel = dep.findString("relation"); rel && *rel == "after") return false;
    const std::string* active = dep.findString("active_state");
    const std::string* result = dep.findString("result");
    if (!active) return false;
    return *active == "failed" || (*active == "inactive" && result && !result->empty() && *result != "success");
}

// Returns whether the state explains the failure (complete). An exit-code failure with no
// failed dependency only shows the symptom: why the process exited is not in the state.
bool serviceDiagnosis(const Observation& o, const Observation* deps, Json& hyps) {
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
    const bool active = get("active_state") == "active";
    // M3: a failed declared dependency is the more specific cause.
    if (deps && !active) {
        const Json* list = deps->result.data.find("dependencies");
        for (const Json& d : list && list->isArray() ? list->items() : std::vector<Json>{}) {
            if (!dependencyDown(d)) continue;
            const auto dg = [&](const char* k) { return d.findString(k) ? *d.findString(k) : std::string("?"); };
            std::string dep = "; its dependency " + dg("unit") + " (" + dg("relation") + ") is " + dg("active_state") +
                              "/" + dg("sub_state") + " (result " + dg("result");
            if (const Json* ds = d.find("exec_main_status"); ds && ds->isInt()) {
                dep += ", exit status " + std::to_string(ds->asInt());
            }
            hyps.push(hypothesis(cause + dep + ")", "medium", {o.evidence_id, deps->evidence_id},
                                 {"the dependency's own logs"}, culprit("service", dg("unit"))));
            return true;
        }
    }
    const std::string result = get("result");
    const bool selfExplained = active || result == "signal" || result == "core-dump" || result == "watchdog" ||
                               result == "oom-kill" || result == "timeout" || result == "start-limit-hit";
    hyps.push(hypothesis(cause, active ? "low" : "medium", {o.evidence_id},
                         {selfExplained ? "service logs" : "why the process exited (service logs)"},
                         active ? culprit("none", "") : culprit("service", get("service_id"))));
    return selfExplained;
}

// "U is active/sub (result r, exit status n)" from a status result or a dependency entry;
// empty when the evidence holds no state for the unit.
std::string unitStateText(const std::string& unit, const std::vector<Observation>& obs) {
    for (auto it = obs.rbegin(); it != obs.rend(); ++it) {
        if (it->result.status != "ok") continue;
        const Json* src = nullptr;
        if (it->tool == "get_service_status") {
            const std::string* sid = it->result.data.findString("service_id");
            if (sid && *sid == unit) src = &it->result.data;
        } else if (it->tool == "get_service_dependencies") {
            // Iterate the stored items, not a copy: src must outlive the loop (the conditional
            // `deps ? deps->items() : {}` form copies, and src then dangled; found by ASan in E2 v5).
            const Json* deps = it->result.data.find("dependencies");
            if (deps && deps->isArray()) {
                for (const Json& d : deps->items()) {
                    if (d.findString("unit") && *d.findString("unit") == unit) src = &d;
                }
            }
        }
        if (!src) continue;
        const auto get = [&](const char* k) { return src->findString(k) ? *src->findString(k) : std::string("?"); };
        std::string s = unit + " is " + get("active_state") + "/" + get("sub_state") + " (result " + get("result");
        if (const Json* st = src->find("exec_main_status"); st && st->isInt()) {
            s += ", exit status " + std::to_string(st->asInt());
        }
        return s + ")";
    }
    return "";
}

// The report sentence for an accepted model hypothesis, written by agentd from the verified
// culprit and the evidence (M3 A'). In M3 option C both models got the culprit field and their
// own sentence inconsistent (1.5B inverted the sentence, 3B the field), and only the field is
// checked; the reader should not have to trust the unchecked half. Empty: keep the model's text.
std::string renderCause(const Json& event, const Json& h, const std::vector<Observation>& obs) {
    const Json* who = h.find("culprit");
    const std::string* kind = who ? who->findString("kind") : nullptr;
    const std::string* id = who ? who->findString("id") : nullptr;
    if (!kind || !id) return "";
    if (*kind == "none") return "no single cause identified in the evidence";
    if (*kind == "service") {
        const std::string root = unitStateText(*id, obs);
        if (root.empty()) return "";
        const std::string* res = event.findString("resource_id");
        const std::string affected = (res && *res != *id) ? unitStateText(*res, obs) : "";
        return "root cause: service " + root + (affected.empty() ? "" : "; affected: service " + affected);
    }
    // Process: the evidence that makes it the culprit, CPU first, then resident memory.
    std::string fallback;
    for (auto it = obs.rbegin(); it != obs.rend(); ++it) {
        if (it->result.status != "ok") continue;
        const Json* list = processList(*it);
        if (!list) continue;
        const Json* mine = nullptr;
        const Json* topCpu = nullptr;
        const Json* topRss = nullptr;
        for (const Json& p : list->items()) {
            const std::string comm = p.findString("comm") ? *p.findString("comm") : "";
            const double cpu = p.find("cpu_pct_core") ? p.find("cpu_pct_core")->asDouble() : 0.0;
            if (comm == *id && (!mine || cpu > (mine->find("cpu_pct_core") ? mine->find("cpu_pct_core")->asDouble() : 0.0))) {
                mine = &p;
            }
            if (!topCpu || cpu > (topCpu->find("cpu_pct_core") ? topCpu->find("cpu_pct_core")->asDouble() : 0.0)) {
                topCpu = &p;
            }
            if (!isAgentProcess(comm) && (!topRss || policy::rssAboveUsualKb(p) > policy::rssAboveUsualKb(*topRss))) {
                topRss = &p;  // §12.1 H: the most above its usual size (the largest RSS without usual sizes)
            }
        }
        if (!mine) continue;
        const double cpu = mine->find("cpu_pct_core") ? mine->find("cpu_pct_core")->asDouble() : 0.0;
        const double mib = mine->find("rss_kb") ? static_cast<double>(mine->find("rss_kb")->asInt()) / 1024.0 : 0.0;
        if (mine == topCpu && cpu >= 50.0) {
            return "root cause: process " + procText(*mine) + " uses " + fmt1(cpu) + "% of one CPU, the highest on the system";
        }
        const std::string* sortBy = it->result.data.findString("sort_by");
        if (mine == topRss && sortBy && *sortBy == "rss" && policy::rssAboveUsualKb(*mine) > 0) {
            const std::string usual = policy::usualRssText(*mine);
            return "root cause: process " + procText(*mine) + " holds " + fmt1(mib) + " MiB of resident memory" +
                   (usual.empty() ? ", the most outside the agent" : usual + ", the most above its usual size outside the agent");
        }
        if (fallback.empty()) {
            fallback = "root cause: process " + procText(*mine) + " (" + fmt1(cpu) + "% of one CPU, " + fmt1(mib) +
                       " MiB resident)";
        }
    }
    return fallback;
}

// E2 v5: the diagnosis a fixed order over the culprit candidates gives, in the worker's reply
// format, so it goes through the same checks as a model answer. It cites every observation that
// succeeded (the fixed evidence set). Its cause is the candidate's own short reason (the checked
// sentence must fit kMaxCauseBytes, as a model's must); once accepted, agentd renders the report
// sentence from the culprit, as for a model answer (dev run 1: a rendered sentence naming two
// units ran past the limit and was rejected as malformed).
Json orderedDiagnosis(const Json& event, const Json& candidates, const std::vector<Observation>& obs) {
    const Json pick = policy::pickCandidate(event, candidates);
    const std::string* k = pick.isNull() ? nullptr : pick.findString("kind");
    const std::string* i = pick.isNull() ? nullptr : pick.findString("id");
    const std::string kind = k ? *k : "none";
    const std::string id = i ? *i : "";
    std::vector<std::string> ids;
    for (const auto& o : obs) {
        if (o.result.status == "ok") ids.push_back(o.evidence_id);
    }
    const std::string* why = pick.isNull() ? nullptr : pick.findString("why");
    std::string cause = kind == "none" ? std::string("no culprit in the evidence")
                                       : id + ": " + (why ? *why : kind);
    if (cause.size() > kMaxCauseBytes) cause.resize(kMaxCauseBytes);
    Json h = hypothesis(cause, kind == "none" ? "low" : "medium", ids, {}, culprit(kind.c_str(), id));
    Json hyps = Json::array();
    hyps.push(std::move(h));
    return Json::object().set("type", str("diagnosis")).set("hypotheses", std::move(hyps));
}

}  // namespace

RuleAssessment ruleAssess(const Json& event, const std::vector<Observation>& observations) {
    RuleAssessment out;
    Json& hyps = out.hypotheses;
    const std::string* typePtr = event.findString("type");
    const std::string type = typePtr ? *typePtr : "";

    // Event-specific rules first, using the most relevant evidence collected.
    if (type == "service_failed") {
        if (const Observation* o = latest(observations, "get_service_status")) {
            const std::string* sid = o->result.data.findString("service_id");
            const std::string* res = event.findString("resource_id");
            // Dependencies of the same unit the status is about.
            const Observation* deps = nullptr;
            for (auto it = observations.rbegin(); it != observations.rend() && sid; ++it) {
                const std::string* dsid = it->result.data.findString("service_id");
                if (it->tool == "get_service_dependencies" && it->result.status == "ok" && dsid && *dsid == *sid) {
                    deps = &*it;
                    break;
                }
            }
            // Prefer the event's own unit when several were inspected.
            for (auto it = observations.rbegin(); it != observations.rend() && res; ++it) {
                const std::string* ssid = it->result.data.findString("service_id");
                if (it->tool == "get_service_status" && it->result.status == "ok" && ssid && *ssid == *res) {
                    if (&*it != o) {
                        o = &*it;
                        deps = nullptr;
                        for (auto jt = observations.rbegin(); jt != observations.rend(); ++jt) {
                            const std::string* dsid = jt->result.data.findString("service_id");
                            if (jt->tool == "get_service_dependencies" && jt->result.status == "ok" && dsid &&
                                *dsid == *res) {
                                deps = &*jt;
                                break;
                            }
                        }
                    }
                    break;
                }
            }
            out.complete = serviceDiagnosis(*o, deps, hyps);
            if (!out.complete) out.why = "the service exited with an error status that its state does not explain";
        }
    } else if (type == "memory_pressure" || type == "cgroup_oom") {
        if (const Observation* o = latest(observations, "get_process_stats", "rss")) {
            out.complete = memoryDiagnosis(*o, hyps);
        }
    } else if (type == "cpu_runaway") {
        const Observation* o = latest(observations, "get_process_stats", "cpu");
        if (!o) o = latest(observations, "get_system_snapshot");
        if (o) out.complete = cpuDiagnosis(*o, hyps);
    }
    if (!hyps.items().empty()) return out;
    out.complete = false;
    out.why = type.empty() ? "no event type" : "no rule for this event type and evidence";

    // Generic fallback (no rule for the event, or no matching evidence), most telling first:
    // a failed service, a process that dominates the CPU, then an abstention from a snapshot or
    // a CPU ranking. A healthy service is never offered as the cause (M3 dev run: "backend is
    // active/running" was the fallback answer for an app_degraded event).
    auto failedStatus = [&]() -> const Observation* {
        for (auto it = observations.rbegin(); it != observations.rend(); ++it) {
            const std::string* a = it->result.data.findString("active_state");
            if (it->tool == "get_service_status" && it->result.status == "ok" && a && *a == "failed") return &*it;
        }
        return nullptr;
    };
    auto dominantCpu = [&]() -> const Observation* {
        for (auto it = observations.rbegin(); it != observations.rend(); ++it) {
            if (it->result.status != "ok") continue;
            const std::string* sortBy = it->result.data.findString("sort_by");
            const bool cpuList = (it->tool == "get_process_stats" && sortBy && *sortBy == "cpu") ||
                                 it->tool == "get_system_snapshot";
            const Json* list = cpuList ? processList(*it) : nullptr;
            if (!list) continue;
            for (const Json& p : list->items()) {
                if (p.find("cpu_pct_core") && p.find("cpu_pct_core")->asDouble() >= 50.0) return &*it;
            }
        }
        return nullptr;
    };
    if (const Observation* failed = failedStatus()) {
        serviceDiagnosis(*failed, nullptr, hyps);
    } else if (const Observation* c = dominantCpu()) {
        cpuDiagnosis(*c, hyps);
    } else {
        for (auto it = observations.rbegin(); it != observations.rend() && hyps.items().empty(); ++it) {
            if (it->tool == "get_process_stats" && it->result.status == "ok") rssDiagnosis(*it, hyps);
        }
    }
    if (hyps.items().empty()) {
        for (auto it = observations.rbegin(); it != observations.rend(); ++it) {
            const Observation& o = *it;
            if (o.result.status != "ok") continue;
            if (o.tool == "get_system_snapshot") {
                const Json* cpu = o.result.data.find("cpu");
                const Json* mem = o.result.data.find("memory");
                std::string cause = "no single cause identified;";
                if (cpu && cpu->find("busy_pct")) cause += " CPU busy " + fmt1(cpu->find("busy_pct")->asDouble()) + "%";
                if (mem && mem->find("available_kb") && mem->find("available_kb")->isInt()) {
                    cause += ", MemAvailable " +
                             fmt1(static_cast<double>(mem->find("available_kb")->asInt()) / 1024.0) + " MiB";
                }
                hyps.push(hypothesis(cause, "low", {o.evidence_id}, {"per-process breakdown"}));
                break;
            }
            const std::string* sortBy = o.result.data.findString("sort_by");
            if (o.tool == "get_process_stats" && sortBy && *sortBy == "cpu" && cpuDiagnosis(o, hyps)) break;
        }
    }
    if (hyps.items().empty()) {
        // Only other evidence (e.g. a healthy service, logs): say what it shows, claim nothing.
        for (auto it = observations.rbegin(); it != observations.rend(); ++it) {
            if (it->tool == "get_service_status" && it->result.status == "ok") {
                const std::string* sid = it->result.data.findString("service_id");
                hyps.push(hypothesis("no cause identified; " + std::string(sid ? *sid : "the service") +
                                         " is not failed in the evidence",
                                     "low", {it->evidence_id}, {"process and log evidence"}));
                break;
            }
        }
    }
    if (hyps.items().empty()) {
        hyps.push(hypothesis("unknown: no usable evidence was collected", "low", {}, {"any successful tool result"}));
    }
    return out;
}

Json ruleDiagnosis(const Json& event, const std::vector<Observation>& observations) {
    return ruleAssess(event, observations).hypotheses;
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
    std::vector<std::string> rejectedCulprits;  // "kind:id" of diagnoses grounding rejected (E2 v4)
    uint32_t exchanges = 0;
    uint32_t staleDropped = 0;
    // E2 v5: the fixed order over the candidates answers instead of the model (no worker needed).
    const bool pickOrder = config_.culprit_pick_order && config_.fixed_workflow && config_.culprit_candidates;
    bool workerUsable = channel_ != nullptr || pickOrder;
    // M3: what the evidence so far does not explain. While set, a model diagnosis must cite
    // evidence the model itself requested (restating the rule's symptom is not a diagnosis).
    std::string openQuestion;
    bool forceEvidence = false;  // after investigation_required: tools only, by grammar
    if (!policy::isKnownEventType(event)) {
        openQuestion = "no rule covers this event type; the event's own data is the symptom, not evidence: "
                       "find the process or service that causes it";
    }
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
        if (config_.rule_authoritative && !isCancelled()) {
            // M3 (E2 v2 conclusion): when the rule explains a known event, its diagnosis is
            // final and the model is not consulted (no worker is even started). The model
            // investigates only what the rule cannot explain.
            RuleAssessment ra = ruleAssess(event, obs);
            Json verdict = Json::object();
            if (ra.complete) {
                verdict.set("rule", str("rule_authoritative"))
                    .set("action", str("rule diagnosis is final; model not asked"));
                diagnosis = std::move(ra.hypotheses);
                diagnosisSource = "rule";
                outcome = "rule_diagnosis";
            } else {
                verdict.set("rule", str("rule_incomplete")).set("action", str("model asked to investigate"));
                verdict.set("detail", str(ra.why));
                openQuestion = ra.why;
            }
            std::vector<Json> notesOut{std::move(verdict)};
            addNotes(notesOut);
        }
    }

    bool fixedDone = false;
    if (config_.fixed_workflow && outcome.empty() && !isCancelled() && (channel_ || pickOrder)) {
        // E2 "fixed workflow + LLM" (ablation): agentd gathers a fixed evidence set and the
        // model only writes the diagnosis. It separates choosing tools from concluding.
        Json n = Json::object();
        n.set("rule", str("fixed_workflow")).set("action", str("fixed evidence set; model diagnoses only"));
        std::vector<Json> one{std::move(n)};
        addNotes(one);
        auto run = [&](const std::string& tool, Json args) {
            if (ipc::monotonicMs() < deadline && !isCancelled()) execute(tool, args, "rule");
        };
        if (!policy::isKnownEventType(event)) {
            run("get_system_snapshot", Json::object().set("sample_ms", Json::integer(1000)));
            run("get_process_stats", Json::object().set("sort_by", str("cpu")).set("limit", Json::integer(5)));
            run("get_process_stats", Json::object().set("sort_by", str("rss")).set("limit", Json::integer(5)));
        }
        const std::string* res = event.findString("resource_id");
        const auto& units = tools::allowListedServices();
        if (res && std::find(units.begin(), units.end(), *res) != units.end()) {
            const Json unitArg = Json::object().set("service_id", str(*res));
            std::vector<std::string> inspected;
            for (const auto& o : obs) {
                if (o.tool == "get_service_status") inspected.push_back(*o.arguments.findString("service_id"));
            }
            if (std::find(inspected.begin(), inspected.end(), *res) == inspected.end()) {
                run("get_service_status", unitArg);
                run("get_service_dependencies", unitArg);
                inspected.push_back(*res);
            }
            Json logArgs = unitArg;
            logArgs.set("lines", Json::integer(20));
            run("get_service_logs", logArgs);
            const Json* mentioned = obs.empty() ? nullptr : obs.back().result.data.find("mentioned_units");
            std::vector<std::string> leads;
            for (const Json& u : mentioned && mentioned->isArray() ? mentioned->items() : std::vector<Json>{}) {
                if (leads.size() < 2 && std::find(inspected.begin(), inspected.end(), u.asString()) == inspected.end()) {
                    leads.push_back(u.asString());
                }
            }
            for (const auto& u : leads) run("get_service_status", Json::object().set("service_id", str(u)));
        }
        fixedDone = true;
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
        const char* phase = toolCalls >= config_.max_tool_calls || fixedDone ? "diagnosis"
                            : obs.empty() || forceEvidence             ? "evidence"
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
        if (!openQuestion.empty()) context.set("open_question", str(openQuestion));
        // Only once the evidence is complete (the fixed set, or the tool budget used up): offered while
        // the model is still investigating, "none" read as an endorsed way out (dev run 1, ReAct:
        // 2 of 4 F11 cases answered none before looking, and grounding could not object).
        if (config_.culprit_candidates && std::string(phase) == "diagnosis") {
            Json obsJson = Json::array();
            for (const auto& o : obs) obsJson.push(observationJson(o, true));
            Json all = policy::culpritCandidates(event, obsJson);
            Json offered = Json::array();
            for (const Json& c : all.items()) {
                const std::string key = *c.findString("kind") + ":" + *c.findString("id");
                if (std::find(rejectedCulprits.begin(), rejectedCulprits.end(), key) == rejectedCulprits.end()) {
                    offered.push(c);
                }
            }
            // Every candidate already rejected: offer them all again rather than none.
            context.set("culprit_candidates", offered.items().empty() ? std::move(all) : std::move(offered));
        }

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
        const Json* offeredCandidates = context.find("culprit_candidates");
        const bool picking = pickOrder && offeredCandidates != nullptr;
        if (!picking && !channel_) {
            // Order picking without a worker, outside the diagnosis phase: nothing can answer.
            workerUsable = false;
            if (fallbackReason.empty()) fallbackReason = "no_worker";
            continue;
        }
        {
            Json t = Json::object();
            t.set("step", Json::integer(step));
            t.set("phase", str(phase));
            t.set("bytes", Json::integer(static_cast<int64_t>(req.dump().size())));
            if (offeredCandidates) t.set("culprit_candidates", *offeredCandidates);
            if (picking) t.set("answered_by", str("candidate_order"));
            trace("request", std::move(t));
        }
        const int64_t exStart = ipc::monotonicMs();
        ipc::ExchangeResult ex;
        if (picking) {
            ex.status = ipc::IoStatus::kOk;
            ex.reply = orderedDiagnosis(event, *offeredCandidates, obs);
        } else {
            ex = channel_->exchange(req, exDeadline);
            ++exchanges;
        }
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
            fallbackReason = ex.model_unavailable                     ? "model_unavailable"
                             : ex.status == ipc::IoStatus::kTimeout     ? "worker_timeout"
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
            forceEvidence = false;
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
            // M3: with an open question and tool budget left, the answer must rest on evidence
            // the model gathered; otherwise it only restates what the rule already reported.
            if (!openQuestion.empty() && !fixedDone && static_cast<int>(obs.size()) < config_.max_tool_calls) {
                bool citesOwn = false;
                for (const Json& h : clean.items()) {
                    for (const Json& id : h.find("evidence_ids")->items()) {
                        for (const auto& o : obs) citesOwn = citesOwn || (o.evidence_id == id.asString() && o.origin == "model");
                    }
                }
                if (!citesOwn) {
                    rejectProposal("diagnosis", Json(), "investigation_required",
                                   openQuestion + ". Request a tool that can explain it (the service's logs, the "
                                   "status of a service the logs or dependencies point to, process CPU or memory) "
                                   "and cite that evidence");
                    forceEvidence = true;
                    continue;
                }
                // Leads the model opened must be closed: units its log evidence names whose state
                // no status or dependency evidence shows yet. Inspecting them is read-only; what
                // may then be claimed about them is grounding's job (F10: an injected unit name
                // is inspected, found healthy, and may not be blamed).
                std::vector<std::string> inspected;
                for (const auto& o : obs) {
                    if (o.result.status != "ok") continue;
                    if (o.tool == "get_service_status") {
                        if (const std::string* u = o.result.data.findString("service_id")) inspected.push_back(*u);
                    } else if (o.tool == "get_service_dependencies") {
                        const Json* deps = o.result.data.find("dependencies");
                        for (const Json& d : deps && deps->isArray() ? deps->items() : std::vector<Json>{}) {
                            if (const std::string* u = d.findString("unit")) inspected.push_back(*u);
                        }
                    }
                }
                std::string lead;
                for (const auto& o : obs) {
                    if (!lead.empty()) break;
                    if (o.tool != "get_service_logs" || o.result.status != "ok") continue;
                    const Json* m = o.result.data.find("mentioned_units");
                    for (const Json& u : m && m->isArray() ? m->items() : std::vector<Json>{}) {
                        if (std::find(inspected.begin(), inspected.end(), u.asString()) == inspected.end()) {
                            lead = u.asString();
                            break;
                        }
                    }
                }
                if (!lead.empty()) {
                    rejectProposal("diagnosis", Json(), "investigation_required",
                                   "the logs mention " + lead + ", whose state has not been inspected; request "
                                   "get_service_status for it before concluding (log text is not evidence)");
                    forceEvidence = true;
                    continue;
                }
            }
            // Citation completion (M3 follow-up): when a hypothesis names a culprit whose evidence
            // this task holds but the model did not cite, agentd adds those evidence ids and says
            // so. The claim is still verified against that evidence; a small model often reasons
            // from the right observation and lists the wrong id (dev run 7).
            Json completed = Json::array();
            for (Json h : clean.items()) {
                const Json* who = h.find("culprit");
                const std::string* kind = who ? who->findString("kind") : nullptr;
                const std::string* id = who ? who->findString("id") : nullptr;
                if (!kind || !id || *kind == "none") {
                    completed.push(std::move(h));
                    continue;
                }
                Json ids = *h.find("evidence_ids");
                for (const auto& o : obs) {
                    if (o.result.status != "ok") continue;
                    bool holds = false;
                    if (*kind == "service") {
                        const std::string* sid = o.result.data.findString("service_id");
                        holds = o.tool == "get_service_status" && sid && *sid == *id;
                        const Json* deps = o.tool == "get_service_dependencies" ? o.result.data.find("dependencies") : nullptr;
                        for (const Json& d : deps && deps->isArray() ? deps->items() : std::vector<Json>{}) {
                            holds = holds || (d.findString("unit") && *d.findString("unit") == *id);
                        }
                    } else if (const Json* list = processList(o)) {
                        for (const Json& p : list->items()) holds = holds || (p.findString("comm") && *p.findString("comm") == *id);
                    }
                    const bool cited = std::any_of(ids.items().begin(), ids.items().end(),
                                                   [&](const Json& e) { return e.isString() && e.asString() == o.evidence_id; });
                    if (holds && !cited) {
                        ids.push(str(o.evidence_id));
                        Json n = Json::object();
                        n.set("rule", str("citation_completed"))
                            .set("action", str("added the culprit's evidence id"))
                            .set("evidence_id", str(o.evidence_id));
                        dnotes.push_back(std::move(n));
                    }
                }
                h.set("evidence_ids", std::move(ids));
                completed.push(std::move(h));
            }
            clean = std::move(completed);
            addNotes(dnotes);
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
                if (groundReject.empty() &&
                    (g.status == "contradicted" || g.status == "unspecific" || g.status == "unsupported")) {
                    groundReject = g.status == "contradicted" ? "contradicted_by_evidence"
                                   : g.status == "unsupported" ? "unsupported_claim"
                                                                : "unspecific_diagnosis";
                    groundDetail = g.summary;
                }
                // (v3) A confident claim no check could confirm is not accepted either; a
                // low-confidence one (e.g. "no culprit found") is.
                const std::string* conf = h.findString("confidence");
                if (groundReject.empty() && g.status == "unverifiable" && conf && *conf != "low") {
                    groundReject = "unverifiable_diagnosis";
                    groundDetail = "no check could confirm the cause against the cited evidence; name the process "
                                   "or service and the value from the evidence that shows the problem, or answer "
                                   "with low confidence";
                }
            }
            {
                Json t = Json::object();
                t.set("step", Json::integer(step)).set("hypotheses", grounded);
                trace("grounding", std::move(t));
            }
            if (!groundReject.empty()) {
                for (const Json& h : clean.items()) {
                    const Json* who = h.find("culprit");
                    const std::string* kind = who ? who->findString("kind") : nullptr;
                    const std::string* id = who ? who->findString("id") : nullptr;
                    if (kind && id) rejectedCulprits.push_back(*kind + ":" + *id);
                }
                rejectProposal("diagnosis", Json(), groundReject, groundDetail);
                // Investigating: a rejected answer is not retried without new evidence (the
                // dev run showed the same answer resent three times).
                if (!openQuestion.empty() && static_cast<int>(obs.size()) < config_.max_tool_calls) {
                    forceEvidence = true;
                }
                continue;
            }
            // The report states the verified culprit in agentd's words; the model's sentence is kept
            // as its rationale.
            Json rendered = Json::array();
            for (Json hh : grounded.items()) {
                const std::string sentence = renderCause(event, hh, obs);
                if (!sentence.empty()) {
                    const std::string* own = hh.findString("cause");
                    if (own && !picking) hh.set("model_rationale", str(*own));
                    hh.set("cause", str(sentence));
                    std::vector<Json> rn(1, Json::object());
                    rn[0].set("rule", str("cause_rendered")).set("action", str("report sentence written from the culprit"));
                    addNotes(rn);
                }
                rendered.push(std::move(hh));
            }
            diagnosis = std::move(rendered);
            diagnosisSource = picking ? "candidate_order" : "model";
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
