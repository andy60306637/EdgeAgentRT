#pragma once

// ai-worker process and reasoning channel.
//
// agentd starts the worker itself over a socketpair (the worker's end is fd 3),
// so there is no filesystem socket to protect and no other process can connect:
// the peer is authenticated by construction. The worker never receives agentd's
// other file descriptors (everything else is close-on-exec).

#include <sys/types.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "edgeagent/ipc/cancel.hpp"
#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/json.hpp"

namespace edgeagent::ipc {

class WorkerProcess {
public:
    WorkerProcess() = default;
    ~WorkerProcess();
    WorkerProcess(const WorkerProcess&) = delete;
    WorkerProcess& operator=(const WorkerProcess&) = delete;

    // argv[0] is looked up in PATH. On success fd() is agentd's socket end.
    bool start(const std::vector<std::string>& argv, std::string& error);
    // Closes the socket (worker sees EOF), waits up to graceMs, then SIGTERM, then SIGKILL.
    // Returns a description of how the worker ended.
    std::string stop(int64_t graceMs = 2000);
    bool running() const { return pid_ > 0; }
    int fd() const { return fd_; }
    pid_t pid() const { return pid_; }

private:
    int fd_ = -1;
    pid_t pid_ = -1;
};

struct ExchangeResult {
    IoStatus status = IoStatus::kIoError;
    Json reply;               // valid only when status == kOk
    std::string error;        // detail for non-ok results (incl. JSON parse errors)
    uint32_t stale_dropped = 0;
    bool model_unavailable = false;  // the pre-start check refused (T06): use the rule
};

// One request -> one reply exchange, keyed by (task_id, step). Replies for any
// other (task_id, step) are counted and dropped, never returned.
class ReasoningChannel {
public:
    virtual ~ReasoningChannel() = default;
    virtual ExchangeResult exchange(const Json& request, int64_t deadlineMs) = 0;
};

class WorkerChannel : public ReasoningChannel {
public:
    // With `cancel`, an exchange returns kCancelled as soon as the token is cancelled.
    explicit WorkerChannel(int fd, const CancelToken* cancel = nullptr) : fd_(fd), cancel_(cancel) {}
    ExchangeResult exchange(const Json& request, int64_t deadlineMs) override;

private:
    int fd_;
    const CancelToken* cancel_;
    FrameDecoder decoder_;
};

// Starts the worker lazily, on the first exchange. With rule-first evidence the
// rule's tools run before the first exchange, so the worker's interpreter start-up
// no longer shows up in the rule's CPU sample (E2 v2 finding: 'python3' in F01 evidence).
class SpawningChannel : public ReasoningChannel {
public:
    using StartHook = std::function<void(bool ok, pid_t pid, const std::string& error)>;
    // Runs before the worker is spawned (T06: make sure the model server is up). false = no
    // worker for this task; `reason` goes into the exchange error.
    using PreStart = std::function<bool(std::string& reason)>;
    SpawningChannel(std::vector<std::string> argv, StartHook onStart, const CancelToken* cancel = nullptr,
                    PreStart preStart = nullptr)
        : argv_(std::move(argv)), onStart_(std::move(onStart)), cancel_(cancel), preStart_(std::move(preStart)) {}
    ExchangeResult exchange(const Json& request, int64_t deadlineMs) override;
    bool started() const { return attempted_; }
    // Description of how the worker ended ("" if it was never started).
    std::string stop(int64_t graceMs = 2000);

private:
    std::vector<std::string> argv_;
    StartHook onStart_;
    const CancelToken* cancel_;
    PreStart preStart_;
    bool refused_ = false;
    bool attempted_ = false;
    std::string startError_;
    WorkerProcess process_;
    std::unique_ptr<WorkerChannel> channel_;
};

}  // namespace edgeagent::ipc
