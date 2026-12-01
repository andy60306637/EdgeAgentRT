#pragma once

// On-demand model server (M4-3, T06; ADR-04): agentd starts llama-server only when a task
// needs the model, keeps it warm for a while, and stops it when idle or under memory pressure.
//
// agentd cannot start or stop system units itself (ADR-21), so start and stop go through
// edgeagent-helper's start_model / stop_model. The helper names the unit from its own config
// and repeats the memory check before starting.
//
// Admission comes first: the model is started only if MemAvailable covers its measured
// footprint plus a margin. A failed start or load backs off exponentially, and meanwhile tasks
// use the rule. All of this is decided before the first model exchange, so a task the rule
// settles never touches the model.

#include <cstdint>
#include <deque>
#include <functional>
#include <string>

#include "edgeagent/ipc/cancel.hpp"
#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/json.hpp"
#include "edgeagent/recovery/recovery.hpp"

namespace edgeagent::runtime {

struct ModelConfig {
    bool managed = false;           // false: the model server is someone else's business
    int port = 8080;                // llama-server on 127.0.0.1
    int64_t needMib = 1600;         // measured: 1.5B Q4_K_M server takes ~1560 MiB of system memory
    int64_t marginMib = 512;        // left for everything else
    int64_t loadTimeoutMs = 90000;  // start until /health answers 200
    // Keep-alive (T07, E3, E3b). Fixed (the default): the model is stopped after keepAliveMs idle.
    // Adaptive (opt-in): the window follows the recent idle gaps between tasks (see keepAliveFor).
    // E3b failed the adaptive default on its held-out trace, so the default is fixed 60 s.
    bool adaptive = false;
    int64_t keepAliveMs = 60000;        // fixed mode: idle time before the model is stopped
    int64_t minKeepAliveMs = 0;         // adaptive: the window when nothing suggests a next task soon
    int64_t maxKeepAliveMs = 300000;    // adaptive: never hold an idle model longer than this
    int startsPerHour = 30;             // the helper's model_starts_per_hour (it refuses beyond)
    int64_t backoffMs = 60000;      // after a failed start or load, doubling...
    int64_t maxBackoffMs = 600000;  // ...up to this
};

// What the lifecycle needs from the system, behind an interface for tests.
class ModelControl {
public:
    virtual ~ModelControl() = default;
    virtual Json start(int64_t deadlineMs) = 0;  // the helper's action_result
    virtual Json stop(int64_t deadlineMs) = 0;
    virtual bool healthy(int64_t deadlineMs) = 0;
    virtual int64_t memAvailableMib() = 0;  // -1 when unknown
};

// The real one: helper requests, HTTP GET /health on 127.0.0.1:port, /proc/meminfo.
class HelperModelControl : public ModelControl {
public:
    HelperModelControl(recovery::ActionExecutor& executor, int port, std::string procRoot);
    Json start(int64_t deadlineMs) override;
    Json stop(int64_t deadlineMs) override;
    bool healthy(int64_t deadlineMs) override;
    int64_t memAvailableMib() override;

private:
    Json request(const char* type, int64_t deadlineMs);
    recovery::ActionExecutor& executor_;
    int port_;
    std::string procRoot_;
    uint64_t seq_ = 0;
};

// The adaptive keep-alive (T07). `gaps` are the most recent idle gaps (release until the next
// acquire, ms; queued work gives a few seconds: the next task's evidence collection); `startsLastHour` counts model starts in the last 3600 s.
//  - starts at half the helper's hourly cap or more: hold for maxKeepAliveMs, so the cap is never
//    the thing that stops the model (hysteresis: it stays there until the starts age out);
//  - no gap yet: minKeepAliveMs;
//  - otherwise 1.5 x the median gap, if that is within maxKeepAliveMs: hold through the gap that
//    is expected next; beyond it the next task is too far away to be worth the memory, so
//    minKeepAliveMs.
int64_t keepAliveFor(const ModelConfig& c, const std::deque<int64_t>& gaps, int startsLastHour);

// GET /health on 127.0.0.1:port; true on an HTTP 200 before the deadline.
bool httpHealthOk(int port, int64_t deadlineMs, const ipc::CancelToken* cancel);

class ModelLifecycle {
public:
    ModelLifecycle(ModelConfig config, ModelControl& control, std::function<void(const Json&)> trace,
                   const ipc::CancelToken* cancel);

    // Before a task's first model exchange. True when the model answers; otherwise `reason`
    // says why (admission, backoff, start, load) and the task uses the rule. `record` (the
    // report's "model" section) is filled either way.
    bool acquire(std::string& reason, Json& record);
    void release();                       // the task is done with the model
    // Stops an idle model once its keep-alive has run out. Never while `workPending` (an event is
    // queued): the next task would only start it again (E3: D0 restarted it between queued tasks).
    void tick(bool workPending = false);
    int64_t keepAliveMs() const;          // the current window (fixed, or adaptive from the gaps)
    bool unload(const std::string& why);  // memory pressure, shutdown; true if it was running
    bool ready() const { return state_ == State::kReady; }
    bool managed() const { return config_.managed; }
    void setClock(std::function<int64_t()> clock) { clock_ = std::move(clock); }  // tests
    int64_t acquireBudgetMs() const { return config_.managed ? config_.loadTimeoutMs + 45000 : 0; }

private:
    enum class State { kUnloaded, kReady, kBackoff };
    void fail(const std::string& why);
    void traceRecord(const char* kind, Json record);
    int64_t now() const { return clock_ ? clock_() : ipc::monotonicMs(); }
    int startsLastHour();

    ModelConfig config_;
    ModelControl& control_;
    std::function<void(const Json&)> trace_;
    const ipc::CancelToken* cancel_;
    State state_ = State::kUnloaded;
    int64_t lastUseMs_ = 0;
    int64_t backoffUntilMs_ = 0;
    int64_t nextBackoffMs_ = 0;
    bool inUse_ = false;
    int64_t lastReleaseMs_ = -1;   // -1: no task has used the model yet
    std::deque<int64_t> gaps_;     // the last kGapHistory idle gaps
    std::deque<int64_t> starts_;   // start requests the helper accepted, last hour
    std::function<int64_t()> clock_;
    static constexpr size_t kGapHistory = 5;
};

}  // namespace edgeagent::runtime
