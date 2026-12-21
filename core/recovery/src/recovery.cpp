#include "edgeagent/recovery/recovery.hpp"

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <set>
#include <sstream>

#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/policy/grounding.hpp"

namespace edgeagent::recovery {

namespace {

constexpr int64_t kHelperDeadlineMs = 40000;  // helper: CPU sample 1 s + restart timeout 30 s + margin
constexpr int64_t kToolDeadlineMs = 5000;
constexpr double kCpuDominantPct = 50.0;      // same thresholds as the rules and grounding
constexpr int64_t kRssDominantKb = 256 * 1024;

Json str(const std::string& s) { return Json::string(s); }

bool isAgentProcess(const std::string& comm) { return comm == "llama-server" || comm == "agentd"; }

int64_t intField(const Json& j, const char* key, int64_t fallback) {
    const Json* v = j.find(key);
    return v && v->isInt() ? v->asInt() : fallback;
}

std::string randomHex(size_t bytes) {
    std::string out;
    std::ifstream f("/dev/urandom", std::ios::binary);
    static const char* hex = "0123456789abcdef";
    for (size_t i = 0; i < bytes && f; ++i) {
        const int c = f.get();
        if (c < 0) break;
        out.push_back(hex[(c >> 4) & 0xf]);
        out.push_back(hex[c & 0xf]);
    }
    return out;
}

std::string stateText(const Json& data) {
    auto g = [&](const char* k) { return data.findString(k) ? *data.findString(k) : std::string("?"); };
    return g("active_state") + "/" + g("sub_state") + " (result " + g("result") + ")";
}

}  // namespace

// ---- policy ---------------------------------------------------------------------------

bool parseRecoveryPolicy(const Json& j, RecoveryPolicy& out, std::string& error) {
    if (!j.isObject()) {
        error = "policy must be an object";
        return false;
    }
    for (const auto& m : j.members()) {
        if (m.first != "version" && m.first != "restart_service") {
            error = "unknown key " + m.first;
            return false;
        }
    }
    const Json* version = j.find("version");
    if (!version || !version->isInt() || version->asInt() != 1) {
        error = "version must be 1";
        return false;
    }
    const Json* rs = j.find("restart_service");
    if (!rs || !rs->isObject()) {
        error = "restart_service must be an object";
        return false;
    }
    static const char* known[] = {"units",    "max_attempts_per_incident", "cooldown_s",
                                  "verify_timeout_s", "stable_s", "allow_model_diagnosis", "approval_ttl_s"};
    for (const auto& m : rs->members()) {
        if (std::find_if(std::begin(known), std::end(known), [&](const char* k) { return m.first == k; }) ==
            std::end(known)) {
            error = "restart_service: unknown key " + m.first;
            return false;
        }
    }
    const Json* units = rs->find("units");
    if (!units || !units->isObject() || units->members().size() > 16) {
        error = "restart_service.units must be an object of at most 16 units";
        return false;
    }
    out.units.clear();
    for (const auto& [unit, perm] : units->members()) {
        if (unit.size() < 9 || unit.size() > 96 || unit.compare(unit.size() - 8, 8, ".service") != 0) {
            error = "restart_service.units: " + unit + " is not a .service unit";
            return false;
        }
        const std::string p = perm.isString() ? perm.asString() : "";
        if (p == "auto") {
            out.units[unit] = Permission::kAuto;
        } else if (p == "approval") {
            out.units[unit] = Permission::kApproval;
        } else if (p == "deny") {
            out.units[unit] = Permission::kDeny;
        } else {
            error = "restart_service.units." + unit + " must be auto, approval or deny";
            return false;
        }
    }
    auto num = [&](const char* k, int64_t lo, int64_t hi, int64_t def, int64_t& dst) {
        const Json* v = rs->find(k);
        if (!v) {
            dst = def;
            return true;
        }
        if (!v->isInt() || v->asInt() < lo || v->asInt() > hi) {
            error = std::string("restart_service.") + k + " must be an integer " + std::to_string(lo) + ".." +
                    std::to_string(hi);
            return false;
        }
        dst = v->asInt();
        return true;
    };
    int64_t attempts = 0, cooldown = 0, verify = 0, stable = 0, ttl = 0;
    if (!num("max_attempts_per_incident", 0, 3, 1, attempts) || !num("cooldown_s", 0, 86400, 300, cooldown) ||
        !num("verify_timeout_s", 5, 120, 30, verify) || !num("stable_s", 0, 60, 5, stable) ||
        !num("approval_ttl_s", 30, 86400, 600, ttl)) {
        return false;
    }
    if (stable * 1000 >= verify * 1000) {
        error = "restart_service.stable_s must be shorter than verify_timeout_s";
        return false;
    }
    out.max_attempts_per_incident = static_cast<int>(attempts);
    out.cooldown_ms = cooldown * 1000;
    out.verify_timeout_ms = verify * 1000;
    out.stable_ms = stable * 1000;
    out.approval_ttl_ms = ttl * 1000;
    if (const Json* m = rs->find("allow_model_diagnosis")) {
        if (!m->isBool()) {
            error = "restart_service.allow_model_diagnosis must be a boolean";
            return false;
        }
        out.allow_model_diagnosis = m->asBool();
    }
    return true;
}

bool loadRecoveryPolicy(const std::string& path, RecoveryPolicy& out, std::string& error) {
    std::ifstream f(path);
    if (!f) {
        error = "cannot read " + path;
        return false;
    }
    std::stringstream ss;
    ss << f.rdbuf();
    JsonParseResult p = parseJson(ss.str());
    if (!p.ok) {
        error = path + ": " + p.error;
        return false;
    }
    return parseRecoveryPolicy(p.value, out, error);
}

// ---- audit ----------------------------------------------------------------------------

bool AuditLog::append(const Json& record) {
    Json r = record;
    r.set("mono_ms", Json::integer(ipc::monotonicMs()));
    const std::string line = r.dump() + "\n";
    std::lock_guard<std::mutex> lock(mu_);
    const int fd = open(path_.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0640);
    if (fd < 0) return false;
    size_t off = 0;
    bool ok = true;
    while (off < line.size()) {
        const ssize_t n = write(fd, line.data() + off, line.size() - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            ok = false;
            break;
        }
        off += static_cast<size_t>(n);
    }
    ok = ok && fsync(fd) == 0;
    ok = (close(fd) == 0) && ok;
    return ok;
}

// ---- helper client --------------------------------------------------------------------

Json SocketActionExecutor::execute(const Json& request, int64_t deadlineMs) {
    auto error = [](const std::string& code, const std::string& detail) {
        Json e = Json::object();
        e.set("status", str("error")).set("code", str(code)).set("detail", str(detail));
        return e;
    };
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return error("helper_unreachable", std::string("socket: ") + std::strerror(errno));
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (socketPath_.size() >= sizeof(addr.sun_path)) {
        close(fd);
        return error("helper_unreachable", "socket path too long");
    }
    std::memcpy(addr.sun_path, socketPath_.c_str(), socketPath_.size() + 1);
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        const std::string e = std::strerror(errno);
        close(fd);
        return error("helper_unreachable", "connect " + socketPath_ + ": " + e);
    }
    ipc::IoStatus ws = ipc::writeFrame(fd, request.dump(), deadlineMs, cancel_);
    std::string payload;
    ipc::FrameDecoder dec;
    ipc::IoStatus rs = ws == ipc::IoStatus::kOk ? ipc::readFrame(fd, dec, payload, deadlineMs, cancel_) : ws;
    close(fd);
    if (rs != ipc::IoStatus::kOk) {
        // The request may or may not have been acted on: the caller reports "unknown", never retries.
        return error(rs == ipc::IoStatus::kCancelled ? "cancelled" : "helper_io",
                     std::string("helper exchange: ") + ipc::ioStatusName(rs));
    }
    JsonParseResult p = parseJson(payload);
    if (!p.ok || !p.value.isObject() || !p.value.findString("status")) {
        return error("helper_bad_reply", "unparseable helper reply");
    }
    return p.value;
}

