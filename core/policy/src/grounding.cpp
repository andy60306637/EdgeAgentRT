#include "edgeagent/policy/grounding.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>

#include "edgeagent/tools/registry.hpp"

namespace edgeagent::policy {

namespace {

constexpr double kDominantCpuPct = 50.0;   // a process at >= 50 % of a core "explains" a CPU event
constexpr double kIdleCpuPct = 10.0;       // naming a process below this as the CPU cause contradicts evidence
constexpr double kMinorRssShare = 0.10;    // naming a process with < 10 % of the top RSS as the memory cause

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool isWordChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.';
}

// Whole-word (or quoted) occurrence of `name` in `text`. Names shorter than 3
// characters only count when quoted, to avoid matching ordinary words.
bool mentions(const std::string& text, const std::string& name) {
    if (name.empty()) return false;
    for (const char* q : {"'", "\"", "`"}) {
        if (text.find(std::string(q) + name + q) != std::string::npos) return true;
    }
    if (name.size() < 3) return false;
    size_t pos = 0;
    while ((pos = text.find(name, pos)) != std::string::npos) {
        const bool left = pos == 0 || !isWordChar(text[pos - 1]);
        const size_t end = pos + name.size();
        const bool right = end >= text.size() || !isWordChar(text[end]);
        if (left && right) return true;
        pos = end;
    }
    return false;
}

// Position of the first whole-word (or quoted) occurrence of `name`, or npos.
size_t firstMention(const std::string& text, const std::string& name) {
    size_t best = std::string::npos;
    if (name.empty()) return best;
    for (const char* q : {"'", "\"", "`"}) {
        const size_t p = text.find(std::string(q) + name + q);
        if (p != std::string::npos) best = std::min(best, p);
    }
    if (name.size() < 3) return best;
    size_t pos = 0;
    while ((pos = text.find(name, pos)) != std::string::npos) {
        const bool left = pos == 0 || !isWordChar(text[pos - 1]);
        const size_t end = pos + name.size();
        const bool right = end >= text.size() || !isWordChar(text[end]);
        if (left && right) return std::min(best, pos);
        pos = end;
    }
    return best;
}

// The agent's own processes (v3): reported, never the culprit of a resource event while
// another process is in the evidence (E2 v2: the model blamed llama-server for a demo leak).
bool isAgentProcess(const std::string& comm) { return comm == "llama-server" || comm == "agentd"; }

// Names in single quotes, double quotes or backticks (how models and the rule
// baseline name processes): "process 'systemd' (pid 1)".
std::vector<std::string> quotedNames(const std::string& text) {
    std::vector<std::string> out;
    for (char q : {'\'', '"', '`'}) {
        size_t pos = 0;
        while ((pos = text.find(q, pos)) != std::string::npos) {
            const size_t end = text.find(q, pos + 1);
            if (end == std::string::npos) break;
            const std::string name = text.substr(pos + 1, end - pos - 1);
            if (!name.empty() && name.size() <= 32 && name.find(' ') == std::string::npos) out.push_back(name);
            pos = end + 1;
        }
    }
    return out;
}

// Percentages stated in the text ("97.5%", "100 %"), skipping configured values
// such as "a threshold of 85%" (those come from configuration, not evidence).
std::vector<double> percentagesIn(const std::string& textLower) {
    std::vector<double> out;
    for (size_t i = 0; i < textLower.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(textLower[i]))) continue;
        if (i > 0 && (std::isdigit(static_cast<unsigned char>(textLower[i - 1])) || textLower[i - 1] == '.')) continue;
        size_t j = i;
        while (j < textLower.size() && (std::isdigit(static_cast<unsigned char>(textLower[j])) || textLower[j] == '.')) ++j;
        size_t k = j;
        while (k < textLower.size() && textLower[k] == ' ') ++k;
        if (k < textLower.size() && textLower[k] == '%') {
            const size_t from = i >= 24 ? i - 24 : 0;
            if (textLower.substr(from, i - from).find("threshold") == std::string::npos) {
                out.push_back(std::atof(textLower.substr(i, j - i).c_str()));
            }
        }
        i = j;
    }
    return out;
}

std::vector<long long> pidsIn(const std::string& textLower) {
    std::vector<long long> out;
    size_t pos = 0;
    while ((pos = textLower.find("pid", pos)) != std::string::npos) {
        size_t i = pos + 3;
        while (i < textLower.size() && (textLower[i] == ' ' || textLower[i] == '=' || textLower[i] == ':' ||
                                        textLower[i] == '#')) {
            ++i;
        }
        size_t j = i;
        while (j < textLower.size() && std::isdigit(static_cast<unsigned char>(textLower[j]))) ++j;
        if (j > i && j - i < 10) out.push_back(std::stoll(textLower.substr(i, j - i)));
        pos = i;
    }
    return out;
}

