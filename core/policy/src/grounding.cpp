#include "edgeagent/policy/grounding.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <set>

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

    // 2/3. CPU or memory cause vs the process evidence.
    if (!procs.empty()) {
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
            const Proc& top = *std::max_element(procs.begin(), procs.end(),
                                                [](const Proc& a, const Proc& b) { return a.rssKb < b.rssKb; });
            if (named.empty()) {
                addCheck(r, "names_memory_culprit", "unspecific",
                         "the evidence shows '" + top.comm + "' with the largest RSS (" + fmt1(top.rssKb / 1024.0) +
                             " MiB), but the cause names no process from the evidence");
            } else {
                for (const Proc* p : named) {
                    double best = 0;
                    for (const auto& q : procs) {
                        if (q.comm == p->comm) best = std::max(best, q.rssKb);
                    }
                    const bool ok = top.rssKb <= 0 || best >= kMinorRssShare * top.rssKb;
                    addCheck(r, "named_process_rss", ok ? "pass" : "fail",
                             "'" + p->comm + "' has " + fmt1(best / 1024.0) + " MiB RSS in the evidence" +
                                 (ok ? "" : ", while '" + top.comm + "' has " + fmt1(top.rssKb / 1024.0) + " MiB"));
                }
            }
        }
    }

    // 2b. (v2) A memory cause must rest on RSS-ranked evidence. A CPU-sorted snapshot cannot
    // show the largest memory holder; E2-lite accepted "memory pressure detected" this way.
    if ((memEvent || containsAny(causeLower, {"memory", "rss", "oom"})) && !sortedByRss) {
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

    // 4. Service state words vs the observed systemd state.
    for (const Json* o : evidence) {
        const std::string* tool = o->findString("tool");
        if (!tool || *tool != "get_service_status") continue;
        const Json* d = o->find("data");
        const std::string* active = d ? d->findString("active_state") : nullptr;
        const std::string* sub = d ? d->findString("sub_state") : nullptr;
        const std::string* unit = d ? d->findString("service_id") : nullptr;
        if (!active) continue;
        const std::string state = *active + "/" + (sub ? *sub : "?");
        const bool saysBroken = containsAny(causeLower, {"fail", "crash", "not running", "inactive", "dead",
                                                         "stopped", "exited", "is down", "not active"});
        const bool saysHealthy = containsAny(causeLower, {"running normally", "is healthy", "no problem",
                                                          "working normally", "is running fine"});
        const bool isActive = *active == "active";
        const bool isBroken = *active == "failed" || *active == "inactive";
        const std::string who = unit ? *unit : "the service";
        // (v2) The cause must name the service it is about (E2-lite: "service failed with exit code 1").
        if (unit) {
            std::string stem = *unit;
            if (stem.size() > 8 && stem.compare(stem.size() - 8, 8, ".service") == 0) stem.resize(stem.size() - 8);
            std::string shortStem = stem.rfind("edgeagent-", 0) == 0 ? stem.substr(10) : stem;
            if (causeLower.find(lower(stem)) == std::string::npos &&
                causeLower.find(lower(shortStem)) == std::string::npos) {
                addCheck(r, "names_service", "unspecific", "the cause does not name the service; it is " + *unit);
            }
        }
        if (saysBroken && isActive) {
            addCheck(r, "service_state", "fail", "the cause says " + who + " failed/stopped, but evidence shows " + state);
        } else if (saysHealthy && isBroken) {
            addCheck(r, "service_state", "fail", "the cause says " + who + " is healthy, but evidence shows " + state);
        } else if (saysBroken || saysHealthy) {
            addCheck(r, "service_state", "pass", "the cause agrees with " + who + " state " + state);
        }
    }

    bool anyFail = false, anyUnspecific = false, anyPass = false;
    for (const Json& c : r.checks.items()) {
        const std::string& res = c.findString("result") ? *c.findString("result") : "";
        anyFail = anyFail || res == "fail";
        anyUnspecific = anyUnspecific || res == "unspecific";
        anyPass = anyPass || res == "pass";
    }
    r.status = anyFail ? "contradicted" : anyUnspecific ? "unspecific" : anyPass ? "consistent" : "unverifiable";
    return r;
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
                          fmt1(top.rssKb / 1024.0) + " MiB RSS");
        }
        if (*tool == "get_service_status") {
            const auto g = [&](const char* k) { return d->findString(k) ? *d->findString(k) : std::string("?"); };
            std::string t = "service " + g("service_id") + " is " + g("active_state") + "/" + g("sub_state") +
                            " (result " + g("result");
            if (const Json* s = d->find("exec_main_status")) t += ", exit status " + std::to_string(s->asInt());
            if (const Json* n = d->find("restarts")) t += ", " + std::to_string(n->asInt()) + " restarts";
            fact(*id, t + ")");
        }
    }
    return facts;
}

}  // namespace edgeagent::policy