// ---- unit of a process ----------------------------------------------------------------

std::string unitOfPid(const std::string& procRoot, int64_t pid) {
    std::ifstream f(procRoot + "/" + std::to_string(pid) + "/cgroup");
    std::string line;
    while (std::getline(f, line)) {
        const size_t colon = line.rfind(':');
        const std::string path = colon == std::string::npos ? line : line.substr(colon + 1);
        // The first ".service" path component: /system.slice/x.service[/...]
        size_t start = 0;
        while (start < path.size()) {
            size_t end = path.find('/', start);
            if (end == std::string::npos) end = path.size();
            const std::string comp = path.substr(start, end - start);
            if (comp.size() > 8 && comp.compare(comp.size() - 8, 8, ".service") == 0) return comp;
            start = end + 1;
        }
    }
    return "";
}

// ---- manager --------------------------------------------------------------------------

RecoveryManager::RecoveryManager(RecoveryPolicy policy, RecoveryDeps deps)
    : policy_(std::move(policy)), deps_(std::move(deps)) {
    if (!deps_.nonce) deps_.nonce = [] { return randomHex(16); };
}

int64_t RecoveryManager::budgetMs() const {
    // Two actions at most (culprit, then the event's own unit), each: fresh check, helper, verify.
    return 2 * (2 * kToolDeadlineMs + kHelperDeadlineMs + policy_.verify_timeout_ms + policy_.stable_ms + 5000);
}

