#pragma once

// Health thread: the heartbeat line, per-thread liveness and benign noise.
//   H100 heartbeat: uptime, state, frame rate, frames, connections, requests, RSS
//   H190 a thread stopped responding (main then stops feeding the systemd watchdog)
//   H191 the thread responds again
//   V150 benign "slow frame" warning at a configured rate (normal runs are not silent)

#include "simapp/config.hpp"
#include "simapp/faults.hpp"
#include "simapp/status.hpp"

namespace simapp {

class Health {
public:
    Health(const Config& config, Status& status, Faults& faults);
    void run(Beat& beat);

    static long rssKib();

private:
    const Config& config_;
    Status& status_;
    Faults& faults_;
};

}  // namespace simapp
