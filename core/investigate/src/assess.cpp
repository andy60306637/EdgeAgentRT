#include "edgeagent/investigate/assess.hpp"

#include <algorithm>
#include <cctype>
#include <iterator>
#include <map>
#include <set>

#include "edgeagent/investigate/probes.hpp"
#include "edgeagent/investigate/unitconfig.hpp"

namespace edgeagent::investigate {

namespace {

Json str(std::string s) { return Json::string(std::move(s)); }

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string clip(const std::string& s, size_t n) { return s.size() <= n ? s : s.substr(0, n) + "..."; }

const std::string* sget(const Json& j, const char* k) { return j.findString(k); }
std::string sval(const Json& j, const char* k) {
    const std::string* s = j.findString(k);
    return s ? *s : std::string();
}
int64_t ival(const Json& j, const char* k, int64_t dflt = 0) {
    const Json* v = j.find(k);
    if (!v || !v->isNumber()) return dflt;
    return v->isInt() ? v->asInt() : static_cast<int64_t>(v->asDouble());
}
double dval(const Json& j, const char* k, double dflt = 0) {
    const Json* v = j.find(k);
    return v && v->isNumber() ? v->asDouble() : dflt;
}

bool ok(const Json& o) { return sval(o, "status") == "ok" && o.find("data"); }
const Json& dataOf(const Json& o) { return *o.find("data"); }
std::string idOf(const Json& o) { return sval(o, "evidence_id"); }
std::string toolOf(const Json& o) { return sval(o, "tool"); }

std::vector<const Json*> obsOf(const Json& observations, const std::string& tool) {
    std::vector<const Json*> out;
    for (const Json& o : observations.items())
        if (toolOf(o) == tool && ok(o)) out.push_back(&o);
    return out;
}

// The area a probe observation covers ("" for tools that are not probes).
std::string probeArea(const Json& o) {
    const std::string t = toolOf(o);
    if (t == "probe_network") return "network";
    if (t == "probe_storage") return "storage";
    if (t == "probe_video") return "video";
    if (t == "probe_time") return "time";
    if (t == "probe_kernel_log") {
        const Json* a = o.find("arguments");
        return a ? sval(*a, "area") : std::string();
    }
    return {};
}

bool isProbe(const Json& o) { return toolOf(o).rfind("probe_", 0) == 0; }
std::string probeStatus(const Json& o) { return ok(o) ? sval(dataOf(o), "status") : std::string(); }

std::string firstFinding(const Json& o) {
    const Json* f = ok(o) ? dataOf(o).find("findings") : nullptr;
    if (f && f->isArray() && !f->items().empty() && f->items()[0].isString()) return f->items()[0].asString();
    return {};
}

const char* categoryOfProbe(const std::string& area) {
    if (area == "network") return "network_environment";
    if (area == "storage") return "storage";
    if (area == "video") return "video_device";
    if (area == "time") return "clock";
    if (area == "memory") return "resource_pressure";
    return nullptr;
}

bool hasWord(const std::string& text, std::initializer_list<const char*> words) {
    const std::string l = lower(text);
    for (const char* w : words)
        if (l.find(w) != std::string::npos) return true;
    return false;
}

bool hangWords(const std::string& t) {
    return hasWord(t, {"stall", "hung", " hang", "stuck", "deadlock", "unresponsive", "not responding", "not responded",
                       "no response", "blocked"});
}

// A line claiming that something in the system is down or failing (not, say, that a certificate
// expired): only such a claim can be contradicted by a probe that found the area normal.
bool claimsFailure(const std::string& t) {
    return hasWord(t, {"lost", "no route", "unreachable", " down", "timeout", "timed out", "fail", "i/o error",
                       "input/output error", "no carrier", "not ready", "unavailable", "disconnected", "no space",
                       "read-only", "missing", "no frame", "not responding"});
}

struct Cand {
    std::string category;
    std::vector<std::string> sides;
    std::string why;
    std::vector<std::string> ids;
};

class Candidates {
public:
    void add(const std::string& cat, const std::string& why, const std::vector<std::string>& ids,
             std::vector<std::string> sides = {}) {
        for (auto& c : list_) {
            if (c.category != cat) continue;
            for (const auto& id : ids)
                if (std::find(c.ids.begin(), c.ids.end(), id) == c.ids.end()) c.ids.push_back(id);
            return;
        }
        list_.push_back({cat, sides.empty() ? sidesFor(cat) : std::move(sides), clip(why, 180), ids});
    }
    Json json() const {
        Json out = Json::array();
        for (const auto& c : list_) {
            Json s = Json::array();
            for (const auto& x : c.sides) s.push(str(x));
            Json ids = Json::array();
            for (const auto& x : c.ids) ids.push(str(x));
            out.push(Json::object()
                         .set("category", str(c.category))
                         .set("sides", std::move(s))
                         .set("why", str(c.why))
                         .set("evidence_ids", std::move(ids)));
        }
        return out;
    }

private:
    std::vector<Cand> list_;
};

std::string devTemplate(const Json& d) {
    std::string t = sval(d, "template");
    if (t.empty()) t = sval(d, "to");
    return t;
}

std::vector<std::string> unionAreas(const Json& check) {
    std::vector<std::string> out;
    if (const Json* devs = check.find("deviations"))
        for (const Json& d : devs->items())
            for (const auto& a : deviationAreas(d))
                if (std::find(out.begin(), out.end(), a) == out.end()) out.push_back(a);
    return out;
}

const Json* checkOf(const Json& o) { return ok(o) ? dataOf(o).find("check") : nullptr; }

}  // namespace

const std::vector<std::string>& allCategories() {
    static const std::vector<std::string> v = {
        "app_init_stalled", "app_crash", "app_degraded", "app_hang", "network_environment", "peer_behaviour",
        "storage", "video_device", "clock", "resource_pressure", "misleading_log", "unknown"};
    return v;
}

const std::vector<std::string>& allSides() {
    static const std::vector<std::string> v = {"local_app", "local_system", "peer", "environment", "unknown"};
    return v;
}

std::vector<std::string> sidesFor(const std::string& c) {
    if (c == "peer_behaviour") return {"peer"};
    if (c == "network_environment") return {"local_system", "environment"};
    if (c == "storage" || c == "video_device") return {"local_system"};
    if (c == "clock") return {"environment", "local_system"};
    if (c == "resource_pressure") return {"local_app", "local_system"};
    if (c == "unknown") return {"unknown"};
    if (c == "misleading_log") return {"local_app"};
    // A symptom category (app_*) and "other" can start on any side (owner, 2026-12-09: category =
    // symptom, side = origin). A side other than local_app stands only if the cause cites evidence of
    // that origin (originEvidence); else checkAssessment lowers it to unknown.
    return {"local_app", "local_system", "peer", "environment", "unknown"};
}

static bool sideNeedsOrigin(const std::string& category, const std::string& side) {
    const bool symptom = category == "app_init_stalled" || category == "app_crash" || category == "app_degraded" ||
                         category == "app_hang" || category == "other";
    return symptom && (side == "local_system" || side == "peer" || side == "environment");
}

std::vector<std::string> deviationAreas(const Json& d) {
    const std::string kind = sval(d, "kind");
    std::string text;
    if (kind == "value_out_of_range" || kind == "rate_out_of_range") {
        auto a = areasOf(sval(d, "key"));
        if (!a.empty()) return a;
        text = sval(d, "template");
    } else if (kind == "spine_stopped") {
        text = sval(d, "after") + " " + sval(d, "template");
    } else if (kind == "spine_slow") {
        text = sval(d, "from") + " " + sval(d, "to");
    } else {
        text = devTemplate(d);
    }
    if (text.rfind("[supervisor]", 0) == 0) return {};
    return areasOf(text);
}

std::vector<std::string> areasToProbe(const Json* check) {
    return check ? unionAreas(*check) : std::vector<std::string>{};
}

// For an app_anomaly: when the investigated run started (ms since boot), else -1. A connection
// finding from before it (another fault earlier in the same boot) is not evidence about this run.
int64_t runStartBootMs(const Json& event, const Json& observations) {
    if (sval(event, "type") != "app_anomaly") return -1;
    if (const Json* d = event.find("data"); d && d->isObject() && d->find("run_start_boot_ms"))
        return ival(*d, "run_start_boot_ms");
    for (const Json* o : obsOf(observations, "get_app_log_deviation"))
        if (dataOf(*o).find("run_start_boot_ms")) return ival(dataOf(*o), "run_start_boot_ms");
    return -1;
}

bool beforeRun(const Json& timelineData, const Json& finding, int64_t runStartMs) {
    if (runStartMs < 0 || sval(timelineData, "time_base") != "boot") return false;
    const Json* t = finding.find("reset_s");
    if (!t) t = finding.find("last_s");
    if (!t) t = finding.find("at_s");
    return t && t->isNumber() && static_cast<int64_t>(t->asDouble() * 1000) < runStartMs;
}

Json categoryCandidates(const Json& event, const Json& observations) {
    Candidates c;
    const int64_t runStart = runStartBootMs(event, observations);
    // The connection timeline.
    for (const Json* o : obsOf(observations, "get_connection_timeline")) {
        const Json* fs = dataOf(*o).find("findings");
        for (const Json& f : fs && fs->isArray() ? fs->items() : std::vector<Json>{}) {
            const std::string k = sval(f, "kind");
            if (beforeRun(dataOf(*o), f, runStart)) continue;  // timeline only
            if (k == "stale_connection_reset") {
                std::string why = "peer " + sval(f, "peer") + " sent " + std::to_string(ival(f, "stale_segments")) +
                                  " segment(s) on a connection this host no longer knew; this host reset it";
                if (const Json* r = f.find("reconnect"); r && r->isObject())
                    why += "; the peer reconnected " + Json::number(dval(*r, "after_reset_s"), 3).dump() + " s later";
                c.add("peer_behaviour", why, {idOf(*o)});
            } else if (k == "connection_refused" && f.find("after_ready")) {
                c.add("app_degraded", "connections from " + sval(f, "peer") + " were refused after the service was ready",
                      {idOf(*o)});
            }
        }
    }
    // Probes that found a problem.
    for (const Json& o : observations.items()) {
        if (!isProbe(o) || probeStatus(o) != "abnormal") continue;
        const char* cat = categoryOfProbe(probeArea(o));
        if (cat) c.add(cat, toolOf(o) + ": " + firstFinding(o), {idOf(o)});
    }
    // The application's log.
    for (const Json* o : obsOf(observations, "get_app_log_deviation")) {
        const Json* check = checkOf(*o);
        const Json* devs = check ? check->find("deviations") : nullptr;
        const std::string id = idOf(*o);
        for (const Json& d : devs && devs->isArray() ? devs->items() : std::vector<Json>{}) {
            const std::string kind = sval(d, "kind");
            const std::string t = devTemplate(d);
            const bool sup = t.rfind("[supervisor]", 0) == 0;
            const std::string level = sval(d, "level");
            const std::string text = t + " " + sval(d, "example");
            if (sup) {
                if (hasWord(text, {"watchdog"})) {
                    c.add("app_hang", "systemd's watchdog stopped the service: " + clip(t, 100), {id});
                } else if (hasWord(text, {"code=killed", "code=dumped", "core-dump", "'signal'"})) {
                    c.add("app_crash", "the process was killed: " + clip(t, 100), {id});
                }
                continue;
            }
            if (kind == "spine_stopped" || kind == "spine_missing") {
                c.add("app_init_stalled",
                      "init stopped" + (sval(d, "after").empty() ? std::string() : " after '" + clip(sval(d, "after"), 80) + "'"),
                      {id});
            } else if (kind == "spine_slow") {
                c.add("app_degraded",
                      "init step '" + clip(sval(d, "to"), 80) + "' took " + std::to_string(ival(d, "took_ms")) +
                          " ms (normal at most " + std::to_string(ival(d, "baseline_max_ms")) + " ms)",
                      {id});
            } else if (kind == "spine_order") {
                c.add("app_degraded", "init steps out of order: " + clip(t, 80), {id});
            } else if (kind == "value_out_of_range" || kind == "rate_out_of_range") {
                const auto areas = deviationAreas(d);
                // Above the learned range (a value lower than normal is not pressure).
                const bool rate = kind == "rate_out_of_range";
                const Json* range = d.find(rate ? "baseline_per_s" : "baseline");
                const double worst = dval(d, rate ? "worst_per_s" : "worst");
                const bool above = !range || !range->isArray() || range->items().size() < 2 || !range->items()[1].isNumber() ||
                                   worst > range->items()[1].asDouble();
                const std::string why = sval(d, "key") + (above ? " above" : " below") + " its normal range in '" + clip(t, 60) + "'";
                if (above && std::find(areas.begin(), areas.end(), "memory") != areas.end())
                    c.add("resource_pressure", why, {id}, {"local_app", "local_system"});
                else
                    c.add("app_degraded", why, {id});
            } else if (kind == "periodic_stopped") {
                c.add("app_hang", "a periodic line stopped: " + clip(t, 80), {id});
            } else if (kind == "novel" || kind == "count_high") {
                if (hangWords(t)) {
                    c.add("app_hang", "the log reports a stall: " + clip(t, 100), {id});
                    continue;
                }
                if (kind == "count_high" || (level != "warn" && level != "error")) {
                    c.add("app_degraded", (kind == "novel" ? "new line: " : "repeated more than normal: ") + clip(t, 100),
                          {id});
                    continue;
                }
                // A warning or error about an area: if every probe of that area came back normal and none
                // abnormal, the line claims a problem the system does not show.
                const auto areas = deviationAreas(d);
                std::vector<std::string> normalIds;
                bool covered = !areas.empty() && claimsFailure(text);
                for (const auto& a : areas) {
                    bool any = false;
                    for (const Json& p : observations.items()) {
                        if (!isProbe(p) || probeArea(p) != a || !ok(p)) continue;
                        if (probeStatus(p) == "abnormal") covered = false;
                        else if (probeStatus(p) == "normal") {
                            any = true;
                            normalIds.push_back(idOf(p));
                        }
                    }
                    if (!any) covered = false;
                }
                if (covered) {
                    std::vector<std::string> ids{id};
                    ids.insert(ids.end(), normalIds.begin(), normalIds.end());
                    c.add("misleading_log", "the log says '" + clip(t, 70) + "' but the probes found that area normal", ids);
                } else {
                    c.add("app_degraded", "new " + level + " line: " + clip(t, 100), {id});
                }
            }
        }
    }
    // The service's state.
    for (const Json* o : obsOf(observations, "get_service_status")) {
        const std::string r = sval(dataOf(*o), "result");
        if (r == "watchdog") c.add("app_hang", "systemd: the service failed with result 'watchdog'", {idOf(*o)});
        else if (r == "signal" || r == "core-dump")
            c.add("app_crash", "systemd: the service failed with result '" + r + "'", {idOf(*o)});
    }
    // A service systemd sees active that does not listen on its port.
    bool active = false;
    for (const Json* o : obsOf(observations, "get_service_status")) active = active || sval(dataOf(*o), "active_state") == "active";
    for (const Json* o : obsOf(observations, "probe_network")) {
        const Json* ports = dataOf(*o).find("ports");
        for (const Json& p : active && ports && ports->isArray() ? ports->items() : std::vector<Json>{}) {
            const Json* l = p.find("listening");
            if (l && l->isBool() && !l->asBool())
                c.add("app_degraded", "the service is active but nothing listens on its port " + std::to_string(ival(p, "port")),
                      {idOf(*o)});
        }
    }
    // System memory.
    for (const Json* o : obsOf(observations, "get_system_snapshot")) {
        const Json* m = dataOf(*o).find("memory");
        if (!m) continue;
        const double total = dval(*m, "total_kb"), avail = dval(*m, "available_kb");
        if (total > 0 && avail / total < 0.10)
            c.add("resource_pressure", "system memory available is " + std::to_string(static_cast<int>(100 * avail / total)) + " %",
                  {idOf(*o)}, {"local_system", "local_app"});
    }
    c.add("unknown", "nothing in the evidence explains the event", {});
    return c.json();
}

Json withOtherCategory(const Json& candidates) {
    Json out = Json::array();
    Json other = Json::object();
    other.set("category", str("other"));
    Json sides = Json::array();
    for (const auto& s : sidesFor("other")) sides.push(str(s));
    other.set("sides", std::move(sides));
    other.set("why", str("none of the other candidates explains the evidence: state the cause in your own words, "
                         "citing the evidence that shows it"));
    other.set("evidence_ids", Json::array());
    bool added = false;
    for (const Json& c : candidates.items()) {
        if (sval(c, "category") == "other") continue;
        if (!added && sval(c, "category") == "unknown") {
            out.push(other);
            added = true;
        }
        out.push(c);
    }
    if (!added) out.push(std::move(other));
    return out;
}

Json ruleAssessment(const Json& event, const Json& candidates, const Json& observations) {
    // Areas the application's log deviations are about: an abnormal probe of such an area explains them.
    std::vector<std::string> logAreas;
    bool haveLog = false;
    for (const Json* o : obsOf(observations, "get_app_log_deviation")) {
        if (const Json* ch = checkOf(*o)) {
            haveLog = true;
            for (const auto& a : unionAreas(*ch))
                if (std::find(logAreas.begin(), logAreas.end(), a) == logAreas.end()) logAreas.push_back(a);
        }
    }
    auto has = [&](const std::string& cat) -> const Json* {
        for (const Json& c : candidates.items())
            if (sval(c, "category") == cat) return &c;
        return nullptr;
    };
    auto envMatched = [&](const char* cat, const char* area) {
        return has(cat) && (!haveLog || std::find(logAreas.begin(), logAreas.end(), area) != logAreas.end());
    };
    const Json* pick = nullptr;
    if (has("peer_behaviour")) pick = has("peer_behaviour");
    const std::pair<const char*, const char*> env[] = {
        {"network_environment", "network"}, {"clock", "time"}, {"storage", "storage"}, {"video_device", "video"}};
    for (const auto& [cat, area] : env)
        if (!pick && envMatched(cat, area)) pick = has(cat);
    for (const char* cat : {"app_hang", "app_crash", "resource_pressure", "misleading_log", "app_init_stalled",
                            "app_degraded", "network_environment", "clock", "storage", "video_device", "unknown"})
        if (!pick) pick = has(cat);
    Json a = Json::object();
    const std::string cat = pick ? sval(*pick, "category") : "unknown";
    std::string side = "unknown";
    if (pick)
        if (const Json* s = pick->find("sides"); s && !s->items().empty()) side = s->items()[0].asString();
    a.set("category", str(cat));
    a.set("side", str(side));
    Json ids = Json::array();
    if (pick)
        if (const Json* e = pick->find("evidence_ids")) ids = *e;
    a.set("most_likely_cause", Json::object().set("text", str(pick ? sval(*pick, "why") : "unknown")).set("evidence_ids", ids));
    // Ruled out: areas whose probes came back normal (at most 3), not the picked area.
    Json ruled = Json::array();
    for (const Json& o : observations.items()) {
        if (ruled.items().size() >= 3) break;
        if (!isProbe(o) || probeStatus(o) != "normal" || toolOf(o) == "probe_kernel_log") continue;
        const std::string area = probeArea(o);
        const char* pc = categoryOfProbe(area);
        if (pc && cat == pc) continue;
        ruled.push(Json::object()
                       .set("cause", str("a " + area + " problem: " + toolOf(o) + " found it normal"))
                       .set("evidence_ids", Json::array().push(str(idOf(o)))));
    }
    a.set("ruled_out", std::move(ruled));
    const std::string unit = sval(event, "resource_id");
    static const std::map<std::string, std::pair<std::string, std::vector<std::string>>> text = {
        {"app_init_stalled", {"Start the service with the same configuration; init stops at the same step.",
                              {"Read the lines the application wrote after its last init step",
                               "Check what that init step waits for"}}},
        {"app_crash", {"Start the service with the same configuration and inputs; the process is killed at the same point.",
                       {"Get a core dump or backtrace of the process", "Compare this run's configuration and inputs with a normal run"}}},
        {"app_hang", {"Run the service under the same load until a thread stops reporting.",
                      {"Take thread backtraces while it hangs", "Check the locks and blocking calls of the stalled thread"}}},
        {"app_degraded", {"Run the service as in this run and compare its log with a normal run.",
                          {"Check the step or value that deviated", "Compare the configuration with a normal device"}}},
        {"resource_pressure", {"Run the service for as long as this run and watch its resident memory.",
                               {"Profile the process's allocations", "Check what grows with uptime or with requests"}}},
        {"misleading_log", {"Run the service as in this run; the line appears while the system is fine.",
                            {"Find the code path that writes the line", "Check the condition it tests"}}},
        {"network_environment", {"Start the service with the interface in the state the probe found.",
                                 {"Check the interface's link, cable and network configuration", "Check what brought it into that state"}}},
        {"peer_behaviour", {"Power-cycle this device while the peer holds an open connection, then watch the peer's next request.",
                            {"Check how the peer detects a dead connection (keep-alive, timeouts)",
                             "Check how long the peer takes to reconnect after a reset"}}},
        {"storage", {"Fill the volume to the level the probe found and start the service.",
                     {"Find what filled the volume", "Check the service's handling of a full or read-only volume"}}},
        {"video_device", {"Start the service with the camera in the state the probe found.",
                          {"Check the camera's connection and driver", "Read the kernel log of the camera's driver"}}},
        {"clock", {"Set the clock as the probe found it and start the service.",
                   {"Check time synchronisation and the RTC", "Check certificate validity against the device's time"}}},
        {"unknown", {"Not known from the evidence.", {"Collect the application's full log and a core dump if it ended"}}}};
    const auto& t = text.at(text.count(cat) ? cat : "unknown");
    a.set("reproduce", str(t.first));
    Json nc = Json::array();
    for (const auto& s : t.second) nc.push(str(s));
    a.set("next_checks", std::move(nc));
    const bool strong = cat == "peer_behaviour" || (pick && sval(*pick, "why").rfind("probe_", 0) == 0);
    a.set("confidence", str(cat == "unknown" ? "low" : strong ? "high" : "medium"));
    a.set("source", str("rule"));
    (void)unit;
    return a;
}

namespace {

// Tokens a claim may name only if the evidence shows them: log codes (I049), unit names, IPv4.
std::vector<std::string> checkableTokens(const std::string& text) {
    std::vector<std::string> out;
    std::string w;
    auto flush = [&] {
        while (!w.empty() && (w.back() == '.' || w.back() == ',' || w.back() == ':')) w.pop_back();
        if (w.size() == 4 && std::isupper(static_cast<unsigned char>(w[0])) &&
            std::all_of(w.begin() + 1, w.end(), ::isdigit))
            out.push_back(w);
        else if (w.size() > 8 && w.compare(w.size() - 8, 8, ".service") == 0)
            out.push_back(w);
        else if (std::count(w.begin(), w.end(), '.') == 3 &&
                 std::all_of(w.begin(), w.end(), [](char ch) { return std::isdigit(static_cast<unsigned char>(ch)) || ch == '.'; }))
            out.push_back(w);
        w.clear();
    };
    for (char ch : text) {
        if (std::isalnum(static_cast<unsigned char>(ch)) || ch == '.' || ch == '-' || ch == '_' || ch == '@')
            w.push_back(ch);
        else
            flush();
    }
    flush();
    return out;
}

std::string evidenceText(const Json& observations, const std::vector<std::string>& ids) {
    std::string all;
    for (const Json& o : observations.items())
        if (ids.empty() || std::find(ids.begin(), ids.end(), idOf(o)) != ids.end()) all += o.dump();
    return all;
}

// The model's view of a connection timeline's findings. The capture can hold hours of
// connections: in C2 one timeline had 171 findings (128 peer resets, each on its own port), and
// the prompt overflowed the model's 4,096-token context. Here, stale-connection resets are kept as
// they are (newest first, at most kMaxStale), because each one is a separate claim about the
// peer. Every other finding is merged by kind and peer host (port dropped), with a count and the
// first and last time. At most kMaxShown entries are kept; findings_total in the caller tells
// the model how many there were. Grounding still checks against the full observation.
constexpr size_t kMaxStale = 3;
constexpr size_t kMaxShown = 8;

std::string peerHost(const std::string& peer) {
    const size_t colon = peer.rfind(':');
    return colon == std::string::npos ? peer : peer.substr(0, colon);
}

Json summarizeConnectionFindings(const Json& findings) {
    std::vector<const Json*> stale;
    struct Group {
        std::string kind, peer;
        int64_t count = 0;
        double first = 0, last = 0;
        bool any = false;
    };
    std::vector<Group> groups;  // in order of first appearance
    for (const Json& f : findings.items()) {
        const std::string k = sval(f, "kind");
        if (k == "stale_connection_reset") {
            stale.push_back(&f);
            continue;
        }
        const std::string host = peerHost(sval(f, "peer"));
        auto it = std::find_if(groups.begin(), groups.end(),
                               [&](const Group& g) { return g.kind == k && g.peer == host; });
        if (it == groups.end()) {
            groups.push_back(Group{k, host});
            it = std::prev(groups.end());
        }
        const double first = f.find("first_s") ? dval(f, "first_s") : dval(f, "at_s");
        const double last = f.find("last_s") ? dval(f, "last_s") : dval(f, "at_s");
        it->count += f.find("count") ? ival(f, "count", 1) : 1;
        it->first = it->any ? std::min(it->first, first) : first;
        it->last = it->any ? std::max(it->last, last) : last;
        it->any = true;
    }
    Json out = Json::array();
    for (size_t i = stale.size(); i > 0 && out.items().size() < kMaxStale; --i) out.push(*stale[i - 1]);
    std::stable_sort(groups.begin(), groups.end(), [](const Group& a, const Group& b) { return a.count > b.count; });
    for (const Group& g : groups) {
        if (out.items().size() >= kMaxShown) break;
        Json x = Json::object();
        x.set("kind", str(g.kind)).set("peer", str(g.peer)).set("count", Json::integer(g.count));
        x.set("first_s", Json::number(g.first, 3)).set("last_s", Json::number(g.last, 3));
        out.push(std::move(x));
    }
    return out;
}

}  // namespace

// The evidence that shows a cause starting on `side`, outside the application: for local_system an
// abnormal probe, a unit with a drop-in or killed by its memory limit, another unit or a dependency
// not active, a busy process that is not the application or this agent, low system memory; for
// environment an abnormal network or time probe; for peer a connection finding about a peer, from
// the investigated run (one from before it is about another run).
static std::set<std::string> originEvidence(const Json& observations, const std::string& side) {
    std::set<std::string> ids;
    // The application: its unit and the pid of the investigated run, from its log evidence.
    std::string appUnit;
    int64_t appPid = -1, runStart = -1;
    for (const Json* o : obsOf(observations, "get_app_log_deviation")) {
        if (appUnit.empty()) appUnit = sval(dataOf(*o), "unit");
        if (appPid < 0 && dataOf(*o).find("run_pid")) appPid = ival(dataOf(*o), "run_pid");
        if (runStart < 0 && dataOf(*o).find("run_start_boot_ms")) runStart = ival(dataOf(*o), "run_start_boot_ms");
    }
    const std::string suffix = ".service";
    std::string appComm = appUnit.size() > suffix.size() && appUnit.compare(appUnit.size() - suffix.size(), suffix.size(), suffix) == 0
                              ? appUnit.substr(0, appUnit.size() - suffix.size())
                              : appUnit;
    if (appComm.size() > 15) appComm.resize(15);  // the kernel's comm length
    auto otherBusy = [&](const Json* list) {
        for (const Json& p : list && list->isArray() ? list->items() : std::vector<Json>{}) {
            const std::string comm = sval(p, "comm");
            if (comm.empty() || comm == appComm || ival(p, "pid") == appPid) continue;
            if (comm == "agentd" || comm == "llama-server" || comm == "python3") continue;  // this agent's own
            if (dval(p, "cpu_pct_core") >= 50) return true;
        }
        return false;
    };
    for (const Json& o : observations.items()) {
        if (!ok(o)) continue;
        const std::string t = toolOf(o);
        const Json& d = dataOf(o);
        bool yes = false;
        if (side == "local_system") {
            if (isProbe(o)) {
                yes = probeStatus(o) == "abnormal";
            } else if (t == "get_service_status") {
                const std::string unit = sval(d, "service_id");
                const Json* drop = d.find("drop_ins");
                yes = sval(d, "result") == "oom-kill" || (drop && drop->isArray() && !drop->items().empty()) ||
                      (!appUnit.empty() && unit != appUnit && sval(d, "active_state") != "active");
            } else if (t == "get_service_dependencies") {
                const Json* deps = d.find("dependencies");
                for (const Json& x : deps && deps->isArray() ? deps->items() : std::vector<Json>{})
                    yes = yes || (!sval(x, "active_state").empty() && sval(x, "active_state") != "active");
            } else if (t == "get_process_stats") {
                yes = otherBusy(d.find("processes"));
            } else if (t == "get_system_snapshot") {
                const Json* procs = d.find("processes");
                yes = procs && otherBusy(procs->find("top"));
                if (const Json* m = d.find("memory")) {
                    const double total = dval(*m, "total_kb"), avail = dval(*m, "available_kb");
                    yes = yes || (total > 0 && avail / total < 0.10);
                }
            }
        } else if (side == "environment") {
            yes = (probeArea(o) == "network" || probeArea(o) == "time") && probeStatus(o) == "abnormal";
        } else if (side == "peer") {
            if (t == "get_connection_timeline") {
                const Json* fs = d.find("findings");
                for (const Json& f : fs && fs->isArray() ? fs->items() : std::vector<Json>{})
                    yes = yes || (!sval(f, "peer").empty() && !beforeRun(d, f, runStart));  // not an earlier run's
            }
        }
        if (yes) ids.insert(idOf(o));
    }
    return ids;
}

AssessmentCheck checkAssessment(const Json& reply, const Json& candidates, const Json& observations) {
    AssessmentCheck r;
    auto fail = [&](const char* check, std::string detail) {
        r.checks.push(Json::object().set("check", str(check)).set("result", str("fail")).set("detail", str(detail)));
        if (r.reason.empty()) r.reason = detail;
    };
    auto pass = [&](const char* check) { r.checks.push(Json::object().set("check", str(check)).set("result", str("pass"))); };
    std::set<std::string> known;
    for (const Json& o : observations.items()) known.insert(idOf(o));

    auto textField = [&](const Json& obj, const char* k, size_t maxLen, std::string& out) {
        const Json* v = obj.find(k);
        if (!v || !v->isString() || v->asString().empty() || v->asString().size() > maxLen) return false;
        out = v->asString();
        return true;
    };
    auto idList = [&](const Json& obj, std::vector<std::string>& out, bool needOne) {
        const Json* v = obj.find("evidence_ids");
        if (!v || !v->isArray() || v->items().size() > 6) return false;
        for (const Json& x : v->items()) {
            if (!x.isString()) return false;
            out.push_back(x.asString());
        }
        return !needOne || !out.empty();
    };

    if (!reply.isObject()) {
        fail("shape", "the assessment must be an object");
        return r;
    }
    std::string cat, side, causeText, reproduce, confidence;
    std::vector<std::string> causeIds;
    const Json* cause = reply.find("most_likely_cause");
    if (!textField(reply, "category", 32, cat) || !textField(reply, "side", 32, side) || !cause || !cause->isObject() ||
        !textField(*cause, "text", 300, causeText) || !idList(*cause, causeIds, true) ||
        !textField(reply, "reproduce", 300, reproduce) || !textField(reply, "confidence", 8, confidence)) {
        fail("shape", "category, side, most_likely_cause {text, evidence_ids}, reproduce and confidence are required");
        return r;
    }
    const Json* ruled = reply.find("ruled_out");
    const Json* next = reply.find("next_checks");
    if (!ruled || !ruled->isArray() || ruled->items().size() > 3 || !next || !next->isArray() || next->items().size() > 3 ||
        (confidence != "low" && confidence != "medium" && confidence != "high")) {
        fail("shape", "ruled_out and next_checks are lists of at most 3; confidence is low, medium or high");
        return r;
    }
    pass("shape");

    const Json* candidate = nullptr;
    for (const Json& c : candidates.items())
        if (sval(c, "category") == cat) candidate = &c;
    if (!candidate) {
        fail("category_candidate", "category '" + cat + "' is not one of the candidates the evidence supports");
        return r;
    }
    pass("category_candidate");
    bool sideOk = false;
    if (const Json* s = candidate->find("sides"))
        for (const Json& x : s->items()) sideOk = sideOk || x.asString() == side;
    if (!sideOk) fail("side", "side '" + side + "' does not fit category '" + cat + "'");
    else pass("side");
    // The side is where the cause starts; one other than the application needs evidence of it.
    bool sideLowered = false;
    if (sideOk && sideNeedsOrigin(cat, side)) {
        const auto origin = originEvidence(observations, side);
        sideLowered = std::none_of(causeIds.begin(), causeIds.end(), [&](const std::string& id) { return origin.count(id) > 0; });
    }

    std::vector<std::string> allIds = causeIds;
    for (const auto& id : causeIds)
        if (!known.count(id)) fail("evidence_exists", "evidence id '" + id + "' does not exist in this task");
    // "other" (C2 open mode) has no evidence of its own: the cause must cite some of this task's.
    bool citesSupport = cat == "unknown" || (cat == "other" && !causeIds.empty());
    if (const Json* ids = candidate->find("evidence_ids"))
        for (const Json& x : ids->items())
            citesSupport = citesSupport || std::find(causeIds.begin(), causeIds.end(), x.asString()) != causeIds.end();
    if (!citesSupport)
        fail("cause_cites_support", cat == "other" ? std::string("most_likely_cause must cite the evidence that shows the cause")
                                                   : "most_likely_cause must cite the evidence that supports '" + cat + "'");
    else pass("cause_cites_support");

    Json ruledOut = Json::array();
    for (const Json& item : ruled->items()) {
        std::string what;
        std::vector<std::string> ids;
        if (!item.isObject() || !textField(item, "cause", 200, what) || !idList(item, ids, true)) {
            fail("ruled_out", "each ruled_out item needs a cause and evidence_ids");
            continue;
        }
        const auto areas = areasOf(what);
        bool backed = false;
        for (const auto& id : ids) {
            if (!known.count(id)) {
                fail("evidence_exists", "evidence id '" + id + "' does not exist in this task");
                continue;
            }
            for (const Json& o : observations.items()) {
                if (idOf(o) != id || !isProbe(o) || probeStatus(o) != "normal") continue;
                const std::string pa = probeArea(o);
                if (areas.empty() || pa == "any" || std::find(areas.begin(), areas.end(), pa) != areas.end()) backed = true;
            }
        }
        if (!backed) fail("ruled_out", "'" + clip(what, 60) + "' is ruled out only by a probe of that area that came back normal");
        ruledOut.push(Json::object().set("cause", str(what)).set("evidence_ids", *item.find("evidence_ids")));
    }
    if (ruled->items().empty() || ruledOut.items().size() == ruled->items().size()) pass("ruled_out");

    Json nextChecks = Json::array();
    for (const Json& x : next->items()) {
        if (!x.isString() || x.asString().size() > 200) {
            fail("shape", "next_checks are texts of at most 200 characters");
            continue;
        }
        nextChecks.push(x);
    }
    // Names in the texts must be in the evidence: the cause in its cited evidence, the rest anywhere.
    const std::string cited = evidenceText(observations, causeIds);
    const std::string anyEv = evidenceText(observations, {});
    for (const auto& tok : checkableTokens(causeText))
        if (cited.find(tok) == std::string::npos) fail("names_in_evidence", "the cause names '" + tok + "', which its evidence does not show");
    std::string rest = reproduce;
    for (const Json& x : nextChecks.items()) rest += " " + x.asString();
    for (const Json& x : ruledOut.items()) rest += " " + sval(x, "cause");
    for (const auto& tok : checkableTokens(rest))
        if (anyEv.find(tok) == std::string::npos) fail("names_in_evidence", "'" + tok + "' is not in the evidence");
    if (r.reason.empty()) pass("names_in_evidence");

    if (!r.reason.empty()) return r;
    r.ok = true;
    Json a = Json::object();
    if (sideLowered) {
        r.checks.push(Json::object()
                          .set("check", str("side_origin"))
                          .set("result", str("lowered"))
                          .set("detail", str("no cited evidence shows a " + side + " origin; side set to unknown")));
        side = "unknown";
    }
    a.set("category", str(cat)).set("side", str(side));
    Json ids = Json::array();
    for (const auto& id : causeIds) ids.push(str(id));
    a.set("most_likely_cause", Json::object().set("text", str(causeText)).set("evidence_ids", std::move(ids)));
    a.set("ruled_out", std::move(ruledOut));
    a.set("reproduce", str(reproduce));
    a.set("next_checks", std::move(nextChecks));
    // "unknown" with high confidence says nothing a reader can use: it is lowered, as the rule's
    // own unknown is low (C2 dev rehearsal, 2026-12-09). Not a failure: the rest stands.
    if (cat == "unknown" && confidence != "low") {
        confidence = "low";
        r.checks.push(Json::object().set("check", str("confidence")).set("result", str("lowered")));
    }
    a.set("confidence", str(confidence));
    r.assessment = std::move(a);
    return r;
}

Json rdFacts(const Json& event, const Json& observations) {
    Json facts = Json::object();
    std::vector<std::pair<int64_t, Json>> timeline;
    auto at = [&](int64_t t, const char* source, std::string what, const std::string& id) {
        timeline.emplace_back(t, Json::object()
                                     .set("t_boot_ms", t >= 0 ? Json::integer(t) : Json())
                                     .set("source", str(source))
                                     .set("what", str(clip(what, 200)))
                                     .set("evidence_id", str(id)));
    };
    std::vector<std::string> summary;
    Json deviations = Json::array();
    Json probes = Json::object();
    const std::string unit = sval(event, "resource_id");

    const Json* evData = event.find("data");
    if (const Json* pc = evData ? evData->find("program_changed") : nullptr) {
        const std::string was = sval(*pc, "learned_from"), now = sval(*pc, "now");
        summary.push_back((was == now ? "the program " + clip(now, 80) + " is not the one the baseline was learned from"
                                      : "the unit runs " + clip(now, 80) + ", the baseline was learned from " + clip(was, 80)) +
                          "; its log is not watched until the baseline is learned again");
    }
    if (const Json* cc = evData ? evData->find("config_changed") : nullptr) {
        std::string s = "the unit was started with a configuration that differs from the snapshot of " + sval(*cc, "snapshot_learned_at");
        const Json* ds = cc->find("differences");
        const int64_t total = ival(*cc, "total");
        if (ds && ds->isArray() && !ds->items().empty() && ds->items().front().isString()) s += ": " + clip(ds->items().front().asString(), 160);
        if (total > 1) s += " (and " + std::to_string(total - 1) + " more)";
        summary.push_back(s);
    }
    for (const Json* o : obsOf(observations, "get_app_log_deviation")) {
        const Json& d = dataOf(*o);
        const Json* check = d.find("check");
        if (!check) continue;
        const int64_t start = ival(d, "run_start_boot_ms", -1);
        const std::string id = idOf(*o);
        at(start, "app_log", "run started (pid " + std::to_string(ival(d, "run_pid")) + ")", id);
        if (const Json* sp = check->find("spine")) {
            const int64_t steps = ival(*sp, "steps"), reached = ival(*sp, "reached");
            if (const std::string* last = sget(*sp, "last_reached"))
                at(start >= 0 ? start + ival(*sp, "last_reached_ms") : -1, "app_log",
                   "last init step reached (" + std::to_string(reached) + " of " + std::to_string(steps) + "): " + *last, id);
            if (reached < steps)
                summary.push_back("init reached " + std::to_string(reached) + " of " + std::to_string(steps) + " steps" +
                                  (sget(*sp, "last_reached") ? " (last: " + clip(*sget(*sp, "last_reached"), 60) + ")" : ""));
        }
        if (const Json* devs = check->find("deviations")) {
            for (const Json& dv : devs->items()) {
                if (deviations.items().size() < 10) deviations.push(dv);
                int64_t t = ival(dv, "first_ms", ival(dv, "last_ms", -1));
                const std::string k = sval(dv, "kind");
                std::string what = k + ": " + devTemplate(dv);
                if (k == "spine_stopped") what = "init stopped after: " + sval(dv, "after");
                if (k == "spine_slow") t = -1;
                at(t >= 0 && start >= 0 ? start + t : -1, "app_log", what, id);
            }
            size_t n = devs->items().size();
            if (n) summary.push_back(std::to_string(n) + " log deviation(s) from the normal runs");
        }
    }
    for (const Json* o : obsOf(observations, "get_service_status")) {
        const Json& d = dataOf(*o);
        std::string s = "service " + sval(d, "service_id") + " is " + sval(d, "active_state");
        if (!sval(d, "result").empty() && sval(d, "result") != "success") s += " (result " + sval(d, "result") + ")";
        if (ival(d, "restarts") > 0) s += ", restarted " + std::to_string(ival(d, "restarts")) + " time(s)";
        at(-1, "service", s, idOf(*o));
        if (sval(d, "active_state") == "failed" || (!sval(d, "result").empty() && sval(d, "result") != "success"))
            summary.push_back(s);
    }
    for (const Json* o : obsOf(observations, "get_connection_timeline")) {
        const Json& d = dataOf(*o);
        const bool boot = sval(d, "time_base") == "boot";
        auto ms = [&](const Json& j, const char* k) -> int64_t {
            const Json* v = j.find(k);
            return boot && v && v->isNumber() ? static_cast<int64_t>(v->asDouble() * 1000) : -1;
        };
        if (const Json* fs = d.find("findings")) {
            for (const Json& f : fs->items()) {
                const std::string k = sval(f, "kind");
                if (k == "stale_connection_reset") {
                    at(ms(f, "stale_first_s"), "connection", "peer " + sval(f, "peer") + " sent on a connection this host no longer knew", idOf(*o));
                    at(ms(f, "reset_s"), "connection", "this host reset the stale connection", idOf(*o));
                    if (const Json* r = f.find("reconnect"); r && r->isObject())
                        at(ms(*r, "syn_s"), "connection", "the peer opened a new connection", idOf(*o));
                    if (!beforeRun(d, f, runStartBootMs(event, observations)))
                        summary.push_back("peer " + sval(f, "peer") + " kept using a connection this host no longer knew, until reset");
                } else if (k == "connection_refused") {
                    at(ms(f, "first_s"), "connection",
                       std::to_string(ival(f, "count")) + " connection(s) from " + sval(f, "peer") + " refused (nothing listening)", idOf(*o));
                } else if (k == "late_close") {
                    at(ms(f, "at_s"), "connection",
                       "peer " + sval(f, "peer") + " finished closing an old connection (its FIN arrived after the restart); reset", idOf(*o));
                } else if (k == "peer_reset") {
                    at(ms(f, "at_s"), "connection", "peer " + sval(f, "peer") + " aborted the connection", idOf(*o));
                } else if (k == "local_reset") {
                    at(ms(f, "at_s"), "connection", "this host aborted the connection with " + sval(f, "peer"), idOf(*o));
                }
            }
        }
    }
    // What the unit is configured to do and what changed (P1). The rule's assessment does not use it.
    for (const Json* o : obsOf(observations, "get_unit_config")) {
        const Json& d = dataOf(*o);
        if (!facts.find("config") && d.find("findings"))
            facts.set("config", Json::object().set("evidence_id", str(idOf(*o))).set("snapshot", *d.find("snapshot")).set("findings", *d.find("findings")));
        if (const Json* ms = d.find("systemd_messages"))
            for (const Json& m : ms->items()) {
                const int64_t n = ival(m, "count");
                at(ival(m, "last_boot_ms", -1), "systemd", sval(m, "text") + (n > 1 ? " (" + std::to_string(n) + " times)" : ""), idOf(*o));
            }
    }
    std::vector<std::string> abnormal;
    for (const Json& o : observations.items()) {
        if (!isProbe(o) || !ok(o)) continue;
        const Json& d = dataOf(o);
        const std::string area = probeArea(o);
        const std::string key = toolOf(o) == "probe_kernel_log" ? "kernel_log_" + area : area;
        Json p = Json::object();
        p.set("evidence_id", str(idOf(o))).set("status", d.find("status") ? *d.find("status") : Json());
        if (const Json* f = d.find("findings")) p.set("findings", *f);
        probes.set(key, std::move(p));
        if (sval(d, "status") == "abnormal") {
            abnormal.push_back(key);
            at(-1, "probe", toolOf(o) + ": " + firstFinding(o), idOf(o));
        }
        if (toolOf(o) == "probe_kernel_log")
            if (const Json* ls = d.find("lines"))
                for (const Json& l : ls->items())
                    if (ival(l, "t_boot_ms", -1) >= ival(d, "since_boot_ms", 0))
                        at(ival(l, "t_boot_ms", -1), "kernel", sval(l, "text"), idOf(o));
    }
    if (!abnormal.empty()) {
        std::string s = "probes found problems: ";
        for (size_t i = 0; i < abnormal.size(); ++i) s += (i ? ", " : "") + abnormal[i];
        summary.push_back(s);
    }
    std::stable_sort(timeline.begin(), timeline.end(), [](const auto& a, const auto& b) {
        if ((a.first < 0) != (b.first < 0)) return a.first >= 0;  // untimed entries last
        return a.first < b.first;
    });
    Json tl = Json::array();
    for (auto& e : timeline) {
        if (tl.items().size() >= 30) break;
        tl.push(std::move(e.second));
    }
    std::string s = unit.empty() ? std::string("anomaly") : unit;
    s += ": ";
    if (summary.empty()) s += "no deviation found in the evidence";
    for (size_t i = 0; i < summary.size() && i < 4; ++i) s += (i ? "; " : "") + summary[i];
    facts.set("summary", str(clip(s, 400)));
    facts.set("timeline", std::move(tl));
    facts.set("deviations", std::move(deviations));
    facts.set("probes", std::move(probes));
    return facts;
}

Json compactEvidence(const Json& event, const Json& observations) {
    Json out = Json::array();
    const int64_t runStart = runStartBootMs(event, observations);
    for (const Json& o : observations.items()) {
        Json c = Json::object();
        c.set("evidence_id", str(idOf(o))).set("tool", str(toolOf(o)));
        if (!ok(o)) {
            c.set("status", str(sval(o, "status"))).set("error", str(clip(sval(o, "error"), 120)));
            out.push(std::move(c));
            continue;
        }
        const Json& d = dataOf(o);
        const std::string t = toolOf(o);
        if (isProbe(o)) {
            c.set("area", str(probeArea(o)));
            c.set("result", d.find("status") ? *d.find("status") : Json());
            if (const Json* f = d.find("findings")) c.set("findings", *f);
            if (t == "probe_kernel_log") {
                Json lines = Json::array();
                if (const Json* ls = d.find("lines"))
                    for (const Json& l : ls->items())
                        if (lines.items().size() < 5 && ival(l, "t_boot_ms", -1) >= ival(d, "since_boot_ms", 0))
                            lines.push(str(clip(sval(l, "text"), 120)));
                c.set("untrusted_recent_lines", std::move(lines));
            }
        } else if (t == "get_app_log_deviation") {
            if (const Json* ch = d.find("check")) {
                if (const Json* sp = ch->find("spine")) {
                    Json s = Json::object();
                    s.set("steps", Json::integer(ival(*sp, "steps"))).set("reached", Json::integer(ival(*sp, "reached")));
                    if (const std::string* l = sget(*sp, "last_reached")) s.set("last_reached", str(clip(*l, 100)));
                    if (const Json* th = sp->find("then")) s.set("untrusted_then", *th);
                    c.set("init", std::move(s));
                }
                Json devs = Json::array();
                if (const Json* ds = ch->find("deviations"))
                    for (const Json& dv : ds->items()) {
                        if (devs.items().size() >= 8) break;
                        Json x = Json::object();
                        for (const char* k : {"kind", "level", "template", "after", "from", "to", "key", "took_ms",
                                              "baseline_max_ms", "count", "worst", "worst_per_s", "missing_steps"})
                            if (const Json* v = dv.find(k); v && !v->isNull())
                                x.set(k, v->isString() ? str(clip(v->asString(), 100)) : *v);
                        x.set("areas", [&] {
                            Json a = Json::array();
                            for (const auto& s : deviationAreas(dv)) a.push(str(s));
                            return a;
                        }());
                        devs.push(std::move(x));
                    }
                c.set("untrusted_log_deviations", std::move(devs));
            }
        } else if (t == "get_connection_timeline") {
            if (const Json* f = d.find("findings"); f && f->isArray()) {
                // Only this run's findings: the capture covers the whole boot, so in C2 nearly every
                // finding came from an earlier fault. The rule already skipped those; the model now
                // gets only their count.
                Json current = Json::array();
                int64_t earlier = 0;
                for (const Json& x : f->items()) {
                    if (beforeRun(d, x, runStart))
                        ++earlier;
                    else
                        current.push(x);
                }
                c.set("findings_total", Json::integer(static_cast<int64_t>(current.items().size())));
                if (earlier > 0) c.set("findings_before_run", Json::integer(earlier));
                c.set("findings", summarizeConnectionFindings(current));
            }
            c.set("connections_total", Json::integer(ival(d, "connections_total")));
        } else if (t == "get_service_status") {
            for (const char* k : {"service_id", "active_state", "sub_state", "result", "exec_main_status", "restarts"})
                if (const Json* v = d.find(k)) c.set(k, *v);
            if (const Json* l = d.find("limits"); l && l->isObject() && !l->members().empty()) c.set("limits", *l);
            if (const Json* dr = d.find("drop_ins"); dr && dr->isArray() && !dr->items().empty()) c.set("drop_ins", *dr);
        } else if (t == "get_service_dependencies") {
            c.set("service_id", d.find("service_id") ? *d.find("service_id") : Json());
            Json deps = Json::array();
            if (const Json* ds = d.find("dependencies"); ds && ds->isArray())
                for (const Json& x : ds->items()) {
                    Json y = Json::object();
                    for (const char* k : {"unit", "relation", "active_state", "result"})
                        if (const Json* v = x.find(k)) y.set(k, *v);
                    deps.push(std::move(y));
                }
            c.set("dependencies", std::move(deps));
        } else if (t == "get_process_stats") {
            Json ps = Json::array();
            if (const Json* p = d.find("processes"))
                for (const Json& x : p->items()) {
                    if (ps.items().size() >= 3) break;
                    Json y = Json::object();
                    for (const char* k : {"pid", "comm", "cpu_pct_core", "rss_kb", "usual_rss_kb"})  // usual: §12.1 H
                        if (const Json* v = x.find(k)) y.set(k, *v);
                    ps.push(std::move(y));
                }
            c.set("sort_by", d.find("sort_by") ? *d.find("sort_by") : Json()).set("processes", std::move(ps));
        } else if (t == "get_system_snapshot") {
            if (const Json* m = d.find("memory")) {
                Json y = Json::object();
                for (const char* k : {"total_kb", "available_kb"})
                    if (const Json* v = m->find(k)) y.set(k, *v);
                c.set("memory", std::move(y));
            }
            if (const Json* cpu = d.find("cpu"))
                if (const Json* b = cpu->find("busy_pct")) c.set("cpu_busy_pct", *b);
        } else if (t == "get_unit_config") {
            const Json view = compactUnitConfig(d);
            for (const auto& [k, v] : view.members()) c.set(k, v);
        } else if (t == "get_service_logs") {
            c.set("untrusted_log_lines", d.find("lines") ? *d.find("lines") : Json::array());
        }
        out.push(std::move(c));
    }
    return out;
}

}  // namespace edgeagent::investigate