void RecoveryManager::traceRecord(const char* kind, Json record) {
    if (!deps_.trace) return;
    record.set("kind", str(kind)).set("task_id", str(taskId_));
    deps_.trace(record);
}

bool RecoveryManager::processStillDominant(const std::string& comm, const std::string& reason, std::string& detail) {
    Json args = Json::object();
    args.set("sort_by", str(reason == "memory" ? "rss" : "cpu")).set("limit", Json::integer(10));
    tools::ToolResult r = deps_.tools->run("get_process_stats", args, ipc::monotonicMs() + kToolDeadlineMs);
    const Json* list = r.status == "ok" ? r.data.find("processes") : nullptr;
    if (!list || !list->isArray()) {
        detail = "process stats unavailable";
        return false;
    }
    const Json* top = nullptr;
    for (const Json& p : list->items()) {
        const std::string c = p.findString("comm") ? *p.findString("comm") : "";
        if (reason == "memory" && isAgentProcess(c)) continue;
        if (reason == "memory") {
            // §12.1 H: the most memory above its usual size (the largest RSS without usual sizes)
            if (!top || policy::rssAboveUsualKb(p) > policy::rssAboveUsualKb(*top)) top = &p;
        } else {
            const double v = p.find("cpu_pct_core") ? p.find("cpu_pct_core")->asDouble() : 0.0;
            const double t = top && top->find("cpu_pct_core") ? top->find("cpu_pct_core")->asDouble() : -1.0;
            if (!top || v > t) top = &p;
        }
    }
    if (!top) {
        detail = "no process in the sample";
        return false;
    }
    const std::string topComm = top->findString("comm") ? *top->findString("comm") : "";
    char buf[160];
    if (reason == "memory") {
        const int64_t kb = intField(*top, "rss_kb", 0);
        const std::string usual = policy::usualRssText(*top);
        std::snprintf(buf, sizeof(buf), "'%s' (pid %lld) holds %.1f MiB", topComm.c_str(),
                      static_cast<long long>(intField(*top, "pid", -1)), static_cast<double>(kb) / 1024.0);
        detail = buf + usual + (usual.empty() ? ", the most outside the agent" : ", the most above its usual size outside the agent");
        return topComm == comm && policy::rssAboveUsualKb(*top) >= static_cast<double>(kRssDominantKb);
    }
    const double pct = top->find("cpu_pct_core") ? top->find("cpu_pct_core")->asDouble() : 0.0;
    std::snprintf(buf, sizeof(buf), "'%s' (pid %lld) uses %.1f%% of one CPU, the highest", topComm.c_str(),
                  static_cast<long long>(intField(*top, "pid", -1)), pct);
    detail = buf;
    return topComm == comm && pct >= kCpuDominantPct;
}

