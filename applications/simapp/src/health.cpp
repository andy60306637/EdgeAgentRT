#include "simapp/health.hpp"

#include "simapp/log.hpp"

#include <unistd.h>

#include <cstdio>
#include <fstream>
#include <map>
#include <random>
#include <thread>

namespace simapp {

Health::Health(const Config& config, Status& status, Faults& faults) : config_(config), status_(status), faults_(faults) {}

long Health::rssKib() {
    std::ifstream f("/proc/self/statm");
    long size = 0;
    long resident = 0;
    if (!(f >> size >> resident)) return -1;
    return resident * (sysconf(_SC_PAGESIZE) / 1024);
}

void Health::run(Beat& beat) {
    logs::nameThread("health");
    const auto log = logs::get("simapp.health");
    const auto vlog = logs::get("simapp.video");
    beat.start();
    std::mt19937 rng(config_.seed);
    std::uniform_int_distribution<int> perMille(0, 999);
    std::uniform_int_distribution<int> slowMs(45, 120);
    std::map<std::string, bool> stalled;
    int64_t nextHeartbeat = monoMs() + static_cast<int64_t>(config_.heartbeatS) * 1000;
    uint64_t lastFrames = status_.frames.load();
    int64_t lastBeatMs = monoMs();
    bool hung = false;

    while (!status_.stop.load()) {
        if (faults_.hangDue("health")) hung = true;
        if (hung) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            continue;
        }
        beat.tick();
        const int64_t now = monoMs();

        bool anyStalled = false;
        for (auto& b : status_.beats) {
            if (!b.active.load() || &b == &beat) continue;
            const int64_t age = now - b.lastMs.load();
            const bool isStalled = age > static_cast<int64_t>(config_.stallS) * 1000;
            bool& was = stalled[b.name];
            if (isStalled && !was) {
                logs::error(log, "H190", "thread " + b.name + " has not responded for " + std::to_string(age / 1000) + " s");
            } else if (!isStalled && was) {
                logs::info(log, "H191", "thread " + b.name + " responds again");
            }
            was = isStalled;
            anyStalled = anyStalled || isStalled;
        }
        status_.stalled.store(anyStalled);

        if (now >= nextHeartbeat) {
            nextHeartbeat += static_cast<int64_t>(config_.heartbeatS) * 1000;
            const auto degraded = status_.degraded();
            std::string state = status_.ready.load() ? (degraded.empty() ? "running" : "degraded") : "starting";
            // From the frame counter, not the video thread: frames keep flowing in GStreamer's own
            // threads even when the video control thread is stuck.
            const uint64_t frames = status_.frames.load();
            char fps[16];
            std::snprintf(fps, sizeof fps, "%.1f",
                          static_cast<double>(frames - lastFrames) * 1000.0 / static_cast<double>(now - lastBeatMs));
            lastFrames = frames;
            lastBeatMs = now;
            logs::info(log, "H100",
                       "heartbeat uptime_s=" + std::to_string((now - status_.startMs) / 1000) + " state=" + state +
                           " fps=" + fps + " frames=" + std::to_string(frames) +
                           " connections=" + std::to_string(status_.connections.load()) +
                           " requests=" + std::to_string(status_.requests.load()) + " rss_kib=" + std::to_string(rssKib()));
            if (status_.videoRunning.load() && perMille(rng) < config_.slowFramePerMille)
                logs::warn(vlog, "V150", "slow frame: processing took " + std::to_string(slowMs(rng)) + " ms");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    beat.finish();
}

}  // namespace simapp
