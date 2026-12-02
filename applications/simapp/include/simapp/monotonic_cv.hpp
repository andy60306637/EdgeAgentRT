#pragma once

// Condition variable with CLOCK_MONOTONIC deadlines (same approach as the agent's
// core/include/edgeagent/monotonic_cv.hpp; simapp keeps its own copy so the stand-in product does
// not depend on agent code).
//  - std::condition_variable::wait_for uses pthread_cond_clockwait, which GCC 11's ThreadSanitizer
//    does not intercept (false "double lock" and race reports);
//  - wall-clock deadlines jump when the clock is set, which is common on embedded devices.

#include <pthread.h>
#include <time.h>

#include <cstdint>
#include <mutex>

namespace simapp {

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

    // Waits until notified or `timeoutMs` passes. The lock must be held; callers re-check.
    void waitFor(std::unique_lock<std::mutex>& lock, int64_t timeoutMs) {
        timespec now{};
        clock_gettime(CLOCK_MONOTONIC, &now);
        const int64_t ns = static_cast<int64_t>(now.tv_nsec) + (timeoutMs % 1000) * 1000000;
        timespec ts{};
        ts.tv_sec = now.tv_sec + static_cast<time_t>(timeoutMs / 1000 + ns / 1000000000);
        ts.tv_nsec = static_cast<long>(ns % 1000000000);
        pthread_cond_timedwait(&cv_, lock.mutex()->native_handle(), &ts);
    }
    void notifyOne() { pthread_cond_signal(&cv_); }
    void notifyAll() { pthread_cond_broadcast(&cv_); }

private:
    pthread_cond_t cv_;
};

}  // namespace simapp