bool RecoveryManager::freshCheck(Target& t, std::string& why) {
    if (t.reason == "failed") {
        tools::ToolResult r = deps_.services->query(t.unit, ipc::monotonicMs() + kToolDeadlineMs);
        if (r.status != "ok") {
            why = "unit state unavailable (" + r.error + ")";
            return false;
        }
        const std::string active = r.data.findString("active_state") ? *r.data.findString("active_state") : "";
        const std::string result = r.data.findString("result") ? *r.data.findString("result") : "";
        const bool down = active == "failed" || (active == "inactive" && !result.empty() && result != "success");
        t.detail = "unit is " + stateText(r.data);
        if (!down) why = "the unit is now " + stateText(r.data);
        return down;
    }
    // A process culprit: still dominating CPU, or else resident memory.
    std::string d;
    if (processStillDominant(t.comm, "cpu", d)) {
        t.reason = "cpu";
        t.detail = d;
        return true;
    }
    std::string m;
    if (processStillDominant(t.comm, "memory", m)) {
        t.reason = "memory";
        t.detail = m;
        return true;
    }
    why = "'" + t.comm + "' no longer dominates CPU (" + d + ") or memory (" + m + ")";
    return false;
}

std::string RecoveryManager::verify(const Target& t, Json& record) {
    const int64_t start = ipc::monotonicMs();
    const int64_t deadline = start + policy_.verify_timeout_ms;
    Json v = Json::object();
    auto finish = [&](const char* status, const std::string& detail) {
        v.set("status", str(status)).set("detail", str(detail));
        v.set("elapsed_ms", Json::integer(ipc::monotonicMs() - start));
        record.set("verification", v);
        return std::string(status);
    };
    // 1. Back to active.
    int64_t restarts = -1;
    std::string last;
    for (;;) {
        tools::ToolResult r = deps_.services->query(t.unit, ipc::monotonicMs() + kToolDeadlineMs);
        if (r.status == "ok") {
            last = stateText(r.data);
            const std::string* a = r.data.findString("active_state");
            if (a && *a == "active") {
                restarts = intField(r.data, "restarts", -1);
                break;
            }
        }
        if (ipc::monotonicMs() + 500 >= deadline) return finish("not_recovered", "unit did not become active: " + last);
        if (!ipc::sleepUntil(ipc::monotonicMs() + 500, deps_.cancel)) return finish("cancelled", "cancelled");
    }
    // 2. Stays active, with no automatic restart in between, for stable_ms.
    const int64_t stableEnd = ipc::monotonicMs() + policy_.stable_ms;
    while (ipc::monotonicMs() < stableEnd) {
        if (!ipc::sleepUntil(std::min(stableEnd, ipc::monotonicMs() + 1000), deps_.cancel)) {
            return finish("cancelled", "cancelled");
        }
        tools::ToolResult r = deps_.services->query(t.unit, ipc::monotonicMs() + kToolDeadlineMs);
        if (r.status != "ok") continue;
        const std::string* a = r.data.findString("active_state");
        if (!a || *a != "active") return finish("not_recovered", "unit left active: " + stateText(r.data));
        if (restarts >= 0 && intField(r.data, "restarts", restarts) != restarts) {
            return finish("not_recovered", "unit restarted again during the stability window");
        }
    }
    // 3. The symptom is gone (process culprits).
    if (t.reason == "cpu" || t.reason == "memory") {
        std::string d;
        if (processStillDominant(t.comm, t.reason, d)) return finish("not_recovered", "still dominant: " + d);
        return finish("recovered", "unit active and stable; " + d);
    }
    return finish("recovered", "unit active and stable for " + std::to_string(policy_.stable_ms / 1000) + " s");
}

