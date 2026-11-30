#pragma once

// Cooperative cancellation for every blocking wait in agentd (M2-2).
//
// cancel() makes an eventfd readable. Every wait that polls a file descriptor
// (worker IPC, the systemctl pipe) also polls this fd, and every timed sleep
// (tool sampling windows) is a poll on it. So a shutdown interrupts a 60 s model
// exchange or a 1 s sampling window at once, instead of waiting it out. The token
// is one-shot: once cancelled it stays cancelled.

#include <atomic>
#include <cstdint>

namespace edgeagent::ipc {

class CancelToken {
public:
    CancelToken();
    ~CancelToken();
    CancelToken(const CancelToken&) = delete;
    CancelToken& operator=(const CancelToken&) = delete;

    // Idempotent; safe from any thread.
    void cancel();
    bool cancelled() const { return cancelled_.load(std::memory_order_acquire); }
    // Readable (POLLIN) once cancelled; -1 if the eventfd could not be created
    // (cancellation then only takes effect at the next cancelled() check).
    int fd() const { return fd_; }
    // Sleeps until `deadlineMs` (CLOCK_MONOTONIC). Returns false if cancelled first.
    bool sleepUntil(int64_t deadlineMs) const;

private:
    std::atomic<bool> cancelled_{false};
    int fd_ = -1;
};

// Sleeps until `deadlineMs`; interruptible when `token` is non-null.
bool sleepUntil(int64_t deadlineMs, const CancelToken* token);

}  // namespace edgeagent::ipc
