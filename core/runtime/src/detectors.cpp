#include "edgeagent/runtime/detectors.hpp"

namespace edgeagent::runtime {

bool ThresholdDetector::feed(double value, int64_t nowMs) {
    const bool breach = highIsBad_ ? value >= config_.threshold : value <= config_.threshold;
    if (!breach) {
        consecutive_ = 0;
        episode_ = false;
        return false;
    }
    ++consecutive_;
    if (consecutive_ < config_.samples) return false;
    if (!episode_) {
        episode_ = true;
        lastRaiseMs_ = nowMs;
        return true;
    }
    if (nowMs - lastRaiseMs_ >= config_.reraise_ms) {
        lastRaiseMs_ = nowMs;
        return true;
    }
    return false;
}

Json makeCpuEvent(double busyPct, int consecutive, double thresholdPct) {
    Json data = Json::object();
    data.set("busy_pct", Json::number(busyPct, 2))
        .set("consecutive_samples", Json::integer(consecutive))
        .set("threshold_pct", Json::number(thresholdPct, 1));
    Json e = Json::object();
    e.set("type", Json::string("cpu_runaway"))
        .set("source", Json::string("system_monitor"))
        .set("severity", Json::string(busyPct >= 95.0 ? "critical" : "warning"))
        .set("resource_id", Json::string("system"))
        .set("data", std::move(data));
    return e;
}

Json makeMemoryEvent(double availablePct, uint64_t availableKb, uint64_t totalKb, int consecutive,
                     double thresholdPct) {
    Json data = Json::object();
    data.set("available_pct", Json::number(availablePct, 2))
        .set("available_kb", Json::integer(static_cast<int64_t>(availableKb)))
        .set("total_kb", Json::integer(static_cast<int64_t>(totalKb)))
        .set("consecutive_samples", Json::integer(consecutive))
        .set("threshold_pct", Json::number(thresholdPct, 1));
    Json e = Json::object();
    e.set("type", Json::string("memory_pressure"))
        .set("source", Json::string("system_monitor"))
        .set("severity", Json::string(availablePct <= thresholdPct / 2 ? "critical" : "warning"))
        .set("resource_id", Json::string("system"))
        .set("data", std::move(data));
    return e;
}

}  // namespace edgeagent::runtime