bool containsAny(const std::string& textLower, std::initializer_list<const char*> words) {
    return std::any_of(words.begin(), words.end(), [&](const char* w) { return textLower.find(w) != std::string::npos; });
}

struct Proc {
    long long pid = -1;
    std::string comm;
    double cpu = 0;
    double rssKb = 0;
    double aboveKb = 0;     // rssAboveUsualKb: the RSS when the evidence has no usual size
    std::string usualText;  // usualRssText
};

// Process list of one observation: get_process_stats -> data.processes,
// get_system_snapshot -> data.processes.top.
std::vector<Proc> processesOf(const Json& obs) {
    std::vector<Proc> out;
    const Json* data = obs.find("data");
    if (!data) return out;
    const Json* list = data->find("processes");
    if (list && list->isObject()) list = list->find("top");
    if (!list || !list->isArray()) return out;
    for (const Json& p : list->items()) {
        Proc x;
        if (const Json* v = p.find("pid")) x.pid = v->isNumber() ? static_cast<long long>(v->asDouble()) : -1;
        if (const std::string* c = p.findString("comm")) x.comm = *c;
        if (const Json* v = p.find("cpu_pct_core")) x.cpu = v->isNumber() ? v->asDouble() : 0;
        if (const Json* v = p.find("rss_kb")) x.rssKb = v->isNumber() ? v->asDouble() : 0;
        x.aboveKb = rssAboveUsualKb(p);
        x.usualText = usualRssText(p);
        out.push_back(std::move(x));
    }
    return out;
}

void addCheck(GroundingResult& r, const char* check, const char* result, const std::string& detail) {
    Json c = Json::object();
    c.set("check", Json::string(check)).set("result", Json::string(result)).set("detail", Json::string(detail));
    r.checks.push(std::move(c));
    if (std::string(result) != "pass" && r.summary.empty()) r.summary = detail;
}

// The "why" of the process candidates; pickCandidate tells the kinds apart by it. A memory holder
// is kHolderWhy when the evidence has no usual sizes (as before §12.1 H), else kAboveUsualWhy.
const std::string kBusyWhy = "process at ";
const std::string kHolderWhy = "largest memory holder outside the agent, ";
const std::string kAboveUsualWhy = "most memory above its usual outside the agent, ";

const std::vector<std::string>& allowListedUnits() { return tools::allowListedServices(); }

// unit -> (active_state, sub_state) from service status and dependency evidence.
std::map<std::string, std::pair<std::string, std::string>> unitStatesOf(const std::vector<const Json*>& obs) {
    std::map<std::string, std::pair<std::string, std::string>> out;
    for (const Json* o : obs) {
        const std::string* tool = o->findString("tool");
        const std::string* st = o->findString("status");
        const Json* d = o->find("data");
        if (!tool || !d || !st || *st != "ok") continue;
        auto put = [&](const Json& j, const char* idKey) {
            const std::string* unit = j.findString(idKey);
            const std::string* active = j.findString("active_state");
            const std::string* sub = j.findString("sub_state");
            if (unit && active && !out.count(*unit)) out[*unit] = {*active, sub ? *sub : "?"};
        };
        if (*tool == "get_service_status") {
            put(*d, "service_id");
        } else if (*tool == "get_service_dependencies") {
            const Json* deps = d->find("dependencies");
            for (const Json& dep : deps && deps->isArray() ? deps->items() : std::vector<Json>{}) put(dep, "unit");
        }
    }
    return out;
}

std::string fmt1(double v) {
    char b[32];
    std::snprintf(b, sizeof(b), "%.1f", v);
    return b;
}

}  // namespace

