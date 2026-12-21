#pragma once

// Pieces shared by agentd's one-shot and daemon modes: a thread-safe trace and report
// output, event normalisation, and Agent, which runs one task per event.

#include <cstdio>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "edgeagent/ipc/cancel.hpp"
#include "edgeagent/json.hpp"
#include "edgeagent/recovery/recovery.hpp"
#include "edgeagent/resource/usual_rss.hpp"
#include "edgeagent/runtime/model_lifecycle.hpp"
#include "edgeagent/scheduler/investigation_runner.hpp"
#include "edgeagent/scheduler/task_runner.hpp"
#include "edgeagent/tools/registry.hpp"

namespace edgeagent::runtime {

// JSONL trace. Every record gets "mono_ms" (absolute CLOCK_MONOTONIC). Writes are
// serialised by one mutex. This is the only lock held across disk I/O, and no other
// lock is held while tracing (ADR-08 lock discipline).
class Tracer {
public:
    Tracer() = default;
    ~Tracer();
    Tracer(const Tracer&) = delete;
    Tracer& operator=(const Tracer&) = delete;
    bool open(const std::string& path);  // "" = stderr
    void write(const Json& record);

private:
    std::mutex mu_;
    FILE* file_ = nullptr;
};

// One report per line on stdout, serialised.
class ReportOutput {
public:
    explicit ReportOutput(std::string reportDir) : reportDir_(std::move(reportDir)) {}
    void emit(const std::string& taskId, const Json& report);

private:
    std::mutex mu_;
    std::string reportDir_;
};

std::string isoNow();
std::vector<std::string> splitArgs(const std::string& cmd);

// Fills the fields agentd owns (ids, clocks) and checks the ones it relies on.
bool normaliseEvent(Json& event, uint64_t seq, std::string& error);

struct AgentConfig {
    std::string procRoot = "/proc";
    // Usual resident sizes for get_process_stats (§12.1 H); "" = none.
    std::string usualRssPath = resource::kUsualRssPath;
    std::string worker;  // "" = rule-only
    std::string systemctl = "systemctl";  // also used by the service monitor
    std::string journalctl = "journalctl";  // get_service_logs
    scheduler::TaskConfig task;
    // Recovery (M4): enabled when a policy is set. agentd refuses to start on an invalid policy.
    bool recoveryEnabled = false;
    recovery::RecoveryPolicy recoveryPolicy;
    std::string helperSocket = "/run/edgeagent-helper/helper.sock";
    std::string auditLog = "/var/lib/edgeagent/audit.jsonl";
    // Operator approvals (ADR-22), shared with the daemon's control thread. With a book the
    // audit log is shared too (one writer object per file); without, "approval" units are
    // reported and never acted on.
    recovery::ApprovalBook* approvals = nullptr;
    recovery::AuditLog* sharedAudit = nullptr;
    ModelConfig model;  // T06: on-demand model server via the helper
    // C1: app_anomaly / peer_connection_anomaly go to the investigation workflow when set (the
    // daemon shares its AppLogs with it); other event types never see it.
    std::shared_ptr<scheduler::InvestigationConfig> investigation;
};

// Runs one task per event: per-task lazy worker, shared tools, all on one CancelToken.
// Not thread-safe; the scheduler thread is its only user.
class Agent {
public:
    Agent(AgentConfig config, Tracer& tracer, const ipc::CancelToken* cancel);
    ~Agent();
    Json runTask(const Json& event);
    // Between tasks (scheduler thread): stops an idle model, expires undecided approvals.
    void tick(bool workPending = false);  // workPending: an event is waiting (no idle unload)
    // A granted operator approval, executed as its own task; nullopt when none is waiting.
    std::optional<Json> runApproved();
    // The longest a runTask() call may take (diagnosis deadline + recovery), for health checks.
    int64_t taskBudgetMs() const;

private:
    AgentConfig config_;
    Tracer& tracer_;
    const ipc::CancelToken* cancel_;
    tools::SystemctlQuery services_;
    tools::ToolExecutor tools_;
    std::unique_ptr<recovery::AuditLog> ownAudit_;
    std::unique_ptr<recovery::SocketActionExecutor> executor_;
    std::unique_ptr<recovery::RecoveryManager> recovery_;
    // Model start/stop must survive a cancelled task (shutdown unloads the model), so it uses
    // its own executor without the cancel token.
    std::unique_ptr<recovery::SocketActionExecutor> modelExecutor_;
    std::unique_ptr<HelperModelControl> modelControl_;
    std::unique_ptr<ModelLifecycle> model_;
    // Task ids are "task-<run>-<seq>". <run> is the agentd start time (base36 ms), so ids
    // and report files (<report-dir>/<task_id>.json) stay unique across restarts:
    // with a bare counter, a restarted agentd overwrote the previous run's reports.
    std::string runId_;
    uint64_t taskSeq_ = 0;
};

}  // namespace edgeagent::runtime
