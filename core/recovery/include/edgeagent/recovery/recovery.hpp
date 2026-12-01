#pragma once

// Recovery after a diagnosis (M4, T05). agentd decides, edgeagent-helper acts (ADR-21).
//
// The model never proposes an action. The target comes from the final diagnosis's verified
// culprit, and only when every gate passes:
// - its grounding is consistent;
// - the culprit is a failed service, or a process whose service unit agentd can read from
//   /proc/<pid>/cgroup;
// - the unit is in the recovery policy (deny by default): "auto" acts, "approval" files an
//   operator approval (approval.hpp, ADR-22) after the gates below and acts only once granted,
//   running the gates again;
// - no earlier attempt on the unit falls inside the cooldown;
// - a fresh check shows the problem still holds;
// - the audit record of the request is written (fail closed).
// The helper then re-checks on its own (allow-list, peer, nonce, rate limits, cgroup or state),
// and agentd verifies the outcome. There is no automatic retry: one attempt per unit per
// incident, then the report says what happened.

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>

#include "edgeagent/ipc/cancel.hpp"
#include "edgeagent/json.hpp"
#include "edgeagent/recovery/approval.hpp"
#include "edgeagent/tools/registry.hpp"

namespace edgeagent::recovery {

enum class Permission { kAuto, kApproval, kDeny };

struct RecoveryPolicy {
    std::map<std::string, Permission> units;  // restart_service targets; absent = deny
    int max_attempts_per_incident = 1;        // per unit, per task
    int64_t cooldown_ms = 300000;             // between attempts on one unit (agentd side)
    int64_t verify_timeout_ms = 30000;        // the unit must recover within this
    int64_t stable_ms = 5000;                 // ...and stay healthy this long
    int64_t approval_ttl_ms = 600000;         // an operator approval expires after this
    bool allow_model_diagnosis = true;        // act on a grounded model diagnosis too
};

// Strict parse of configs/recovery-policy.json; false (and agentd refuses to start) on error.
bool parseRecoveryPolicy(const Json& j, RecoveryPolicy& out, std::string& error);
bool loadRecoveryPolicy(const std::string& path, RecoveryPolicy& out, std::string& error);

// Append-only JSONL audit trail, fsync'ed per record. append() false = not persisted.
class AuditLog {
public:
    explicit AuditLog(std::string path) : path_(std::move(path)) {}
    virtual ~AuditLog() = default;
    virtual bool append(const Json& record);
    const std::string& path() const { return path_; }

private:
    std::mutex mu_;
    std::string path_;
};

// Sends one action request to the helper; returns its action_result, or
// {status: "error", code, detail} when the helper could not be reached or answered badly.
class ActionExecutor {
public:
    virtual ~ActionExecutor() = default;
    virtual Json execute(const Json& request, int64_t deadlineMs) = 0;
};

class SocketActionExecutor : public ActionExecutor {
public:
    SocketActionExecutor(std::string socketPath, const ipc::CancelToken* cancel)
        : socketPath_(std::move(socketPath)), cancel_(cancel) {}
    Json execute(const Json& request, int64_t deadlineMs) override;

private:
    std::string socketPath_;
    const ipc::CancelToken* cancel_;
};

// The service unit of a process, from <procRoot>/<pid>/cgroup ("0::/system.slice/x.service").
std::string unitOfPid(const std::string& procRoot, int64_t pid);

struct RecoveryDeps {
    tools::ServiceQuery* services = nullptr;
    tools::ToolExecutor* tools = nullptr;
    std::string procRoot = "/proc";
    ActionExecutor* executor = nullptr;
    AuditLog* audit = nullptr;
    const ipc::CancelToken* cancel = nullptr;
    std::function<void(const Json&)> trace;
    std::function<std::string()> nonce;  // default: 32 hex chars from /dev/urandom
    ApprovalBook* approvals = nullptr;   // null: "approval" units are reported, never acted on
};

class RecoveryManager {
public:
    RecoveryManager(RecoveryPolicy policy, RecoveryDeps deps);
    // The report's "recovery" section. Runs on the scheduler thread; every wait is cancellable.
    Json recover(const Json& event, const Json& report, const std::string& taskId);
    // A granted approval (scheduler thread): the same gates again, then the helper and verify.
    Json executeApproved(const PendingApproval& approval, const std::string& taskId);
    // Audits and drops undecided approvals past their TTL (scheduler thread, between tasks).
    void expireApprovals();
    // Upper bound of one recover() call, for the scheduler's health budget.
    int64_t budgetMs() const;

private:
    struct Target {
        std::string unit;
        std::string reason;  // failed | cpu | memory
        std::string comm;    // process culprits
        std::string detail;  // the fresh evidence that the problem still holds
    };
    // Gates and the helper call for one unit. Appends the action record to `actions`.
    // `dependent` is kept with an approval request; `approved` is the grant being executed.
    std::string act(const Target& t, const std::string& taskId, int index, Json& actions,
                    const std::string& dependent = "", const PendingApproval* approved = nullptr);
    std::string requestApproval(const Target& t, const std::string& taskId, const std::string& dependent, Json& rec,
                                Json& actions);
    // After the culprit recovered: the event's own unit (F08), through the same gates.
    std::string restartDependent(const std::string& unit, const std::string& taskId, int index, Json& actions);
    bool freshCheck(Target& t, std::string& why);
    std::string verify(const Target& t, Json& record);
    bool processStillDominant(const std::string& comm, const std::string& reason, std::string& detail);
    void traceRecord(const char* kind, Json record);

    RecoveryPolicy policy_;
    RecoveryDeps deps_;
    std::map<std::string, int64_t> lastAttemptMs_;  // unit -> monotonic ms
    std::string taskId_;                            // of the running recover() call
    std::string diagnosisSource_;                   // of the running recover() call
};

}  // namespace edgeagent::recovery