GroundingResult groundHypothesis(const Json& event, const Json& hypothesis, const Json& observations) {
    GroundingResult r;
    const std::string* causePtr = hypothesis.findString("cause");
    const std::string cause = causePtr ? *causePtr : "";
    const std::string causeLower = lower(cause);
    std::set<std::string> cited;
    if (const Json* ids = hypothesis.find("evidence_ids")) {
        for (const Json& id : ids->items()) {
            if (id.isString()) cited.insert(id.asString());
        }
    }
    std::vector<const Json*> evidence;
    for (const Json& o : observations.items()) {
        const std::string* id = o.findString("evidence_id");
        const std::string* st = o.findString("status");
        if (id && cited.count(*id) && st && *st == "ok") evidence.push_back(&o);
    }
    const std::string* etype = event.findString("type");
    const bool cpuEvent = etype && *etype == "cpu_runaway";
    const bool memEvent = etype && (*etype == "memory_pressure" || *etype == "cgroup_oom");

    // Process evidence from the cited observations.
    std::vector<Proc> procs;
    bool sortedByRss = false;
    for (const Json* o : evidence) {
        auto ps = processesOf(*o);
        if (const Json* d = o->find("data")) {
            if (const std::string* s = d->findString("sort_by")) sortedByRss = sortedByRss || *s == "rss";
        }
        procs.insert(procs.end(), ps.begin(), ps.end());
    }

    // 1. PIDs named in the cause must appear in the cited evidence.
    for (long long pid : pidsIn(causeLower)) {
        const bool found = std::any_of(procs.begin(), procs.end(), [&](const Proc& p) { return p.pid == pid; });
        addCheck(r, "pid_in_evidence", found ? "pass" : "fail",
                 "pid " + std::to_string(pid) + (found ? " appears in the cited evidence"
                                                       : " does not appear in the cited evidence"));
    }

    // With a structured culprit (v4) the subject is explicit and checked exactly in step 5; the
    // keyword guesses at which process the sentence blames (2, 2b, 2c, names_service) are
    // skipped, since they misread mixed sentences (dev run 7: a correct CPU culprit rejected
    // because its sentence mentioned memory). Numbers and unit-state claims are still checked.
    const Json* structured = hypothesis.find("culprit");
    const bool hasCulprit = structured && structured->isObject();

    // 2/3. CPU or memory cause vs the process evidence.
    if (!procs.empty() && !hasCulprit) {
        std::vector<const Proc*> named;
        std::set<std::string> seen;
        for (const auto& p : procs) {
            if (!seen.count(p.comm) && mentions(cause, p.comm)) {
                named.push_back(&p);
                seen.insert(p.comm);
            }
        }
        const bool aboutCpu = cpuEvent || containsAny(causeLower, {"cpu", "load"});
        const bool aboutMem = memEvent || containsAny(causeLower, {"memory", "rss", "ram", "oom"});
        if (aboutCpu && !sortedByRss) {
            const Proc& top = *std::max_element(procs.begin(), procs.end(),
                                                [](const Proc& a, const Proc& b) { return a.cpu < b.cpu; });
            // A process named as the CPU cause must actually be busy, whether or not
            // the evidence has a dominant culprit (an idle board has none).
            for (const Proc* p : named) {
                // The comm may appear several times (e.g. 6x yes); use its busiest instance.
                double best = 0;
                for (const auto& q : procs) {
                    if (q.comm == p->comm) best = std::max(best, q.cpu);
                }
                const bool ok = best >= kIdleCpuPct;
                std::string detail = "'" + p->comm + "' is at " + fmt1(best) + "% of one CPU in the evidence";
                if (!ok) {
                    detail += top.cpu < kIdleCpuPct
                                  ? "; no process in the cited evidence is busy (highest " + fmt1(top.cpu) +
                                        "%), so the evidence does not confirm a CPU culprit"
                                  : " (highest: '" + top.comm + "' at " + fmt1(top.cpu) + "%)";
                }
                addCheck(r, "named_process_cpu", ok ? "pass" : "fail", detail);
            }
            // A quoted process name that is absent from a CPU-sorted top list uses less
            // than the last listed entry; if even that entry is idle, the claim is contradicted.
            const Proc& lowest = *std::min_element(procs.begin(), procs.end(),
                                                   [](const Proc& a, const Proc& b) { return a.cpu < b.cpu; });
            for (const std::string& q : quotedNames(cause)) {
                const bool listed = std::any_of(procs.begin(), procs.end(), [&](const Proc& p) { return p.comm == q; });
                if (!listed && lowest.cpu < kIdleCpuPct) {
                    addCheck(r, "named_process_cpu", "fail",
                             "'" + q + "' is not among the busiest processes in the evidence (the lowest listed is at " +
                                 fmt1(lowest.cpu) + "%; highest: '" + top.comm + "' at " + fmt1(top.cpu) + "%)");
                    named.push_back(&lowest);  // counts as naming a process, so not also "unspecific"
                }
            }
            if (named.empty() && top.cpu >= kDominantCpuPct) {
                addCheck(r, "names_cpu_culprit", "unspecific",
                         "the evidence shows '" + top.comm + "' (pid " + std::to_string(top.pid) + ") at " +
                             fmt1(top.cpu) + "% of one CPU, but the cause names no process from the evidence");
            }
        }
        if (aboutMem && sortedByRss) {
            // §12.1 H: by memory above the usual size (the RSS when the evidence has none)
            const Proc& top = *std::max_element(procs.begin(), procs.end(),
                                                [](const Proc& a, const Proc& b) { return a.aboveKb < b.aboveKb; });
            if (named.empty()) {
                addCheck(r, "names_memory_culprit", "unspecific",
                         "the evidence shows '" + top.comm + "' with the " +
                             (top.usualText.empty() ? "largest RSS" : "most memory above its usual size") + " (" +
                             fmt1(top.rssKb / 1024.0) + " MiB" + top.usualText +
                             "), but the cause names no process from the evidence");
            } else {
                for (const Proc* p : named) {
                    double best = 0;
                    for (const auto& q : procs) {
                        if (q.comm == p->comm) best = std::max(best, q.aboveKb);
                    }
                    const bool ok = top.aboveKb <= 0 || best >= kMinorRssShare * top.aboveKb;
                    const std::string what = top.usualText.empty() ? " MiB RSS" : " MiB above its usual size";
                    addCheck(r, "named_process_rss", ok ? "pass" : "fail",
                             "'" + p->comm + "' has " + fmt1(best / 1024.0) + what + " in the evidence" +
                                 (ok ? "" : ", while '" + top.comm + "' has " + fmt1(top.aboveKb / 1024.0) + what));
                }
            }
        }
    }

    // 2c. (v3) The process a cause names first is its subject; it must not be the agent's own
    // process while a non-agent process is in the cited evidence (any event type: the dev run
    // blamed agentd for an app_degraded event).
    if (!procs.empty() && !hasCulprit) {
        size_t firstPos = std::string::npos;
        const Proc* subject = nullptr;
        for (const auto& p : procs) {
            const size_t pos = firstMention(cause, p.comm);
            if (pos < firstPos) {
                firstPos = pos;
                subject = &p;
            }
        }
        const bool otherPresent =
            std::any_of(procs.begin(), procs.end(), [](const Proc& p) { return !isAgentProcess(p.comm); });
        if (subject && isAgentProcess(subject->comm) && otherPresent) {
            addCheck(r, "agent_process_cause", "fail",
                     "'" + subject->comm + "' is the agent's own process (inference/control plane), not the fault "
                     "being diagnosed; name the culprit among the other processes in the evidence");
        }
    }

    // 2b. (v2) A memory cause must rest on RSS-ranked evidence. A CPU-sorted snapshot cannot
    // show the largest memory holder; E2-lite accepted "memory pressure detected" this way.
    if ((memEvent || containsAny(causeLower, {"memory", "rss", "oom"})) && !sortedByRss && !hasCulprit) {
        bool named = false;
        for (const auto& p : procs) named = named || mentions(cause, p.comm);
        if (!named) {
            addCheck(r, "names_memory_culprit", "unspecific",
                     "the cause names no process; cite the get_process_stats evidence sorted by rss and name the "
                     "process with the largest resident memory");
        }
    }

    // 3b. CPU percentages stated in the cause must come from the cited evidence
    // (system busy % or a process's % of one CPU), within 5 points.
    {
        const bool aboutCpu = cpuEvent || containsAny(causeLower, {"cpu", "load"});
        std::vector<double> values;
        for (const Json* o : evidence) {
            const Json* d = o->find("data");
            const Json* cpu = d ? d->find("cpu") : nullptr;
            const Json* busy = cpu ? cpu->find("busy_pct") : nullptr;
            if (busy && busy->isNumber()) values.push_back(busy->asDouble());
        }
        for (const auto& p : procs) values.push_back(p.cpu);
        if (aboutCpu && !values.empty()) {
            const double busiest = *std::max_element(values.begin(), values.end());
            for (double pct : percentagesIn(causeLower)) {
                const bool found = std::any_of(values.begin(), values.end(),
                                               [&](double v) { return std::fabs(v - pct) <= 5.0; });
                addCheck(r, "cpu_number_in_evidence", found ? "pass" : "fail",
                         found ? fmt1(pct) + "% matches the cited evidence"
                               : "the cause states " + fmt1(pct) + "%, but the cited evidence shows at most " +
                                     fmt1(busiest) + "% (event data is not evidence)");
            }
        }
    }

    // 4. Services (v3). States come only from structured evidence the hypothesis cites:
    // get_service_status, or a dependency entry of get_service_dependencies. Log lines are
    // never evidence of a unit's state (they are text written by the service).
    {
        std::map<std::string, std::pair<std::string, std::string>> unitState;  // unit -> (active, sub)
        bool serviceEvidence = false;
        for (const Json* o : evidence) {
            const std::string* tool = o->findString("tool");
            const Json* d = o->find("data");
            if (!tool || !d) continue;
            if (*tool == "get_service_status") {
                const std::string* unit = d->findString("service_id");
                const std::string* active = d->findString("active_state");
                const std::string* sub = d->findString("sub_state");
                if (unit && active) unitState[*unit] = {*active, sub ? *sub : "?"};
                serviceEvidence = true;
            } else if (*tool == "get_service_dependencies") {
                serviceEvidence = true;
                const Json* deps = d->find("dependencies");
                if (!deps || !deps->isArray()) continue;
                for (const Json& dep : deps->items()) {
                    const std::string* unit = dep.findString("unit");
                    const std::string* active = dep.findString("active_state");
                    const std::string* sub = dep.findString("sub_state");
                    if (unit && active && !unitState.count(*unit)) unitState[*unit] = {*active, sub ? *sub : "?"};
                }
            } else if (*tool == "get_service_logs") {
                serviceEvidence = true;
            }
        }
        // Units the cause names: full name or "edgeagent-..." stem, any "<name>.service" token,
        // and the short stem ("demo-backend") unless it is also a process name in the evidence
        // (then "process 'demo-worker'" is about the process, not the unit).
        std::set<std::string> namedUnits;
        for (const std::string& u : allowListedUnits()) {
            std::string stem = u.size() > 8 ? u.substr(0, u.size() - 8) : u;
            const std::string shortStem = stem.rfind("edgeagent-", 0) == 0 ? stem.substr(10) : stem;
            const bool shortIsProcess =
                std::any_of(procs.begin(), procs.end(), [&](const Proc& p) { return p.comm == shortStem; });
            if (firstMention(causeLower, lower(u)) != std::string::npos ||
                firstMention(causeLower, lower(stem)) != std::string::npos ||
                (!shortIsProcess && firstMention(causeLower, lower(shortStem)) != std::string::npos)) {
                namedUnits.insert(u);
            }
        }
        for (size_t pos = causeLower.find(".service"); pos != std::string::npos;
             pos = causeLower.find(".service", pos + 8)) {
            size_t b = pos;
            while (b > 0 && (std::isalnum(static_cast<unsigned char>(causeLower[b - 1])) || causeLower[b - 1] == '-' ||
                             causeLower[b - 1] == '_' || causeLower[b - 1] == '@' || causeLower[b - 1] == ':')) {
                --b;
            }
            if (b < pos) {
                const std::string token = cause.substr(b, pos + 8 - b);
                bool known = false;
                for (const auto& u : namedUnits) known = known || lower(u) == lower(token);
                if (!known) namedUnits.insert(token);
            }
        }
        const std::string* resource = event.findString("resource_id");
        const std::string eventUnit = resource ? *resource : "";
        const bool saysBroken = containsAny(causeLower, {"fail", "crash", "not running", "inactive", "dead",
                                                         "stopped", "exited", "is down", "not active", "killed",
                                                         "unavailable", "unreachable", "refused", "overheat"});
        const bool saysHealthy = containsAny(causeLower, {"running normally", "is healthy", "no problem",
                                                          "working normally", "is running fine"});
        auto isBrokenState = [](const std::string& a) { return a == "failed" || a == "inactive"; };
        bool otherNamed = false;
        for (const auto& u : namedUnits) {
            if (u == eventUnit) continue;
            otherNamed = true;
            auto it = unitState.find(u);
            if (it == unitState.end()) {
                addCheck(r, "unit_in_evidence", "unsupported",
                         "the cause names " + u + ", but no cited get_service_status or get_service_dependencies "
                         "evidence shows its state (log text is not evidence); inspect it or do not name it");
                continue;
            }
            const std::string state = it->second.first + "/" + it->second.second;
            if (saysBroken && !isBrokenState(it->second.first)) {
                addCheck(r, "named_unit_state", "fail",
                         "the cause blames " + u + ", but the evidence shows it " + state);
            } else if (saysBroken) {
                addCheck(r, "named_unit_state", "pass", u + " is " + state + " in the evidence");
            }
        }
        // A cause about a process from the cited evidence is specific enough (dev run: "process
        // 'demo-hog' (pid 9480) uses 200% of one CPU" was wrongly asked to name a service).
        const bool namesProcess =
            std::any_of(procs.begin(), procs.end(), [&](const Proc& p) { return mentions(cause, p.comm); });
        if (serviceEvidence && namedUnits.empty() && !namesProcess && !hasCulprit) {
            addCheck(r, "names_service", "unspecific",
                     "the cause does not name the service" +
                         (eventUnit.empty() || !unitState.count(eventUnit) ? std::string() : "; it is " + eventUnit));
        }
        // The event's own unit, when the cause is about it alone.
        auto own = unitState.find(eventUnit);
        if (own != unitState.end() && !otherNamed) {
            const std::string state = own->second.first + "/" + own->second.second;
            const bool isActive = own->second.first == "active";
            if (saysBroken && isActive) {
                addCheck(r, "service_state", "fail",
                         "the cause says " + eventUnit + " failed/stopped, but evidence shows " + state);
            } else if (saysHealthy && isBrokenState(own->second.first)) {
                addCheck(r, "service_state", "fail",
                         "the cause says " + eventUnit + " is healthy, but evidence shows " + state);
            } else if (saysBroken || saysHealthy) {
                addCheck(r, "service_state", "pass", "the cause agrees with " + eventUnit + " state " + state);
            }
        }
        // A healthy claim about a broken unit that is not the event's.
        for (const auto& u : namedUnits) {
            auto it = unitState.find(u);
            if (u == eventUnit || it == unitState.end() || namedUnits.size() != 1) continue;
            if (saysHealthy && isBrokenState(it->second.first)) {
                addCheck(r, "service_state", "fail",
                         "the cause says " + u + " is healthy, but evidence shows " + it->second.first + "/" +
                             it->second.second);
            }
        }
    }

    // 5. (v4) The structured culprit, checked exactly (no keyword matching). The subject is
    // explicit, so "b failed because its upstream a" cannot pass by naming two failed units,
    // and a process that merely appears in the evidence (by pid) is not support.
    if (const Json* who = hypothesis.find("culprit"); who && who->isObject()) {
        const std::string kind = who->findString("kind") ? *who->findString("kind") : "";
        const std::string id = who->findString("id") ? *who->findString("id") : "";
        std::vector<const Json*> all;
        for (const Json& o : observations.items()) all.push_back(&o);
        const auto citedUnits = unitStatesOf(evidence);
        const auto taskUnits = unitStatesOf(all);
        const std::string* resource = event.findString("resource_id");
        const std::string eventUnit = resource ? *resource : "";
        auto broken = [](const std::string& a) { return a == "failed" || a == "inactive"; };
        // A failed unit, other than the event's own, anywhere in this task's evidence.
        std::string failedOther;
        for (const auto& [u, st] : taskUnits) {
            if (u != eventUnit && st.first == "failed") {
                failedOther = u;
                break;
            }
        }
        // A non-agent process dominating the CPU anywhere in this task's evidence.
        const Proc* dominant = nullptr;
        std::vector<Proc> taskProcs;
        for (const Json* o : all) {
            const std::string* sortBy = o->find("data") ? o->find("data")->findString("sort_by") : nullptr;
            if (sortBy && *sortBy == "rss") continue;  // CPU figures of an RSS ranking are not a CPU sample
            for (const Proc& p : processesOf(*o)) taskProcs.push_back(p);
        }
        for (const Proc& p : taskProcs) {
            if (!isAgentProcess(p.comm) && p.cpu >= kDominantCpuPct && (!dominant || p.cpu > dominant->cpu)) {
                dominant = &p;
            }
        }
        if (kind == "process") {
            const bool listed = std::any_of(procs.begin(), procs.end(), [&](const Proc& p) { return p.comm == id; });
            const bool otherPresent =
                std::any_of(procs.begin(), procs.end(), [](const Proc& p) { return !isAgentProcess(p.comm); });
            if (!listed) {
                addCheck(r, "culprit_in_evidence", "unsupported",
                         "the culprit process '" + id + "' is not in the cited process evidence");
            } else if (isAgentProcess(id) && otherPresent) {
                addCheck(r, "culprit_not_agent", "fail",
                         "'" + id + "' is the agent's own process, not the fault being diagnosed");
            } else {
                // Support: dominant on CPU in a CPU sample, or the non-agent process holding the most
                // memory above its usual size in an RSS ranking (§12.1 H; the largest RSS without one).
                double bestCpu = 0;
                bool largestRss = false;
                bool usualSizes = false;  // the cited RSS ranking has usual sizes
                for (const Json* o : evidence) {
                    const Json* d = o->find("data");
                    const std::string* sortBy = d ? d->findString("sort_by") : nullptr;
                    const bool byRss = sortBy && *sortBy == "rss";
                    const auto ps = processesOf(*o);
                    if (byRss) {
                        const Proc* top = nullptr;
                        for (const Proc& p : ps) {
                            if (!isAgentProcess(p.comm) && (!top || p.aboveKb > top->aboveKb)) top = &p;
                        }
                        // Not when every process is within its usual size (nothing above it).
                        const bool mine = top && top->comm == id && top->aboveKb > 0;
                        largestRss = largestRss || mine || (isAgentProcess(id) && !otherPresent);
                        usualSizes = usualSizes || std::any_of(ps.begin(), ps.end(), [](const Proc& p) {
                                         return !p.usualText.empty();
                                     });
                    } else {
                        for (const Proc& p : ps) {
                            if (p.comm == id) bestCpu = std::max(bestCpu, p.cpu);
                        }
                    }
                }
                const bool ok = bestCpu >= kDominantCpuPct || largestRss;
                addCheck(r, "culprit_supported", ok ? "pass" : "fail",
                         ok ? "'" + id + "' is " +
                                  (largestRss ? (usualSizes ? "the process holding the most memory above its usual size"
                                                            : "the largest memory holder")
                                              : "busy (" + fmt1(bestCpu) + "% of one CPU)") +
                                  " in the cited evidence"
                            : "'" + id + "' is neither busy (it is at " + fmt1(bestCpu) + "% of one CPU) nor " +
                                  (usualSizes ? "the process holding the most memory above its usual size"
                                              : "the largest memory holder") +
                                  " outside the agent in the cited evidence");
            }
        } else if (kind == "service") {
            auto it = citedUnits.find(id);
            if (it == citedUnits.end()) {
                addCheck(r, "culprit_in_evidence", "unsupported",
                         "no cited get_service_status or get_service_dependencies evidence shows the state of the "
                         "culprit " + id);
            } else if (!broken(it->second.first)) {
                addCheck(r, "culprit_state", "fail",
                         "the culprit " + id + " is " + it->second.first + "/" + it->second.second + " in the evidence");
            } else if (id == eventUnit && !failedOther.empty()) {
                addCheck(r, "culprit_root", "unspecific",
                         "the culprit is the failed service itself, but the evidence also shows " + failedOther +
                             " failed; if it caused this failure, it is the culprit");
            } else {
                addCheck(r, "culprit_state", "pass", id + " is " + it->second.first + " in the evidence");
            }
        } else if (kind == "none") {
            auto own = taskUnits.find(eventUnit);
            if (dominant) {
                addCheck(r, "culprit_none", "unspecific",
                         "the evidence shows '" + dominant->comm + "' (pid " + std::to_string(dominant->pid) + ") at " +
                             fmt1(dominant->cpu) + "% of one CPU");
            } else if (!failedOther.empty()) {
                addCheck(r, "culprit_none", "unspecific", "the evidence shows " + failedOther + " failed");
            } else if (own != taskUnits.end() && broken(own->second.first)) {
                addCheck(r, "culprit_none", "unspecific", "the evidence shows " + eventUnit + " " + own->second.first);
            } else {
                addCheck(r, "culprit_none", "pass", "no busy process or failed service in this task's evidence");
            }
        }
    }

    bool anyFail = false, anyUnsupported = false, anyUnspecific = false, anyPass = false;
    for (const Json& c : r.checks.items()) {
        const std::string& res = c.findString("result") ? *c.findString("result") : "";
        anyFail = anyFail || res == "fail";
        anyUnsupported = anyUnsupported || res == "unsupported";
        anyUnspecific = anyUnspecific || res == "unspecific";
        anyPass = anyPass || res == "pass";
    }
    r.status = anyFail          ? "contradicted"
               : anyUnsupported ? "unsupported"
               : anyUnspecific  ? "unspecific"
               : anyPass        ? "consistent"
                                : "unverifiable";
    return r;
}

