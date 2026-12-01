#pragma once

// edgeagent-helper core (M4, T05; ADR-21): the only code that changes system state.
//
// The helper runs as root because the image has no polkit (ADR-21). In exchange it does
// exactly one thing, and it re-checks everything itself instead of trusting agentd:
// - the caller must be agentd's uid (SO_PEERCRED);
// - the request must be one typed operation: restart_service for a unit in the helper's
//   own allow-list, or start_model / stop_model for the one model unit in its config (T06);
// - the unit must objectively need it, checked by the helper (failed state, or cgroup CPU
//   or memory use);
// - per-unit cooldown and hourly cap, persisted across restarts; nonces are single-use;
// - the attempt is recorded before systemctl runs, so a crash mid-restart still counts.
// It never takes a command line, a path or a PID from the request.

#include <sys/types.h>

#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <vector>

#include "edgeagent/json.hpp"
#include "edgeagent/tools/registry.hpp"

namespace edgeagent::actions {

struct HelperConfig {
    uid_t agentd_uid = 0;
    std::string agentd_user;  // when set (deployed configs), main() resolves it to agentd_uid
    std::vector<std::string> units;  // exact unit names the helper may restart
    int64_t cooldown_s = 60;         // between two restarts of one unit
    int64_t max_per_hour = 3;        // restarts of one unit in any 3600 s window
    double cpu_min_pct = 50.0;       // reason "cpu": unit cgroup CPU over 1 s, % of one core
    int64_t memory_min_mib = 200;    // reason "memory": unit cgroup memory.current
    int64_t restart_timeout_s = 30;  // systemctl restart deadline
    // M4-3 (T06): the agent's own model server, started and stopped on agentd's request.
    std::string model_unit;                // "" = start_model/stop_model are refused
    int64_t model_min_available_mib = 1800;  // start_model: MemAvailable the helper requires
    int64_t model_starts_per_hour = 30;
};

// Strict: unknown keys, wrong types, out-of-range values and units that are not
// "*.service" names are errors (the helper refuses to start). Exactly one of agentd_uid
// (tests) or agentd_user (deployment; resolved by the caller) is required.
bool parseHelperConfig(const Json& j, HelperConfig& out, std::string& error);

struct ActionRequest {
    std::string type;  // restart_service | start_model | stop_model
    std::string action_id;
    std::string task_id;
    std::string unit;
    std::string reason;  // failed | cpu | memory (restart_service only)
    std::string nonce;
};

// Shape only (types, lengths, character sets, enum); policy checks come after.
bool parseActionRequest(const Json& j, ActionRequest& out, std::string& error);

// What the helper reads and does on the system, behind an interface for tests.
class HelperSystem {
public:
    virtual ~HelperSystem() = default;
    // ActiveState, SubState, Result, MainPID, NRestarts of one unit.
    virtual bool unitState(const std::string& unit, tools::UnitProps& props, std::string& error) = 0;
    // The unit's cgroup: cpu.stat usage_usec and memory.current.
    virtual bool cpuUsageUsec(const std::string& unit, uint64_t& usec) = 0;
    virtual bool memoryCurrent(const std::string& unit, uint64_t& bytes) = 0;
    virtual void sleepMs(int64_t ms) = 0;
    // systemctl VERB UNIT, VERB = restart | start | stop.
    virtual bool unitCommand(const std::string& verb, const std::string& unit, int64_t timeoutMs,
                             std::string& error) = 0;
    virtual bool memAvailableMib(int64_t& mib) = 0;
    virtual int64_t wallSeconds() = 0;
};

class HelperCore {
public:
    // stateFile keeps the restart history (JSON); "" = in memory only (tests).
    HelperCore(HelperConfig config, HelperSystem& system, std::string stateFile);

    // One request from a peer with uid `peerUid`. Always returns an action_result:
    // status done | denied | failed, with a machine-readable code and the before/after state.
    Json handle(const Json& request, uid_t peerUid);

    // For tests and the startup log.
    const std::map<std::string, std::vector<int64_t>>& history() const { return history_; }

private:
    bool preconditionHolds(const ActionRequest& r, const tools::UnitProps& before, std::string& detail);
    Json handleModel(const ActionRequest& r, Json out);
    void load();
    bool save();

    HelperConfig config_;
    HelperSystem& system_;
    std::string stateFile_;
    std::map<std::string, std::vector<int64_t>> history_;  // unit -> restart times (wall s)
    std::deque<std::string> nonces_;                       // recent nonces (single use)
};

// The real system: systemctl via fixed argv, cgroup v2 files under cgroupRoot.
class LinuxHelperSystem : public HelperSystem {
public:
    LinuxHelperSystem(std::string systemctl, std::string cgroupRoot)
        : systemctl_(std::move(systemctl)), cgroupRoot_(std::move(cgroupRoot)) {}
    bool unitState(const std::string& unit, tools::UnitProps& props, std::string& error) override;
    bool cpuUsageUsec(const std::string& unit, uint64_t& usec) override;
    bool memoryCurrent(const std::string& unit, uint64_t& bytes) override;
    void sleepMs(int64_t ms) override;
    bool unitCommand(const std::string& verb, const std::string& unit, int64_t timeoutMs,
                     std::string& error) override;
    bool memAvailableMib(int64_t& mib) override;
    int64_t wallSeconds() override;

private:
    std::string systemctl_;
    std::string cgroupRoot_;
};

}  // namespace edgeagent::actions