std::string RecoveryManager::act(const Target& target, const std::string& taskId, int index, Json& actions,
                                 const std::string& dependent, const PendingApproval* approved) {
    Target t = target;
    const std::string actionId = taskId + "-a" + std::to_string(index);
    Json rec = Json::object();
    rec.set("action_id", str(actionId)).set("tool", str("restart_service")).set("unit", str(t.unit));
    if (!t.comm.empty()) rec.set("culprit_process", str(t.comm));
    if (approved) {
        rec.set("approval_id", str(approved->approval_id)).set("approved_by_uid", Json::integer(approved->operator_uid));
    }
    auto decide = [&](const char* status, const std::string& code, const std::string& detail) {
        rec.set("status", str(status)).set("code", str(code)).set("detail", str(detail));
        Json a = rec;
        a.set("kind", str("recovery_decision")).set("task_id", str(taskId));
        if (deps_.audit) deps_.audit->append(a);  // best effort: nothing was done
        actions.push(rec);
        return std::string(status);
    };
    // Policy: deny by default.
    auto it = policy_.units.find(t.unit);
    if (it == policy_.units.end()) return decide("denied", "not_in_policy", t.unit + " is not in the recovery policy");
    if (it->second == Permission::kDeny) return decide("denied", "policy_deny", "the policy denies restarting " + t.unit);
    const bool needsApproval = it->second == Permission::kApproval && !approved;
    if (needsApproval && !deps_.approvals) {
        return decide("pending_approval", "no_approval_channel",
                      "the policy requires operator approval for " + t.unit +
                          ", and agentd has no control socket; no action taken");
    }
    if (policy_.max_attempts_per_incident <= 0) return decide("denied", "no_attempts", "max_attempts_per_incident is 0");
    const int64_t now = ipc::monotonicMs();
    auto last = lastAttemptMs_.find(t.unit);
    if (last != lastAttemptMs_.end() && now - last->second < policy_.cooldown_ms) {
        return decide("denied", "cooldown",
                      "last attempt on " + t.unit + " " + std::to_string((now - last->second) / 1000) +
                          " s ago (cooldown " + std::to_string(policy_.cooldown_ms / 1000) + " s)");
    }
    // Fresh precondition: the diagnosis may be seconds old.
    std::string why;
    if (!freshCheck(t, why)) return decide("skipped", "condition_cleared", why);
    rec.set("reason", str(t.reason)).set("precondition", str(t.detail));
    if (needsApproval) return requestApproval(t, taskId, dependent, rec, actions);
    // Audit before acting; no record, no action.
    Json req = Json::object();
    req.set("version", Json::integer(1)).set("type", str("restart_service")).set("action_id", str(actionId));
    req.set("task_id", str(taskId)).set("unit", str(t.unit)).set("reason", str(t.reason));
    req.set("nonce", str(deps_.nonce()));
    {
        Json a = rec;
        a.set("kind", str("action_requested")).set("task_id", str(taskId));
        if (!deps_.audit || !deps_.audit->append(a)) {
            return decide("denied", "audit_unavailable", "the audit record could not be written; not acting");
        }
    }
    lastAttemptMs_[t.unit] = now;
    traceRecord("action_requested", rec);
    Json result = deps_.executor ? deps_.executor->execute(req, ipc::monotonicMs() + kHelperDeadlineMs)
                                 : Json::object().set("status", str("error")).set("code", str("no_helper"));
    rec.set("helper", result);
    const std::string hs = result.findString("status") ? *result.findString("status") : "error";
    std::string status;
    if (hs == "done") {
        status = verify(t, rec);
    } else if (hs == "denied") {
        status = "denied";
    } else if (hs == "error" && result.findString("code") &&
               (*result.findString("code") == "helper_io" || *result.findString("code") == "cancelled")) {
        status = "unknown";  // the request may have been acted on; never replayed
    } else {
        status = "failed";
    }
    rec.set("status", str(status));
    Json a = rec;
    a.set("kind", str("action_finished")).set("task_id", str(taskId));
    if (!deps_.audit->append(a)) rec.set("audit_incomplete", Json::boolean(true));
    traceRecord("action_finished", rec);
    actions.push(rec);
    return status;
}