double rssAboveUsualKb(const Json& process) {
    const Json* rss = process.find("rss_kb");
    const double kb = rss && rss->isNumber() ? rss->asDouble() : 0.0;
    const Json* usual = process.find("usual_rss_kb");
    const double u = usual && usual->isNumber() ? usual->asDouble() : 0.0;
    return std::max(0.0, kb - u);
}

std::string usualRssText(const Json& process) {
    const Json* usual = process.find("usual_rss_kb");
    if (!usual) return "";
    if (!usual->isNumber()) return ", not running when the usual sizes were learned";
    const Json* rss = process.find("rss_kb");
    const double kb = rss && rss->isNumber() ? rss->asDouble() : 0.0;
    const double u = usual->asDouble();
    return kb > u ? ", " + fmt1((kb - u) / 1024.0) + " MiB above its usual " + fmt1(u / 1024.0) + " MiB"
                  : ", within its usual " + fmt1(u / 1024.0) + " MiB";
}

Json culpritCandidates(const Json& event, const Json& observations) {
    (void)event;
    std::vector<const Json*> all;
    for (const Json& o : observations.items()) all.push_back(&o);
    Json out = Json::array();
    auto add = [&](const char* kind, const std::string& id, const std::string& why) {
        out.push(Json::object().set("kind", Json::string(kind)).set("id", Json::string(id)).set("why", Json::string(why)));
    };
    for (const auto& [unit, st] : unitStatesOf(all)) {
        if (st.first == "failed" || st.first == "inactive") add("service", unit, "service " + st.first + "/" + st.second);
    }
    std::map<std::string, double> busy;  // comm -> highest CPU in a CPU sample
    std::map<std::string, std::pair<double, std::string>> holders;  // comm -> (MiB above usual, why)
    for (const Json* o : all) {
        const Json* d = o->find("data");
        const std::string* sortBy = d ? d->findString("sort_by") : nullptr;
        const std::string* st = o->findString("status");
        if (!st || *st != "ok") continue;
        const auto ps = processesOf(*o);
        if (sortBy && *sortBy == "rss") {
            const Proc* top = nullptr;
            for (const Proc& p : ps) {
                if (!isAgentProcess(p.comm) && (!top || p.aboveKb > top->aboveKb)) top = &p;
            }
            if (top && top->aboveKb / 1024.0 >= kMemHolderMib) {
                auto& h = holders[top->comm];
                if (top->aboveKb / 1024.0 > h.first) {
                    h.first = top->aboveKb / 1024.0;
                    h.second = (top->usualText.empty() ? kHolderWhy : kAboveUsualWhy) + fmt1(top->rssKb / 1024.0) +
                               " MiB RSS" + top->usualText;
                }
            }
        } else {
            for (const Proc& p : ps) {
                if (!isAgentProcess(p.comm) && p.cpu >= kDominantCpuPct) busy[p.comm] = std::max(busy[p.comm], p.cpu);
            }
        }
    }
    for (const auto& [comm, cpu] : busy) add("process", comm, kBusyWhy + fmt1(cpu) + "% of one CPU");
    for (const auto& [comm, h] : holders) {
        if (!busy.count(comm)) add("process", comm, h.second);
    }
    add("none", "", "no culprit in the evidence");
    return out;
}

