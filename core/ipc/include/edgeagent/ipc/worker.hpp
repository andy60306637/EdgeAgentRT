#pragma once

// ai-worker process and reasoning channel.
//
// agentd starts the worker itself over a socketpair (the worker's end is fd 3),
// so there is no filesystem socket to protect and no other process can connect:
// the peer is authenticated by construction. The worker never receives agentd's
// other file descriptors (everything else is close-on-exec).

#include <sys/types.h>

#include <cstdint>
#include <string>
#include <vector>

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
    explicit WorkerChannel(int fd) : fd_(fd) {}
    ExchangeResult exchange(const Json& request, int64_t deadlineMs) override;

private:
    int fd_;
    FrameDecoder decoder_;
};

}  // namespace edgeagent::ipc
