#include "edgeagent/actions/helper_core.hpp"

#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <sstream>

#include "edgeagent/ipc/cancel.hpp"
#include "edgeagent/ipc/frame.hpp"

namespace edgeagent::actions {

namespace {

constexpr size_t kMaxNonces = 512;

bool isUnitName(const std::string& s) {
    if (s.size() < 9 || s.size() > 96) return false;
    if (s.compare(s.size() - 8, 8, ".service") != 0) return false;
    return std::all_of(s.begin(), s.end(), [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.' || c == '@';
    });
}

bool isToken(const std::string& s, size_t minLen, size_t maxLen) {
    if (s.size() < minLen || s.size() > maxLen) return false;
    return std::all_of(s.begin(), s.end(),
                       [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_'; });
}

bool intField(const Json& j, const char* key, int64_t lo, int64_t hi, int64_t& out, std::string& error) {
    const Json* v = j.find(key);
    if (!v) return true;  // optional, keeps the default
    if (!v->isInt() || v->asInt() < lo || v->asInt() > hi) {
        error = std::string(key) + " must be an integer " + std::to_string(lo) + ".." + std::to_string(hi);
        return false;
    }
    out = v->asInt();
    return true;
}

Json stateJson(const tools::UnitProps& p) {
    Json j = Json::object();
    for (const char* k : {"ActiveState", "SubState", "Result", "MainPID", "NRestarts"}) {
        auto it = p.find(k);
        if (it != p.end()) j.set(k, Json::string(it->second));
    }
    return j;
}

std::string prop(const tools::UnitProps& p, const char* k) {
    auto it = p.find(k);
    return it == p.end() ? "" : it->second;
}

}  // namespace

bool parseHelperConfig(const Json& j, HelperConfig& out, std::string& error) {
    if (!j.isObject()) {
        error = "config must be an object";
        return false;
    }
    static const char* known[] = {"version", "agentd_uid", "agentd_user", "units", "cooldown_s", "max_per_hour",
                                  "cpu_min_pct", "memory_min_mib", "restart_timeout_s", "model_unit",
                                  "model_min_available_mib", "model_starts_per_hour"};
    for (const auto& m : j.members()) {
        if (std::find_if(std::begin(known), std::end(known), [&](const char* k) { return m.first == k; }) ==
            std::end(known)) {
            error = "unknown key " + m.first;
            return false;
        }
    }
    const Json* version = j.find("version");
    if (!version || !version->isInt() || version->asInt() != 1) {
        error = "version must be 1";
        return false;
    }
    int64_t uid = -1;
    if (!intField(j, "agentd_uid", 0, 2147483647, uid, error)) return false;
    const std::string* user = j.findString("agentd_user");
    if ((uid < 0) == (user == nullptr) || (user && !isToken(*user, 1, 32))) {
        error = "exactly one of agentd_uid or agentd_user (a user name) is required";
        return false;
    }
    if (user) {
        out.agentd_user = *user;
    } else {
        out.agentd_uid = static_cast<uid_t>(uid);
    }
    const Json* units = j.find("units");
    if (!units || !units->isArray() || units->items().empty() || units->items().size() > 16) {
        error = "units must be an array of 1..16 unit names";
        return false;
    }
    out.units.clear();
    for (const Json& u : units->items()) {
        if (!u.isString() || !isUnitName(u.asString())) {
            error = "units: not a .service unit name";
            return false;
        }
        out.units.push_back(u.asString());
    }
    if (!intField(j, "cooldown_s", 0, 86400, out.cooldown_s, error)) return false;
    if (!intField(j, "max_per_hour", 1, 60, out.max_per_hour, error)) return false;
    int64_t cpu = static_cast<int64_t>(out.cpu_min_pct);
    if (!intField(j, "cpu_min_pct", 1, 800, cpu, error)) return false;
    out.cpu_min_pct = static_cast<double>(cpu);
    if (!intField(j, "memory_min_mib", 1, 4096, out.memory_min_mib, error)) return false;
    if (!intField(j, "restart_timeout_s", 1, 120, out.restart_timeout_s, error)) return false;
    if (const Json* m = j.find("model_unit")) {
        if (!m->isString() || !isUnitName(m->asString())) {
            error = "model_unit: not a .service unit name";
            return false;
        }
        if (std::find(out.units.begin(), out.units.end(), m->asString()) != out.units.end()) {
            error = "model_unit must not also be a restart_service unit";
            return false;
        }
        out.model_unit = m->asString();
    }
    if (!intField(j, "model_min_available_mib", 64, 4096, out.model_min_available_mib, error)) return false;
    if (!intField(j, "model_starts_per_hour", 1, 120, out.model_starts_per_hour, error)) return false;
    return true;
}

bool parseActionRequest(const Json& j, ActionRequest& out, std::string& error) {
    if (!j.isObject()) {
        error = "request must be an object";
        return false;
    }
    static const char* known[] = {"version", "type", "action_id", "task_id", "unit", "reason", "nonce"};
    for (const auto& m : j.members()) {
        if (std::find_if(std::begin(known), std::end(known), [&](const char* k) { return m.first == k; }) ==
            std::end(known)) {
            error = "unknown key " + m.first;
            return false;
        }
    }
    const Json* version = j.find("version");
    if (!version || !version->isInt() || version->asInt() != 1) {
        error = "version must be 1";
        return false;
    }
    const std::string* type = j.findString("type");
    if (!type || (*type != "restart_service" && *type != "start_model" && *type != "stop_model")) {
        error = "type must be restart_service, start_model or stop_model";
        return false;
    }
    out.type = *type;
    if (out.type != "restart_service") {
        // The model unit is fixed by the helper's config: a model request names no unit.
        if (j.find("unit") || j.find("reason")) {
            error = out.type + " takes no unit or reason";
            return false;
        }
        const std::string* a = j.findString("action_id");
        const std::string* t = j.findString("task_id");
        const std::string* n = j.findString("nonce");
        if (!a || !t || !n || !isToken(*a, 1, 80) || !isToken(*t, 1, 80)) {
            error = "action_id/task_id: 1..80 of [A-Za-z0-9_-]";
            return false;
        }
        if (!isToken(*n, 16, 64)) {
            error = "nonce: 16..64 of [A-Za-z0-9_-]";
            return false;
        }
        out.action_id = *a;
        out.task_id = *t;
        out.nonce = *n;
        return true;
    }
    auto str = [&](const char* k, std::string& dst) {
        const std::string* s = j.findString(k);
        if (!s) {
            error = std::string(k) + " must be a string";
            return false;
        }
        dst = *s;
        return true;
    };
    if (!str("action_id", out.action_id) || !str("task_id", out.task_id) || !str("unit", out.unit) ||
        !str("reason", out.reason) || !str("nonce", out.nonce)) {
        return false;
    }
    if (!isToken(out.action_id, 1, 80) || !isToken(out.task_id, 1, 80)) {
        error = "action_id/task_id: 1..80 of [A-Za-z0-9_-]";
        return false;
    }
    if (!isUnitName(out.unit)) {
        error = "unit: not a .service unit name";
        return false;
    }
    if (out.reason != "failed" && out.reason != "cpu" && out.reason != "memory") {
        error = "reason must be failed, cpu or memory";
        return false;
    }
    if (!isToken(out.nonce, 16, 64)) {
        error = "nonce: 16..64 of [A-Za-z0-9_-]";
        return false;
    }
    return true;
}

HelperCore::HelperCore(HelperConfig config, HelperSystem& system, std::string stateFile)
    : config_(std::move(config)), system_(system), stateFile_(std::move(stateFile)) {
    load();
}

void HelperCore::load() {
    if (stateFile_.empty()) return;
    std::ifstream f(stateFile_);
    if (!f) return;
    std::stringstream ss;
    ss << f.rdbuf();
    JsonParseResult p = parseJson(ss.str());
    if (!p.ok || !p.value.isObject()) return;
    const Json* units = p.value.find("history");
    for (const auto& m : units && units->isObject() ? units->members() : std::vector<Json::Member>{}) {
        std::vector<int64_t>& h = history_[m.first];
        for (const Json& t : m.second.isArray() ? m.second.items() : std::vector<Json>{}) {
            if (t.isInt()) h.push_back(t.asInt());
        }
    }
}

bool HelperCore::save() {
    if (stateFile_.empty()) return true;
    Json units = Json::object();
    for (const auto& [unit, times] : history_) {
        Json a = Json::array();
        for (int64_t t : times) a.push(Json::integer(t));
        units.set(unit, std::move(a));
    }
    Json root = Json::object();
    root.set("version", Json::integer(1)).set("history", std::move(units));
    const std::string tmp = stateFile_ + ".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc);
        if (!f) return false;
        f << root.dump() << '\n';
        f.flush();
        if (!f) return false;
    }
    return std::rename(tmp.c_str(), stateFile_.c_str()) == 0;
}

bool HelperCore::preconditionHolds(const ActionRequest& r, const tools::UnitProps& before, std::string& detail) {
    const std::string active = prop(before, "ActiveState");
    const std::string result = prop(before, "Result");
    if (r.reason == "failed") {
        const bool down = active == "failed" || (active == "inactive" && !result.empty() && result != "success");
        if (!down) detail = "unit is " + active + " (result " + result + "), not failed";
        return down;
    }
    if (active != "active") {
        detail = "unit is " + active + ", not active";
        return false;
    }
    if (r.reason == "cpu") {
        uint64_t a = 0;
        uint64_t b = 0;
        if (!system_.cpuUsageUsec(r.unit, a)) {
            detail = "cgroup cpu.stat unreadable";
            return false;
        }
        system_.sleepMs(1000);
        if (!system_.cpuUsageUsec(r.unit, b) || b < a) {
            detail = "cgroup cpu.stat unreadable";
            return false;
        }
        const double pct = static_cast<double>(b - a) / 10000.0;  // usec per 1 s -> % of one core
        char buf[96];
        std::snprintf(buf, sizeof(buf), "unit CPU %.1f%% of one core (minimum %.0f%%)", pct, config_.cpu_min_pct);
        detail = buf;
        return pct >= config_.cpu_min_pct;
    }
    uint64_t bytes = 0;
    if (!system_.memoryCurrent(r.unit, bytes)) {
        detail = "cgroup memory.current unreadable";
        return false;
    }
    const int64_t mib = static_cast<int64_t>(bytes / (1024 * 1024));
    detail = "unit memory " + std::to_string(mib) + " MiB (minimum " + std::to_string(config_.memory_min_mib) + ")";
    return mib >= config_.memory_min_mib;
}

Json HelperCore::handle(const Json& request, uid_t peerUid) {
    Json out = Json::object();
    out.set("version", Json::integer(1)).set("type", Json::string("action_result"));
    if (const std::string* id = request.isObject() ? request.findString("action_id") : nullptr) {
        out.set("action_id", Json::string(id->substr(0, 80)));
    }
    auto finish = [&](const char* status, const std::string& code, const std::string& detail) {
        out.set("status", Json::string(status)).set("code", Json::string(code)).set("detail", Json::string(detail));
        return out;
    };
    // 1. Who is asking.
    if (peerUid != config_.agentd_uid) {
        return finish("denied", "peer_not_allowed", "caller uid " + std::to_string(peerUid) + " is not agentd");
    }
    // 2. A well-formed, typed request.
    ActionRequest r;
    std::string err;
    if (!parseActionRequest(request, r, err)) return finish("denied", "bad_request", err);
    // 3. The helper's own allow-list, independent of agentd's policy.
    if (r.type == "restart_service" &&
        std::find(config_.units.begin(), config_.units.end(), r.unit) == config_.units.end()) {
        return finish("denied", "unit_not_allowed", r.unit + " is not in the helper allow-list");
    }
    // 4. Single-use nonce: a replayed request is refused even if everything else holds.
    if (std::find(nonces_.begin(), nonces_.end(), r.nonce) != nonces_.end()) {
        return finish("denied", "replay", "nonce already used");
    }
    nonces_.push_back(r.nonce);
    if (nonces_.size() > kMaxNonces) nonces_.pop_front();
    if (r.type != "restart_service") return handleModel(r, out);
    // 5. Rate limits (restart loops).
    const int64_t now = system_.wallSeconds();
    std::vector<int64_t>& h = history_[r.unit];
    h.erase(std::remove_if(h.begin(), h.end(), [&](int64_t t) { return t < now - 3600 || t > now + 60; }), h.end());
    if (!h.empty() && now - h.back() < config_.cooldown_s) {
        return finish("denied", "cooldown",
                      "last restart " + std::to_string(now - h.back()) + " s ago (cooldown " +
                          std::to_string(config_.cooldown_s) + " s)");
    }
    if (static_cast<int64_t>(h.size()) >= config_.max_per_hour) {
        return finish("denied", "rate_limit", std::to_string(h.size()) + " restarts in the last hour");
    }
    // 6. The unit must objectively need it, checked here, not taken from agentd.
    tools::UnitProps before;
    if (!system_.unitState(r.unit, before, err)) return finish("failed", "state_unavailable", err);
    out.set("before", stateJson(before));
    std::string detail;
    if (!preconditionHolds(r, before, detail)) return finish("denied", "precondition_failed", detail);
    // 7. Record, then act: a crash during the restart still counts against the limits.
    h.push_back(now);
    if (!save()) {
        h.pop_back();
        return finish("failed", "state_unwritable", "restart history could not be saved; not acting");
    }
    if (!system_.unitCommand("restart", r.unit, config_.restart_timeout_s * 1000, err)) {
        tools::UnitProps after;
        std::string e2;
        if (system_.unitState(r.unit, after, e2)) out.set("after", stateJson(after));
        return finish("failed", "restart_failed", err);
    }
    tools::UnitProps after;
    if (system_.unitState(r.unit, after, err)) out.set("after", stateJson(after));
    return finish("done", "restarted", detail);
}

Json HelperCore::handleModel(const ActionRequest& r, Json out) {
    auto finish = [&](const char* status, const std::string& code, const std::string& detail) {
        out.set("status", Json::string(status)).set("code", Json::string(code)).set("detail", Json::string(detail));
        return out;
    };
    if (config_.model_unit.empty()) return finish("denied", "not_configured", "no model_unit in the helper config");
    const std::string& unit = config_.model_unit;
    tools::UnitProps before;
    std::string err;
    if (!system_.unitState(unit, before, err)) return finish("failed", "state_unavailable", err);
    out.set("before", stateJson(before));
    const std::string active = prop(before, "ActiveState");
    const bool running = active == "active" || active == "activating" || active == "reloading";
    if (r.type == "stop_model") {
        // Always allowed: stopping the agent's own model only gives resources back.
        if (!running) return finish("done", "not_running", unit + " is " + active);
        if (!system_.unitCommand("stop", unit, config_.restart_timeout_s * 1000, err)) {
            return finish("failed", "stop_failed", err);
        }
        tools::UnitProps after;
        if (system_.unitState(unit, after, err)) out.set("after", stateJson(after));
        return finish("done", "stopped", "");
    }
    if (running) return finish("done", "already_running", unit + " is " + active);
    // The helper's own admission check: agentd's memory reading is not taken on trust.
    int64_t avail = 0;
    if (!system_.memAvailableMib(avail)) return finish("failed", "meminfo_unavailable", "cannot read MemAvailable");
    const std::string mem = "MemAvailable " + std::to_string(avail) + " MiB (minimum " +
                            std::to_string(config_.model_min_available_mib) + ")";
    if (avail < config_.model_min_available_mib) return finish("denied", "precondition_failed", mem);
    const int64_t now = system_.wallSeconds();
    std::vector<int64_t>& h = history_["model:" + unit];
    h.erase(std::remove_if(h.begin(), h.end(), [&](int64_t t) { return t < now - 3600 || t > now + 60; }), h.end());
    if (static_cast<int64_t>(h.size()) >= config_.model_starts_per_hour) {
        return finish("denied", "rate_limit", std::to_string(h.size()) + " model starts in the last hour");
    }
    h.push_back(now);
    if (!save()) {
        h.pop_back();
        return finish("failed", "state_unwritable", "start history could not be saved; not acting");
    }
    if (!system_.unitCommand("start", unit, config_.restart_timeout_s * 1000, err)) {
        return finish("failed", "start_failed", err);
    }
    tools::UnitProps after;
    if (system_.unitState(unit, after, err)) out.set("after", stateJson(after));
    return finish("done", "started", mem);
}

// ---- LinuxHelperSystem --------------------------------------------------------------

bool LinuxHelperSystem::unitState(const std::string& unit, tools::UnitProps& props, std::string& error) {
    const tools::CommandResult c =
        tools::runCapture({systemctl_, "show", unit, "--no-pager", "-p", "ActiveState", "-p", "SubState", "-p",
                           "Result", "-p", "MainPID", "-p", "NRestarts", "-p", "LoadState"},
                          ipc::monotonicMs() + 5000, nullptr, 8192);
    if (!c.exited || c.exit_code != 0) {
        error = "systemctl show failed";
        return false;
    }
    std::vector<tools::UnitProps> blocks = tools::parseSystemctlShow(c.out);
    if (blocks.empty()) {
        error = "systemctl show: no output";
        return false;
    }
    props = blocks.front();
    if (prop(props, "LoadState") == "not-found") {
        error = unit + " not found";
        return false;
    }
    return true;
}

bool LinuxHelperSystem::cpuUsageUsec(const std::string& unit, uint64_t& usec) {
    std::ifstream f(cgroupRoot_ + "/system.slice/" + unit + "/cpu.stat");
    std::string key;
    uint64_t value = 0;
    while (f >> key >> value) {
        if (key == "usage_usec") {
            usec = value;
            return true;
        }
    }
    return false;
}

bool LinuxHelperSystem::memoryCurrent(const std::string& unit, uint64_t& bytes) {
    std::ifstream f(cgroupRoot_ + "/system.slice/" + unit + "/memory.current");
    return static_cast<bool>(f >> bytes);
}

void LinuxHelperSystem::sleepMs(int64_t ms) { ipc::sleepUntil(ipc::monotonicMs() + ms, nullptr); }

bool LinuxHelperSystem::unitCommand(const std::string& verb, const std::string& unit, int64_t timeoutMs,
                                    std::string& error) {
    if (verb != "restart" && verb != "start" && verb != "stop") {
        error = "unsupported verb";
        return false;
    }
    const tools::CommandResult c =
        tools::runCapture({systemctl_, verb, unit}, ipc::monotonicMs() + timeoutMs, nullptr, 4096);
    if (c.timed_out) {
        error = "systemctl " + verb + " timed out";
        return false;
    }
    if (!c.exited || c.exit_code != 0) {
        error = "systemctl " + verb + " exited " + std::to_string(c.exit_code);
        return false;
    }
    return true;
}

bool LinuxHelperSystem::memAvailableMib(int64_t& mib) {
    std::ifstream f("/proc/meminfo");
    std::string key;
    int64_t kb = 0;
    std::string unitText;
    while (f >> key >> kb >> unitText) {
        if (key == "MemAvailable:") {
            mib = kb / 1024;
            return true;
        }
    }
    return false;
}

int64_t LinuxHelperSystem::wallSeconds() {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<int64_t>(ts.tv_sec);
}

}  // namespace edgeagent::actions
