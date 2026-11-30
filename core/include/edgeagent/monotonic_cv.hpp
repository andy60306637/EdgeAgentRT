#pragma once

// Condition variable with deadlines on CLOCK_MONOTONIC, in the same millisecond time
// base as ipc::monotonicMs().
//
// Why not std::condition_variable::wait_for:
//  - libstdc++ implements it with pthread_cond_clockwait, which the GCC 11
//    ThreadSanitizer runtime does not intercept. The result is false "double lock"
//    and data-race reports, which would hide real ones.
//  - wait_until(system_clock) would be intercepted, but wall-clock deadlines jump
//    when NTP or an RTC sync adjusts the time, which is common on embedded devices.
// pthread_cond_timedwait with a CLOCK_MONOTONIC condattr avoids both problems.

#include <pthread.h>
#include <time.h>

#include <cstdint>
#include <mutex>

namespace edgeagent {

class MonotonicCondVar {
public:
    MonotonicCondVar() {
        pthread_condattr_t attr;
        pthread_condattr_init(&attr);
        pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
        pthread_cond_init(&cv_, &attr);
        pthread_condattr_destroy(&attr);
    }
    ~MonotonicCondVar() { pthread_cond_destroy(&cv_); }
    MonotonicCondVar(const MonotonicCondVar&) = delete;
    MonotonicCondVar& operator=(const MonotonicCondVar&) = delete;

    // Waits until notified or until `deadlineMs` (CLOCK_MONOTONIC, ms). The lock must be
    // held. Spurious wake-ups are possible: callers re-check their predicate in a loop.
    void waitUntil(std::unique_lock<std::mutex>& lock, int64_t deadlineMs) {
        if (deadlineMs < 0) deadlineMs = 0;
        timespec ts{};
        ts.tv_sec = static_cast<time_t>(deadlineMs / 1000);
        ts.tv_nsec = static_cast<long>((deadlineMs % 1000) * 1000000);
        pthread_cond_timedwait(&cv_, lock.mutex()->native_handle(), &ts);
    }
    void notifyOne() { pthread_cond_signal(&cv_); }
    void notifyAll() { pthread_cond_broadcast(&cv_); }

private:
    pthread_cond_t cv_;
};

}  // namespace edgeagent
