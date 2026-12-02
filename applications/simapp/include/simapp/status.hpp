#pragma once

// State shared between the app's threads: atomics only, no locks on the hot paths.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace simapp {

inline int64_t monoMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Liveness of one thread: it calls tick() at least once per loop iteration.
struct Beat {
    explicit Beat(std::string n) : name(std::move(n)) {}
    std::string name;
    std::atomic<int64_t> lastMs{0};
    std::atomic<bool> active{false};
    void start() {
        lastMs.store(monoMs());
        active.store(true);
    }
    void tick() { lastMs.store(monoMs()); }
    void finish() { active.store(false); }
};

struct Status {
    int64_t startMs = monoMs();

    std::atomic<bool> stop{false};
    std::atomic<bool> ready{false};
    std::atomic<bool> stalled{false};  // a thread stopped ticking: main stops feeding the watchdog

    // video
    std::atomic<bool> videoRunning{false};
    std::atomic<uint64_t> frames{0};
    std::atomic<int> fpsX10{0};
    std::atomic<int> targetFps{0};

    // network
    std::atomic<bool> peerSeen{false};
    std::atomic<int> connections{0};
    std::atomic<uint64_t> requests{0};

    // degraded parts, for the ready line and the heartbeat
    void addDegraded(const std::string& what) {
        std::lock_guard<std::mutex> lock(mutex_);
        degraded_.push_back(what);
    }
    std::vector<std::string> degraded() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return degraded_;
    }

    // Registered before any thread starts; read by the health thread afterwards.
    Beat& registerBeat(const std::string& name) {
        beats.emplace_back(name);
        return beats.back();
    }
    std::deque<Beat> beats;

private:
    mutable std::mutex mutex_;
    std::vector<std::string> degraded_;
};

}  // namespace simapp
