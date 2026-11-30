#pragma once

// agentd daemon mode (M2-3, ADR-08): thread-per-module around one bounded EventQueue.
//
//   monitor thread    samples CPU and MemAvailable each interval; ThresholdDetectors raise
//                     cpu_runaway / memory_pressure events (producer)
//   services thread   polls the watched systemd units; ServiceTracker raises service_failed
//                     on a transition (T04; producer)
//   intake thread     reads JSON-line events from a FIFO (--event-fifo; producer)
//   scheduler thread  the only owner of task state: pops events, runs one task at a time
//                     (consumer)
//   main thread       consumes SIGTERM/SIGINT, writes health records, talks to systemd
//                     (READY/STATUS/STOPPING; WATCHDOG=1 only while no thread is stalled, T09),
//                     stops and joins
//
// Shutdown order: cancel the token (interrupts every wait, including an in-flight task),
// close the queue, join the producers, then the scheduler, then drain and count what
// was left. A trace record "agentd_stopped" carries the queue accounting.

#include <signal.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "edgeagent/runtime/agent.hpp"

namespace edgeagent::runtime {

struct DaemonConfig {
    AgentConfig agent;
    std::string reportDir;
    bool cpuMonitor = true;
    bool memoryMonitor = true;
    bool serviceMonitor = true;
    std::vector<std::string> watchUnits;  // empty = the allow-listed units of get_service_status
    int64_t serviceIntervalMs = 2000;
    double cpuThresholdPct = 85.0;
    int cpuSamples = 3;
    double memAvailablePct = 10.0;  // memory_pressure when MemAvailable/MemTotal <= this
    int memSamples = 3;
    int64_t sampleIntervalMs = 1000;
    int64_t reraiseMs = 60000;  // a persisting condition is raised again at most this often
    std::size_t queueCapacity = 32;
    std::string eventFifo;  // "" = no intake thread
    int64_t healthIntervalMs = 10000;
    int maxTasks = 0;  // stop after this many tasks (0 = never); for tests
};

// Blocks until a stop signal (or maxTasks); returns the process exit code.
int runDaemon(const DaemonConfig& config, Tracer& tracer, const sigset_t& stopSignals);

}  // namespace edgeagent::runtime