std::string RecoveryManager::requestApproval(const Target& t, const std::string& taskId, const std::string& dependent,
                                             Json& rec, Json& actions) {
    auto decide = [&](const char* status, const std::string& code, const std::string& detail) {
        rec.set("status", str(status)).set("code", str(code)).set("detail", str(detail));
        Json a = rec;
        a.set("kind", str("recovery_decision")).set("task_id", str(taskId));
        if (deps_.audit) deps_.audit->append(a);
        actions.push(rec);
        return std::string(status);
    };
    // One open approval per unit: a repeated incident points at the one already waiting.
    const std::string open = deps_.approvals->openIdFor(t.unit);
    if (!open.empty()) {
        rec.set("approval_id", str(open));
        std::string detail = "already waiting for operator approval " + open;
        if (!dependent.empty()) {
            if (deps_.approvals->addDependent(open, dependent)) {
                rec.set("then_restart", Json::array().push(str(dependent)));
                detail += "; " + dependent + " will be restarted after it";
            } else {
                detail += "; " + dependent + " could not be attached to it";
            }
        }
        return decide("pending_approval", "approval_pending", detail);
    }
    if (deps_.approvals->full()) {
        return decide("denied", "approvals_full",
                      std::to_string(ApprovalBook::kMaxPending) + " approvals are already waiting; not filing another");
    }
    const int64_t now = ipc::monotonicMs();
    PendingApproval p;
    p.approval_id = deps_.nonce();
    p.action_id = *rec.findString("action_id");
    p.task_id = taskId;
    p.unit = t.unit;
    p.reason = t.reason;
    p.comm = t.comm;
    p.precondition = t.detail;
    if (!dependent.empty()) p.dependent_units.push_back(dependent);
    p.diagnosis_source = diagnosisSource_;
    p.created_ms = now;
    p.expires_ms = now + policy_.approval_ttl_ms;
    // Audited before it can be granted: no record, no approval.
    Json a = rec;
    a.set("approval_id", str(p.approval_id)).set("expires_in_s", Json::integer(policy_.approval_ttl_ms / 1000));
    if (!dependent.empty()) a.set("then_restart", Json::array().push(str(dependent)));
    a.set("kind", str("approval_requested")).set("task_id", str(taskId));
    if (!deps_.audit || !deps_.audit->append(a)) {
        return decide("denied", "audit_unavailable", "the audit record could not be written; not filing an approval");
    }
    rec.set("approval_id", str(p.approval_id));
    rec.set("expires_in_s", Json::integer(policy_.approval_ttl_ms / 1000));
    if (!dependent.empty()) rec.set("then_restart", Json::array().push(str(dependent)));
    deps_.approvals->add(p);
    rec.set("status", str("pending_approval")).set("code", str("approval_required"));
    rec.set("detail", str("waiting for operator approval: edgeagent-ctl approve " + p.approval_id + " " + t.unit));
    traceRecord("approval_requested", rec);
    actions.push(rec);
    return "pending_approval";
}

std::string RecoveryManager::restartDependent(const std::string& unit, const std::string& taskId, int index,
                                             Json& actions) {
    Target dep;
    dep.unit = unit;
    dep.reason = "failed";
    std::string why;
    Target probe = dep;
    if (!freshCheck(probe, why)) return "";
    return act(dep, taskId, index, actions);
}

Json RecoveryManager::executeApproved(const PendingApproval& approval, const std::string& taskId) {
    taskId_ = taskId;
    diagnosisSource_ = approval.diagnosis_source;
    // Grants run between tasks: a task in progress delays them. The report says by how much.
    const int64_t startedAfterGrant = ipc::monotonicMs() - approval.granted_ms;
    Json out = Json::object();
    Json actions = Json::array();
    Target t;
    t.unit = approval.unit;
    t.reason = approval.reason == "failed" ? "failed" : "process";
    t.comm = approval.comm;
    // Every gate again: the policy, the cooldown, a fresh check, the audit; then the helper.
    std::string overall = act(t, taskId, 1, actions, "", &approval);
    if (overall == "recovered") {
        int index = 2;
        for (const std::string& unit : approval.dependent_units) {
            const std::string d = restartDependent(unit, taskId, index++, actions);
            if (!d.empty() && d != "recovered") overall = d;
        }
    }
    Json ap = Json::object();
    ap.set("approval_id", str(approval.approval_id)).set("operator_uid", Json::integer(approval.operator_uid));
    ap.set("requested_by_task", str(approval.task_id));
    ap.set("waited_ms", Json::integer(approval.granted_ms - approval.created_ms));
    ap.set("started_after_grant_ms", Json::integer(startedAfterGrant));
    if (!approval.note.empty()) ap.set("note", str(approval.note));
    out.set("status", str(overall)).set("reason", str(overall == "recovered" ? "every action verified" : "see actions"));
    out.set("approval", ap).set("actions", actions);
    traceRecord("recovery", out);
    return out;
}

