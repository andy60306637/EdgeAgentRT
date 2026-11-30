#pragma once

// Monitor detectors (M2-3). Pure logic, no I/O and no threads, so they are unit-tested
// directly. The monitor thread feeds them one sample per interval.

#include <cstdint>

#include "edgeagent/json.hpp"

namespace edgeagent::runtime {

struct DetectorConfig {
    double threshold = 0;
    int samples = 3;             // consecutive breaching samples before the first raise
    int64_t reraise_ms = 60000;  // while the breach persists, raise again at most this often
};

// Raises once per episode, after `samples` consecutive breaching samples. While the
// breach persists it re-raises every `reraise_ms`. One non-breaching sample ends the
// episode. The scheduler is therefore not flooded by a condition that lasts minutes,
// and a condition that comes back is reported again.
class ThresholdDetector {
public:
    // highIsBad: breach when value >= threshold (CPU busy); otherwise value <= threshold
    // (MemAvailable %).
    ThresholdDetector(DetectorConfig config, bool highIsBad) : config_(config), highIsBad_(highIsBad) {}
    // True when an event should be raised for this sample.
    bool feed(double value, int64_t nowMs);
    int consecutive() const { return consecutive_; }
    bool inEpisode() const { return episode_; }

private:
    DetectorConfig config_;
    bool highIsBad_;
    int consecutive_ = 0;
    bool episode_ = false;
    int64_t lastRaiseMs_ = 0;
};

// Event bodies (type/source/severity/data); ids and clocks are added by normaliseEvent.
Json makeCpuEvent(double busyPct, int consecutive, double thresholdPct);
Json makeMemoryEvent(double availablePct, uint64_t availableKb, uint64_t totalKb, int consecutive,
                     double thresholdPct);

}  // namespace edgeagent::runtime
