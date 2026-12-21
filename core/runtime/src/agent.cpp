#include "edgeagent/runtime/agent.hpp"

#include <algorithm>
#include <time.h>

#include <fstream>
#include <sstream>

#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/ipc/worker.hpp"

namespace edgeagent::runtime {

Tracer::~Tracer() {
    if (file_) std::fclose(file_);
}

bool Tracer::open(const std::string& path) {
    if (path.empty()) return true;
    file_ = std::fopen(path.c_str(), "ae");  // close-on-exec: never leaked to the worker
    return file_ != nullptr;
}

void Tracer::write(const Json& record) {
    Json r = record;
    r.set("mono_ms", Json::integer(ipc::monotonicMs()));
    const std::string line = r.dump();
    std::lock_guard<std::mutex> lock(mu_);
    FILE* f = file_ ? file_ : stderr;
    std::fwrite(line.data(), 1, line.size(), f);
    std::fputc('\n', f);
    std::fflush(f);
}

void ReportOutput::emit(const std::string& taskId, const Json& report) {
    const std::string line = report.dump();
    std::lock_guard<std::mutex> lock(mu_);
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
    if (!reportDir_.empty()) {
        std::ofstream f(reportDir_ + "/" + taskId + ".json");
        f << line << '\n';
    }
}

std::string isoNow() {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    tm t{};
    gmtime_r(&ts.tv_sec, &t);
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03ldZ", t.tm_year + 1900, t.tm_mon + 1,
                  t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, ts.tv_nsec / 1000000);
    return buf;
}

std::vector<std::string> splitArgs(const std::string& cmd) {
    std::vector<std::string> out;
    std::istringstream in(cmd);
    std::string word;
    while (in >> word) out.push_back(word);
    return out;
}

bool normaliseEvent(Json& event, uint64_t seq, std::string& error) {
    if (!event.isObject()) {
        error = "event must be a JSON object";
        return false;
    }
    for (const char* k : {"type", "source", "severity"}) {
        if (!event.findString(k)) {
            error = std::string("event field '") + k + "' must be a string";
            return false;
        }
    }
    const std::string stamp = std::to_string(ipc::monotonicMs());
    if (!event.find("version")) event.set("version", Json::integer(1));
    if (!event.findString("event_id")) event.set("event_id", Json::string("ev-" + stamp + "-" + std::to_string(seq)));
    if (!event.findString("correlation_id")) {
        event.set("correlation_id", Json::string("corr-" + stamp + "-" + std::to_string(seq)));
    }
    if (!event.findString("resource_id")) event.set("resource_id", Json::string("system"));
    if (!event.findString("observed_at")) event.set("observed_at", Json::string(isoNow()));
    if (!event.find("monotonic_ms")) event.set("monotonic_ms", Json::integer(ipc::monotonicMs()));
    if (!event.find("data")) event.set("data", Json::object());
    return true;
}

namespace {

std::string base36(uint64_t v) {
    const char* digits = "0123456789abcdefghijklmnopqrstuvwxyz";
    std::string out;
    do {
        out.insert(out.begin(), digits[v % 36]);
        v /= 36;
    } while (v);
    return out;
}

}  // namespace

Agent::Agent(AgentConfig config, Tracer& tracer, const ipc::CancelToken* cancel)
    : config_(std::move(config)),
      tracer_(tracer),
      cancel_(cancel),
      services_(config_.systemctl, cancel, config_.journalctl),
      tools_(config_.procRoot, &services_, cancel) {
    tools_.setUsualRssPath(config_.usualRssPath);
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    runId_ = base36(static_cast<uint64_t>(ts.tv_sec) * 1000 + static_cast<uint64_t>(ts.tv_nsec / 1000000));
    if (config_.model.managed) {
        modelExecutor_ = std::make_unique<recovery::SocketActionExecutor>(config_.helperSocket, nullptr);
        modelControl_ = std::make_unique<HelperModelControl>(*modelExecutor_, config_.model.port, config_.procRoot);
        model_ = std::make_unique<ModelLifecycle>(config_.model, *modelControl_,
                                                  [this](const Json& r) { tracer_.write(r); }, cancel_);
    }
    if (config_.recoveryEnabled) {
        recovery::AuditLog* audit = config_.sharedAudit;
        if (!audit) {
            ownAudit_ = std::make_unique<recovery::AuditLog>(config_.auditLog);
            audit = ownAudit_.get();
        }
        executor_ = std::make_unique<recovery::SocketActionExecutor>(config_.helperSocket, cancel_);
        recovery::RecoveryDeps deps;
        deps.services = &services_;
        deps.tools = &tools_;
        deps.procRoot = config_.procRoot;
        deps.executor = executor_.get();
        deps.audit = audit;
        deps.approvals = config_.approvals;
        deps.cancel = cancel_;
        deps.trace = [this](const Json& r) { tracer_.write(r); };
        recovery_ = std::make_unique<recovery::RecoveryManager>(config_.recoveryPolicy, std::move(deps));
    }
}

int64_t Agent::taskBudgetMs() const {
    // An investigation may have its own, longer deadline (C2 open mode).
    const int64_t deadline = std::max(config_.task.task_deadline_ms,
                                      config_.investigation ? config_.investigation->taskDeadlineMs : int64_t{0});
    return deadline + (recovery_ ? recovery_->budgetMs() : 0) +
           (model_ ? model_->acquireBudgetMs() : 0);
}

Agent::~Agent() {
    if (model_) model_->unload("shutdown");
}

