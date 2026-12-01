#include "edgeagent/recovery/approval.hpp"

#include <algorithm>

#include "edgeagent/recovery/recovery.hpp"

namespace edgeagent::recovery {

namespace {

Json str(const std::string& s) { return Json::string(s); }

Json result(const char* status, const std::string& code, const std::string& detail) {
    Json r = Json::object();
    r.set("version", Json::integer(1)).set("type", str("control_result"));
    r.set("status", str(status)).set("code", str(code)).set("detail", str(detail));
    return r;
}

// Approval ids are agentd's nonces (32 lowercase hex chars); [0-9a-z-] keeps test ids readable.
bool isIdToken(const std::string& s) {
    if (s.size() < 8 || s.size() > 64) return false;
    return std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || c == '-'; });
}

Json describe(const PendingApproval& p, const char* state, int64_t nowMs) {
    Json j = Json::object();
    j.set("approval_id", str(p.approval_id)).set("state", str(state)).set("unit", str(p.unit));
    j.set("reason", str(p.reason)).set("precondition", str(p.precondition));
    if (!p.comm.empty()) j.set("culprit_process", str(p.comm));
    if (!p.dependent_units.empty()) {
        Json deps = Json::array();
        for (const auto& u : p.dependent_units) deps.push(str(u));
        j.set("then_restart", std::move(deps));
    }
    j.set("task_id", str(p.task_id)).set("action_id", str(p.action_id));
    j.set("diagnosis_source", str(p.diagnosis_source));
    j.set("age_s", Json::integer((nowMs - p.created_ms) / 1000));
    j.set("expires_in_s", Json::integer(std::max<int64_t>(0, (p.expires_ms - nowMs) / 1000)));
    return j;
}

}  // namespace

std::string ApprovalBook::openIdFor(const std::string& unit) {
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& [id, e] : entries_) {
        if (e.p.unit == unit) return id;
    }
    return "";
}

bool ApprovalBook::addDependent(const std::string& approvalId, const std::string& unit) {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = entries_.find(approvalId);
    if (it == entries_.end()) return false;
    std::vector<std::string>& deps = it->second.p.dependent_units;
    if (std::find(deps.begin(), deps.end(), unit) != deps.end()) return true;
    if (deps.size() >= kMaxDependents || unit == it->second.p.unit) return false;
    deps.push_back(unit);
    return true;
}

bool ApprovalBook::full() {
    std::lock_guard<std::mutex> lock(mu_);
    return entries_.size() >= kMaxPending;
}

void ApprovalBook::add(PendingApproval p) {
    std::lock_guard<std::mutex> lock(mu_);
    const std::string id = p.approval_id;
    entries_[id] = Entry{std::move(p), State::kPending};
}

std::optional<PendingApproval> ApprovalBook::takeGranted() {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        if (it->second.state == State::kGranted) {
            PendingApproval p = std::move(it->second.p);
            entries_.erase(it);
            return p;
        }
    }
    return std::nullopt;
}

std::vector<PendingApproval> ApprovalBook::takeExpired(int64_t nowMs) {
    std::vector<PendingApproval> out;
    std::lock_guard<std::mutex> lock(mu_);
    for (auto it = entries_.begin(); it != entries_.end();) {
        // A grant made in time is executed even if the scheduler reaches it late; an entry
        // being decided right now is left to its decision.
        if (it->second.state == State::kPending && nowMs >= it->second.p.expires_ms) {
            out.push_back(std::move(it->second.p));
            it = entries_.erase(it);
        } else {
            ++it;
        }
    }
    return out;
}

Json ApprovalBook::listJson(int64_t nowMs) {
    Json list = Json::array();
    std::lock_guard<std::mutex> lock(mu_);
    for (const auto& [id, e] : entries_) {
        const bool expired = e.state == State::kPending && nowMs >= e.p.expires_ms;
        const char* state = e.state == State::kGranted ? "granted" : expired ? "expired" : "pending";
        list.push(describe(e.p, state, nowMs));
    }
    return list;
}