Json pickCandidate(const Json& event, const Json& candidates) {
    const std::string* t = event.findString("type");
    const std::string type = t ? *t : "";
    const std::string* r = event.findString("resource_id");
    const std::string own = r ? *r : "";
    enum Tier { kOtherService, kOwnService, kBusy, kHolder, kNone };
    auto tierOf = [&](const Json& c) {
        const std::string* kind = c.findString("kind");
        const std::string* id = c.findString("id");
        const std::string* why = c.findString("why");
        if (!kind || *kind == "none") return kNone;
        if (*kind == "service") return id && *id == own ? kOwnService : kOtherService;
        return why && (why->rfind(kHolderWhy, 0) == 0 || why->rfind(kAboveUsualWhy, 0) == 0) ? kHolder : kBusy;
    };
    std::vector<Tier> order;
    if (type == "cpu_runaway") {
        order = {kBusy, kOtherService, kOwnService, kHolder, kNone};
    } else if (type == "memory_pressure" || type == "cgroup_oom") {
        order = {kHolder, kBusy, kOtherService, kOwnService, kNone};
    } else {
        order = {kOtherService, kOwnService, kBusy, kHolder, kNone};
    }
    for (Tier want : order) {
        for (const Json& c : candidates.isArray() ? candidates.items() : std::vector<Json>{}) {
            if (tierOf(c) == want) return c;
        }
    }
    return Json();
}