void RecoveryManager::expireApprovals() {
    if (!deps_.approvals) return;
    for (const PendingApproval& p : deps_.approvals->takeExpired(ipc::monotonicMs())) {
        Json a = Json::object();
        a.set("kind", str("approval_expired")).set("approval_id", str(p.approval_id)).set("unit", str(p.unit));
        a.set("task_id", str(p.task_id)).set("action_id", str(p.action_id));
        a.set("detail", str("no operator decision within " + std::to_string(policy_.approval_ttl_ms / 1000) +
                            " s; nothing was done"));
        if (deps_.audit) deps_.audit->append(a);
        if (deps_.trace) deps_.trace(a);
    }
}

Json RecoveryManager::recover(const Json& event, const Json& report, const std::string& taskId) {
    taskId_ = taskId;
    Json out = Json::object();
    Json actions = Json::array();
    auto done = [&](const std::string& status, const std::string& reason) {
        out.set("status", str(status)).set("reason", str(reason)).set("actions", actions);
        traceRecord("recovery", out);
        return out;
    };
    const Json* hyps = report.find("hypotheses");
    if (!hyps || !hyps->isArray() || hyps->items().empty()) return done("not_needed", "no diagnosis");
    const Json& h = hyps->items().front();
    const Json* g = h.find("grounding");
    const std::string grounding = g && g->findString("status") ? *g->findString("status") : "none";
    if (grounding != "consistent") return done("skipped", "diagnosis not verified (grounding " + grounding + ")");
    const std::string source = report.findString("diagnosis_source") ? *report.findString("diagnosis_source") : "";
    diagnosisSource_ = source;
    if (source == "model" && !policy_.allow_model_diagnosis) {
        return done("skipped", "the policy does not act on model diagnoses");
    }
    const Json* who = h.find("culprit");
    const std::string kind = who && who->findString("kind") ? *who->findString("kind") : "none";
    const std::string id = who && who->findString("id") ? *who->findString("id") : "";
    if (kind == "none" || id.empty()) return done("not_needed", "no culprit");

    Target t;
    if (kind == "service") {
        t.unit = id;
        t.reason = "failed";
    } else {
        // The process's unit, from a fresh sample (pids are never taken from the diagnosis text).
        int64_t pid = -1;
        for (const char* sortBy : {"cpu", "rss"}) {
            Json args = Json::object();
            args.set("sort_by", str(sortBy)).set("limit", Json::integer(10));
            tools::ToolResult r = deps_.tools->run("get_process_stats", args, ipc::monotonicMs() + kToolDeadlineMs);
            const Json* list = r.status == "ok" ? r.data.find("processes") : nullptr;
            for (const Json& p : list && list->isArray() ? list->items() : std::vector<Json>{}) {
                if (p.findString("comm") && *p.findString("comm") == id) {
                    pid = intField(p, "pid", -1);
                    break;
                }
            }
            if (pid > 0) break;
        }
        if (pid <= 0) return done("skipped", "process '" + id + "' is no longer running");
        t.unit = unitOfPid(deps_.procRoot, pid);
        t.comm = id;
        if (t.unit.empty()) return done("skipped", "process '" + id + "' is not in a service unit");
    }
    // The event's own unit, when it failed because of the culprit (F08): only after the
    // culprit recovered, and through the same gates. When the culprit needs approval, the
    // dependent restart waits with it.
    const std::string* res = event.findString("resource_id");
    const std::string dependent = res && *res != t.unit && res->size() > 8 &&
                                          res->compare(res->size() - 8, 8, ".service") == 0
                                      ? *res
                                      : "";
    const std::string first = act(t, taskId, 1, actions, dependent);
    std::string overall = first;
    if (first == "recovered" && !dependent.empty()) {
        const std::string d = restartDependent(dependent, taskId, 2, actions);
        if (!d.empty()) overall = d;
    }
    return done(overall, overall == "recovered" ? "every action verified" : "see actions");
}

}  // namespace edgeagent::recovery