void Agent::tick(bool workPending) {
    if (model_) model_->tick(workPending);
    if (recovery_) recovery_->expireApprovals();
}

std::optional<Json> Agent::runApproved() {
    if (!recovery_ || !config_.approvals || (cancel_ && cancel_->cancelled())) return std::nullopt;
    std::optional<recovery::PendingApproval> p = config_.approvals->takeGranted();
    if (!p) return std::nullopt;
    const int64_t t0 = ipc::monotonicMs();
    const std::string taskId = "task-" + runId_ + "-" + std::to_string(++taskSeq_);
    // A task report without a diagnosis: the event is the operator's grant, the correlation is
    // the task that asked for it, and "recovery" is what was done.
    Json report = Json::object();
    report.set("version", Json::integer(1)).set("type", Json::string("task_report"));
    report.set("task_id", Json::string(taskId)).set("correlation_id", Json::string(p->task_id));
    report.set("event_type", Json::string("approval_granted")).set("resource_id", Json::string(p->unit));
    report.set("outcome", Json::string("approved_action"));
    report.set("diagnosis_source", Json::string(p->diagnosis_source));
    Json rec = recovery_->executeApproved(*p, taskId);
    rec.set("task_id", Json::string(taskId)).set("correlation_id", Json::string(p->task_id));
    report.set("recovery", std::move(rec));
    report.set("duration_ms", Json::integer(ipc::monotonicMs() - t0));
    return report;
}

Json Agent::runTask(const Json& event) {
    const std::string taskId = "task-" + runId_ + "-" + std::to_string(++taskSeq_);
    const std::string* corrPtr = event.findString("correlation_id");
    const std::string corr = corrPtr ? *corrPtr : taskId;
    std::unique_ptr<ipc::SpawningChannel> channel;
    Json modelRecord;
    bool modelAcquired = false;
    // Memory pressure: the agent's own model goes first (plan §5.2), before anything is diagnosed.
    const std::string* evType = event.findString("type");
    if (model_ && model_->ready() && evType && *evType == "memory_pressure") {
        const int64_t before = modelControl_->memAvailableMib();
        model_->unload("memory_pressure");
        const int64_t after = modelControl_->memAvailableMib();
        modelRecord = Json::object();
        modelRecord.set("managed", Json::boolean(true)).set("action", Json::string("unloaded_for_memory_pressure"));
        // What the unload gave back: the report shows whether the agent itself was the pressure.
        modelRecord.set("mem_available_mib_before", Json::integer(before))
            .set("mem_available_mib_after", Json::integer(after));
    }
    ipc::SpawningChannel::PreStart preStart;
    if (model_) {
        preStart = [this, &modelRecord, &modelAcquired](std::string& reason) {
            modelAcquired = model_->acquire(reason, modelRecord);
            return modelAcquired;
        };
    }
    if (!config_.worker.empty()) {
        // On-demand worker per task (plan §3.2), started lazily at the first model
        // exchange, i.e. after rule-first evidence. Lifecycle management comes in T06/T07.
        channel = std::make_unique<ipc::SpawningChannel>(
            splitArgs(config_.worker),
            [this, taskId, corr](bool ok, pid_t pid, const std::string& err) {
                Json t = Json::object();
                t.set("kind", Json::string(ok ? "worker_started" : "worker_start_failed"))
                    .set("task_id", Json::string(taskId))
                    .set("correlation_id", Json::string(corr));
                if (ok) {
                    t.set("pid", Json::integer(pid));
                } else {
                    t.set("error", Json::string(err));
                }
                tracer_.write(t);
            },
            cancel_, preStart);
    }
    const bool investigation = config_.investigation && scheduler::isInvestigationEvent(event);
    Json report;
    if (investigation) {
        scheduler::InvestigationRunner runner(*config_.investigation, channel.get(), tools_,
                                              [this](const Json& r) { tracer_.write(r); }, cancel_);
        report = runner.run(event, taskId);
    } else {
        scheduler::TaskRunner runner(config_.task, channel.get(), tools_, [this](const Json& r) { tracer_.write(r); },
                                     cancel_);
        report = runner.run(event, taskId);
    }
    if (model_ && modelAcquired) model_->release();
    if (!modelRecord.isNull()) report.set("model", modelRecord);
    // Mitigating application anomalies (C2) is not part of C1: no recovery for investigations.
    if (recovery_ && !investigation && !(cancel_ && cancel_->cancelled())) {
        // After the diagnosis and after the worker is gone: recovery never involves the model.
        if (channel && channel->started()) {
            Json t = Json::object();
            t.set("kind", Json::string("worker_stopped")).set("task_id", Json::string(taskId));
            t.set("correlation_id", Json::string(corr));
            t.set("how", Json::string(channel->stop(2000)));
            tracer_.write(t);
            channel.reset();
        }
        Json rec = recovery_->recover(event, report, taskId);
        rec.set("task_id", Json::string(taskId)).set("correlation_id", Json::string(corr));
        report.set("recovery", std::move(rec));
    }
    if (channel && channel->started()) {
        // Shutting down: a short grace (the worker sees EOF), then SIGTERM/SIGKILL.
        const int64_t grace = (cancel_ && cancel_->cancelled()) ? 300 : 2000;
        Json t = Json::object();
        t.set("kind", Json::string("worker_stopped")).set("task_id", Json::string(taskId));
        t.set("correlation_id", Json::string(corr));
        t.set("how", Json::string(channel->stop(grace)));
        tracer_.write(t);
    }
    return report;
}

}  // namespace edgeagent::runtime
