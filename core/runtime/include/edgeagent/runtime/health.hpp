#pragma once

// Thread health (Health Monitor, plan §3.3; watchdog integration is T09).
//
// Each module thread beats with its current state and the longest it may legitimately
// go without another beat in that state:
//  - idle loops beat every wake-up and get a short budget;
//  - the scheduler beats "busy" before a task, with a budget of the task deadline plus
//    a grace period.
// A thread over its budget is "stalled". The health snapshot reports it, and later a
// systemd watchdog will stop being fed. A single live thread therefore cannot hide a
// hung one (ADR-08).

#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "edgeagent/json.hpp"

namespace edgeagent::runtime {

class Health {
public:
    void beat(const std::string& thread, const std::string& state, int64_t budgetMs, int64_t nowMs);
    // Marks a thread as finished (joined threads are never stalled).
    void finished(const std::string& thread, int64_t nowMs);
    // {"status": "ok"|"degraded", "threads": {name: {state, age_ms, budget_ms, beats}}}
    Json snapshot(int64_t nowMs, std::vector<std::string>* stalled = nullptr) const;

private:
    struct Entry {
        std::string state;
        int64_t last_ms = 0;
        int64_t budget_ms = 0;
        uint64_t beats = 0;
        bool done = false;
    };
    mutable std::mutex mu_;
    std::map<std::string, Entry> threads_;
};

}  // namespace edgeagent::runtime