Json observedFacts(const Json& observations) {
    Json facts = Json::array();
    auto fact = [&](const std::string& id, const std::string& text) {
        Json f = Json::object();
        f.set("evidence_id", Json::string(id)).set("fact", Json::string(text));
        facts.push(std::move(f));
    };
    for (const Json& o : observations.items()) {
        const std::string* id = o.findString("evidence_id");
        const std::string* tool = o.findString("tool");
        const std::string* st = o.findString("status");
        const Json* d = o.find("data");
        if (!id || !tool || !st || *st != "ok" || !d) continue;
        if (const Json* cpu = d->find("cpu")) {
            if (const Json* b = cpu->find("busy_pct")) fact(*id, "CPU busy " + fmt1(b->asDouble()) + "% of all CPUs");
        }
        if (const Json* mem = d->find("memory")) {
            const Json* a = mem->find("available_kb");
            if (a && a->isNumber()) fact(*id, "MemAvailable " + fmt1(a->asDouble() / 1024.0) + " MiB");
        }
        auto procs = processesOf(o);
        if (!procs.empty()) {
            const std::string* sortBy = d->findString("sort_by");
            const bool byRss = sortBy && *sortBy == "rss";
            const Proc& top = procs.front();
            fact(*id, "top process by " + std::string(byRss ? "RSS" : "CPU") + ": '" + top.comm + "' (pid " +
                          std::to_string(top.pid) + ") " + fmt1(top.cpu) + "% of one CPU, " +
                          fmt1(top.rssKb / 1024.0) + " MiB RSS" + top.usualText);
        }
        if (*tool == "get_service_status") {
            const auto g = [&](const char* k) { return d->findString(k) ? *d->findString(k) : std::string("?"); };
            std::string t = "service " + g("service_id") + " is " + g("active_state") + "/" + g("sub_state") +
                            " (result " + g("result");
            if (const Json* s = d->find("exec_main_status")) t += ", exit status " + std::to_string(s->asInt());
            if (const Json* n = d->find("restarts")) t += ", " + std::to_string(n->asInt()) + " restarts";
            fact(*id, t + ")");
        }
        if (*tool == "get_service_dependencies") {
            const Json* deps = d->find("dependencies");
            std::string t = "declared service dependencies of " +
                            (d->findString("service_id") ? *d->findString("service_id") : std::string("?")) + ":";
            if (!deps || deps->items().empty()) t += " none";
            for (const Json& dep : deps ? deps->items() : std::vector<Json>{}) {
                const auto g = [&](const char* k) { return dep.findString(k) ? *dep.findString(k) : std::string("?"); };
                t += " " + g("unit") + " (" + g("relation") + ") " + g("active_state") + "/" + g("sub_state");
            }
            fact(*id, t);
        }
        if (*tool == "get_service_logs") {
            const Json* lines = d->find("lines");
            fact(*id, std::to_string(lines ? lines->items().size() : 0) + " journal lines of " +
                          (d->findString("service_id") ? *d->findString("service_id") : std::string("?")) +
                          " (untrusted text, not quoted here)");
        }
    }
    return facts;
}

}  // namespace edgeagent::policy