Json ApprovalBook::handle(const Json& request, int64_t peerUid, int64_t nowMs) {
    // Who: an approver, never agentd's own uid (which is also the AI worker's).
    if (peerUid < 0) return result("denied", "peer_not_allowed", "no peer credentials");
    if (peerUid == selfUid_) {
        return result("denied", "peer_not_allowed",
                      "uid " + std::to_string(peerUid) + " is agentd's own user (and its AI worker's); it cannot approve");
    }
    if (!approvers_.count(peerUid)) {
        return result("denied", "peer_not_allowed", "uid " + std::to_string(peerUid) + " is not an approver");
    }
    // What: a strict, small request.
    if (!request.isObject()) return result("error", "bad_request", "request must be a JSON object");
    for (const auto& m : request.members()) {
        static const char* known[] = {"version", "type", "approval_id", "unit", "note"};
        if (std::find_if(std::begin(known), std::end(known), [&](const char* k) { return m.first == k; }) ==
            std::end(known)) {
            return result("error", "bad_request", "unknown key " + m.first);
        }
    }
    const Json* v = request.find("version");
    if (!v || !v->isInt() || v->asInt() != 1) return result("error", "bad_request", "version must be 1");
    const std::string type = request.findString("type") ? *request.findString("type") : "";
    if (type == "list") {
        Json r = result("ok", "listed", "");
        r.set("approvals", listJson(nowMs));
        return r;
    }
    if (type == "approve" || type == "deny") return decide(request, type, peerUid, nowMs);
    return result("error", "bad_request", "type must be list, approve or deny");
}

Json ApprovalBook::decide(const Json& request, const std::string& type, int64_t peerUid, int64_t nowMs) {
    const std::string* id = request.findString("approval_id");
    const std::string* unit = request.findString("unit");
    const std::string* noteP = request.findString("note");
    if (!id || !isIdToken(*id)) return result("error", "bad_request", "approval_id must be the id from the list");
    if (!unit || unit->empty() || unit->size() > 96) return result("error", "bad_request", "unit is required");
    if (noteP && noteP->size() > 200) return result("error", "bad_request", "note is limited to 200 characters");
    const std::string note = noteP ? *noteP : "";
    PendingApproval p;
    {
        std::lock_guard<std::mutex> lock(mu_);
        auto it = entries_.find(*id);
        if (it == entries_.end()) {
            return result("denied", "not_found", "no open approval " + *id + " (decided, expired, or agentd restarted)");
        }
        Entry& e = it->second;
        if (e.state != State::kPending) return result("denied", "already_decided", "approval " + *id + " is being or was decided");
        if (nowMs >= e.p.expires_ms) return result("denied", "expired", "approval " + *id + " expired");
        if (e.p.unit != *unit) {
            return result("denied", "unit_mismatch", "approval " + *id + " is for " + e.p.unit + ", not " + *unit);
        }
        e.state = State::kDeciding;  // reserved: nobody else can decide it while we audit
        p = e.p;
    }
    // Audit first, unlocked; the decision takes effect only once it is on disk.
    Json a = describe(p, type == "approve" ? "granted" : "denied", nowMs);
    a.set("kind", str(type == "approve" ? "approval_granted" : "approval_denied"));
    a.set("operator_uid", Json::integer(peerUid));
    if (!note.empty()) a.set("note", str(note));
    const bool audited = audit_ && audit_->append(a);
    std::lock_guard<std::mutex> lock(mu_);
    auto it = entries_.find(*id);
    if (it == entries_.end()) return result("error", "internal", "approval vanished while deciding");
    if (!audited) {
        it->second.state = State::kPending;
        return result("error", "audit_unavailable", "the audit record could not be written; nothing decided");
    }
    if (type == "deny") {
        entries_.erase(it);
        Json r = result("ok", "denied", "approval " + *id + " denied; " + p.unit + " is left as it is");
        r.set("approval_id", str(*id)).set("unit", str(p.unit));
        return r;
    }
    it->second.state = State::kGranted;
    it->second.p.operator_uid = peerUid;
    it->second.p.granted_ms = nowMs;
    it->second.p.note = note;
    Json r = result("ok", "granted",
                    "granted; agentd re-checks " + p.unit + " and restarts it through the helper within seconds");
    r.set("approval_id", str(*id)).set("unit", str(p.unit));
    return r;
}

}  // namespace edgeagent::recovery
