#pragma once

// Operator approval (M4, T05; ADR-22). For units the recovery policy marks "approval".
//
// agentd's scheduler runs every gate it would run for an automatic restart (policy, cooldown,
// a fresh check that the problem still holds), then, instead of acting, writes an
// "approval_requested" audit record and files a PendingApproval here. An operator lists and
// decides through agentd's control socket (edgeagent-ctl). A grant does not act by itself: the
// scheduler takes the granted entry and runs the same gates again before the helper is asked.
//
// Who may decide: a peer whose SO_PEERCRED uid is in the approver set (root only, ADR-22) and is
// never agentd's own uid. The AI worker runs as agentd's uid, so the model cannot approve its own
// diagnosis. An approval is bound to its record: one random id, one unit (the operator must
// name both), one use, a TTL. Entries live in agentd's memory only: a restart drops them, which
// is the fail-closed outcome. Every decision is audited before it takes effect.
//
// Lock discipline (ADR-08): the book's mutex is never held across the audit's disk I/O. A
// decision reserves the entry ("deciding"), writes the audit record unlocked, then commits or
// rolls back.

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "edgeagent/json.hpp"

namespace edgeagent::recovery {

class AuditLog;

struct PendingApproval {
    std::string approval_id;       // 32 hex chars, from /dev/urandom
    std::string action_id;         // the requesting task's action
    std::string task_id;           // the requesting task
    std::string unit;              // restart_service target
    std::string reason;            // failed | cpu | memory
    std::string comm;              // process culprits
    std::string precondition;      // the evidence when the approval was requested
    std::vector<std::string> dependent_units;  // restarted after this one recovers (F08), usual gates
    std::string diagnosis_source;  // rule | model
    int64_t created_ms = 0;
    int64_t expires_ms = 0;
    int64_t operator_uid = -1;  // set when granted
    int64_t granted_ms = 0;
    std::string note;  // the operator's note, if any
};

class ApprovalBook {
public:
    static constexpr std::size_t kMaxPending = 8;

    ApprovalBook(AuditLog* audit, std::set<int64_t> approverUids, int64_t selfUid)
        : audit_(audit), approvers_(std::move(approverUids)), selfUid_(selfUid) {}

    // ---- scheduler side ----
    // The id of an undecided or granted entry for this unit, or "".
    std::string openIdFor(const std::string& unit);
    // A later event that fails because of the same culprit: its unit waits with the open entry.
    // False when the entry is gone or already has kMaxDependents.
    bool addDependent(const std::string& approvalId, const std::string& unit);
    static constexpr std::size_t kMaxDependents = 4;
    bool full();
    void add(PendingApproval p);
    // A granted entry, removed from the book (single use).
    std::optional<PendingApproval> takeGranted();
    // Undecided entries past their TTL, removed; the caller audits them.
    std::vector<PendingApproval> takeExpired(int64_t nowMs);

    // ---- control socket side ----
    // One control request from a peer (uid -1 = no credentials). Returns the reply.
    Json handle(const Json& request, int64_t peerUid, int64_t nowMs);

private:
    enum class State { kPending, kDeciding, kGranted };
    struct Entry {
        PendingApproval p;
        State state = State::kPending;
    };
    Json decide(const Json& request, const std::string& type, int64_t peerUid, int64_t nowMs);
    Json listJson(int64_t nowMs);

    std::mutex mu_;
    AuditLog* audit_;
    std::set<int64_t> approvers_;
    int64_t selfUid_;
    std::map<std::string, Entry> entries_;  // by approval_id
};

}  // namespace edgeagent::recovery
