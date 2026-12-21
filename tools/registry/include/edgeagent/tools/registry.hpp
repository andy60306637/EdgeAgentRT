#pragma once

// Static registry of the read-only (L0) tool surface (plan §4.2): fixed names,
// typed arguments, per-tool deadline. No dynamic loading, no shell.
//
// The specs mirror schemas/tools/readonly_tool_call.v2.schema.json; a unit test
// parses that file and fails if the two drift apart.

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "edgeagent/ipc/cancel.hpp"
#include "edgeagent/json.hpp"

namespace edgeagent::tools {

struct ArgSpec {
    enum class Kind { kInt, kEnum, kString };
    std::string name;
    Kind kind = Kind::kInt;
    int64_t min = 0;
    int64_t max = 0;
    std::vector<std::string> values;  // kEnum
    size_t max_len = 0;               // kString
};

struct ToolSpec {
    std::string name;
    std::vector<ArgSpec> args;   // all required, no extra keys allowed
    bool terminal = false;       // no_tool: ends evidence gathering, executes nothing
};

const std::vector<ToolSpec>& readOnlyTools();
const ToolSpec* findTool(std::string_view name);

// Type/range/enum checks for one call; empty when valid.
std::vector<std::string> validateCall(const std::string& tool, const Json& arguments);

struct ToolResult {
    std::string status = "error";  // ok | error | unsupported | timeout | cancelled
    Json data;                     // evidence payload when ok
    std::string error;
};

// Runs argv (no shell, fixed argv), captures stdout up to maxBytes, and kills the child
// at the deadline or on cancel. Shared by the service tool and the service monitor.
struct CommandResult {
    std::string out;
    std::string error;      // set when the command could not be started (pipe/fork)
    bool exited = false;    // exited normally (exit_code valid)
    int exit_code = -1;     // 127: not found / exec failed
    bool timed_out = false;
    bool cancelled = false;
};
CommandResult runCapture(const std::vector<std::string>& argv, int64_t deadlineMs, const ipc::CancelToken* cancel,
                         std::size_t maxBytes = 65536);

// `systemctl show` output for one or more units: KEY=VALUE lines, one block per unit,
// blocks separated by a blank line.
using UnitProps = std::map<std::string, std::string>;
std::vector<UnitProps> parseSystemctlShow(const std::string& out);

// systemd unit state, behind an interface so tests need no systemd.
class ServiceQuery {
public:
    virtual ~ServiceQuery() = default;
    // {service_id, load_state, active_state, sub_state, result, exec_main_status, restarts,
    //  limits: {memory_max?, memory_high?, cpu_quota_per_sec?, tasks_max?}, drop_ins: [path]}
    virtual ToolResult query(const std::string& unit, int64_t deadlineMs) = 0;
    // {service_id, dependencies: [{unit, relation, <state as in query>}], truncated?}; relation is
    // requires|requisite|bindsto|wants|partof, or after for a unit it is only ordered after.
    virtual ToolResult dependencies(const std::string& unit, int64_t deadlineMs) = 0;
    // {service_id, invocation_id, untrusted: true, lines: [...], mentioned_units: [...]} for the
    // current or last run; mentioned_units lists other allow-listed units the lines name.
    virtual ToolResult logs(const std::string& unit, int lines, int64_t deadlineMs) = 0;
};

// `systemctl show` / `journalctl` via fork/exec with fixed argv (no shell) and a deadline.
class SystemctlQuery : public ServiceQuery {
public:
    static constexpr std::size_t kMaxDependencies = 8;
    explicit SystemctlQuery(std::string systemctl = "systemctl", const ipc::CancelToken* cancel = nullptr,
                            std::string journalctl = "journalctl")
        : systemctl_(std::move(systemctl)), journalctl_(std::move(journalctl)), cancel_(cancel) {}
    ToolResult query(const std::string& unit, int64_t deadlineMs) override;
    ToolResult dependencies(const std::string& unit, int64_t deadlineMs) override;
    ToolResult logs(const std::string& unit, int lines, int64_t deadlineMs) override;

private:
    std::string systemctl_;
    std::string journalctl_;
    const ipc::CancelToken* cancel_;
};

// The allow-listed units of get_service_status (also the units the service monitor watches).
const std::vector<std::string>& allowListedServices();

class ToolExecutor {
public:
    // `cancel` (optional) interrupts sampling windows; the result is then "cancelled".
    ToolExecutor(std::string procRoot, ServiceQuery* services, const ipc::CancelToken* cancel = nullptr)
        : procRoot_(std::move(procRoot)), services_(services), cancel_(cancel) {}
    virtual ~ToolExecutor() = default;
    // Arguments must already have passed validateCall(). Virtual for test doubles.
    virtual ToolResult run(const std::string& tool, const Json& arguments, int64_t deadlineMs);
    // The usual resident sizes (resource/usual_rss.hpp), read on each get_process_stats call; when
    // the file is there, each listed process gets usual_rss_kb (null: not running when the sizes
    // were learned) and the data gets usual_rss {learned_at, names}. "" = none.
    void setUsualRssPath(std::string path) { usualRssPath_ = std::move(path); }

private:
    ToolResult systemSnapshot(int64_t sampleMs, int64_t deadlineMs);
    ToolResult processStats(const std::string& sortBy, int64_t limit, int64_t deadlineMs);

    std::string procRoot_;
    std::string usualRssPath_;
    ServiceQuery* services_;
    const ipc::CancelToken* cancel_;
};

}  // namespace edgeagent::tools
