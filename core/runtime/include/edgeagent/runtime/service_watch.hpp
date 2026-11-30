#pragma once

// Service monitor logic (T04). Pure, no I/O: the services thread polls
// `systemctl show -p ... UNIT...` once per interval and feeds each unit's properties
// to ServiceTracker, which raises an event only on a transition:
//   failed_at_start  the unit is already failed when agentd first sees it
//   entered_failed   ActiveState became "failed"
//   restarted        NRestarts grew: the unit crashed and systemd restarted it
//                    (Restart=on-failure units may never be seen as "failed")
// A unit that stays failed raises nothing more. An absent unit (LoadState=not-found,
// e.g. a reset transient unit) resets its history. Polling can miss a failure that
// is both entered and cleared within one interval; NRestarts covers the restart case.

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "edgeagent/json.hpp"

namespace edgeagent::runtime {

using UnitProps = std::map<std::string, std::string>;

// `systemctl show` output for one or more units: KEY=VALUE lines, units separated by
// a blank line. Blocks without an Id are dropped.
std::vector<UnitProps> parseSystemctlShow(const std::string& out);

// The argv for one poll of `units`.
std::vector<std::string> systemctlShowArgv(const std::string& systemctl, const std::vector<std::string>& units);

class ServiceTracker {
public:
    // Returns the event to raise for this observation, if any.
    std::optional<Json> observe(const UnitProps& props);

private:
    struct Prev {
        std::string active;
        int64_t restarts = 0;
    };
    std::map<std::string, Prev> prev_;
};

}  // namespace edgeagent::runtime
