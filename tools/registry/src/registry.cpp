#include "edgeagent/tools/registry.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/resource/snapshot.hpp"

namespace edgeagent::tools {

namespace {

using Kind = ArgSpec::Kind;

std::vector<ToolSpec> makeSpecs() {
    std::vector<ToolSpec> v;
    v.push_back({"get_system_snapshot", {{"sample_ms", Kind::kInt, 100, 5000, {}, 0}}, false});
    v.push_back({"get_process_stats",
                 {{"sort_by", Kind::kEnum, 0, 0, {"cpu", "rss"}, 0}, {"limit", Kind::kInt, 1, 10, {}, 0}},
                 false});
    v.push_back({"get_service_status",
                 {{"service_id", Kind::kEnum, 0, 0,
                   {"edgeagent-demo-worker.service", "systemd-networkd.service", "nvfancontrol.service"}, 0}},
                 false});
    v.push_back({"no_tool", {{"reason", Kind::kString, 0, 0, {}, 200}}, true});
    return v;
}

ToolResult cancelledResult() {
    ToolResult r;
    r.status = "cancelled";
    r.error = "cancelled (agentd is stopping)";
    return r;
}

}  // namespace

const std::vector<ToolSpec>& readOnlyTools() {
    static const std::vector<ToolSpec> specs = makeSpecs();
    return specs;
}

const ToolSpec* findTool(std::string_view name) {
    for (const auto& t : readOnlyTools()) {
        if (t.name == name) return &t;
    }
    return nullptr;
}

std::vector<std::string> validateCall(const std::string& tool, const Json& arguments) {
    std::vector<std::string> errors;
    const ToolSpec* spec = findTool(tool);
    if (!spec) {
        errors.push_back("unknown tool '" + tool + "'");
        return errors;
    }
    if (!arguments.isObject()) {
        errors.push_back("arguments must be an object");
        return errors;
    }
    for (const auto& m : arguments.members()) {
        const bool known = std::any_of(spec->args.begin(), spec->args.end(),
                                       [&](const ArgSpec& a) { return a.name == m.first; });
        if (!known) errors.push_back("unexpected argument '" + m.first + "'");
    }
    for (const auto& a : spec->args) {
        const Json* v = arguments.find(a.name);
        if (!v) {
            errors.push_back("missing argument '" + a.name + "'");
            continue;
        }
        switch (a.kind) {
            case Kind::kInt:
                if (!v->isInt() || v->asInt() < a.min || v->asInt() > a.max) {
                    errors.push_back(a.name + " must be an integer " + std::to_string(a.min) + ".." +
                                     std::to_string(a.max));
                }
                break;
            case Kind::kEnum:
                if (!v->isString() || std::find(a.values.begin(), a.values.end(), v->asString()) == a.values.end()) {
                    errors.push_back(a.name + " is not an allowed value");
                }
                break;
            case Kind::kString:
                if (!v->isString() || v->asString().size() > a.max_len) {
                    errors.push_back(a.name + " must be a string of at most " + std::to_string(a.max_len) + " bytes");
                }
                break;
        }
    }
    return errors;
}

const std::vector<std::string>& allowListedServices() {
    return findTool("get_service_status")->args.front().values;
}

CommandResult runCapture(const std::vector<std::string>& argv, int64_t deadlineMs, const ipc::CancelToken* cancel,
                         std::size_t maxBytes) {
    CommandResult r;
    if (argv.empty()) {
        r.error = "empty command";
        return r;
    }
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) != 0) {
        r.error = std::string("pipe: ") + std::strerror(errno);
        return r;
    }
    std::vector<char*> args;
    for (const auto& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);
    const pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        r.error = std::string("fork: ") + std::strerror(errno);
        return r;
    }
    if (pid == 0) {
        dup2(pipefd[1], 1);
        const int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, 0);
            dup2(devnull, 2);
        }
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, nullptr);
        signal(SIGPIPE, SIG_DFL);
        execvp(args[0], args.data());
        _exit(127);
    }
    close(pipefd[1]);
    for (;;) {
        if (cancel && cancel->cancelled()) {
            r.cancelled = true;
            break;
        }
        const int64_t left = deadlineMs - ipc::monotonicMs();
        if (left <= 0) {
            r.timed_out = true;
            break;
        }
        pollfd p[2] = {{pipefd[0], POLLIN, 0}, {cancel ? cancel->fd() : -1, POLLIN, 0}};
        const nfds_t nfds = (cancel && cancel->fd() >= 0) ? 2 : 1;
        const int pr = poll(p, nfds, static_cast<int>(std::min<int64_t>(left, cancel && nfds == 1 ? 50 : 1000)));
        if (pr < 0 && errno != EINTR) break;
        if (pr <= 0) continue;
        if (nfds == 2 && (p[1].revents & POLLIN)) continue;  // cancelled: handled at the top
        if (!(p[0].revents & (POLLIN | POLLHUP | POLLERR))) continue;
        char buf[4096];
        const ssize_t n = read(pipefd[0], buf, sizeof(buf));
        if (n <= 0) break;
        if (r.out.size() < maxBytes) {
            r.out.append(buf, std::min<std::size_t>(static_cast<std::size_t>(n), maxBytes - r.out.size()));
        }
    }
    close(pipefd[0]);
    if (r.timed_out || r.cancelled) kill(pid, SIGKILL);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    r.exited = WIFEXITED(status);
    r.exit_code = r.exited ? WEXITSTATUS(status) : -1;
    return r;
}

ToolResult SystemctlQuery::query(const std::string& unit, int64_t deadlineMs) {
    ToolResult r;
    const std::vector<std::string> argv = {systemctl_, "show", unit, "--no-pager",
                                           "-p", "LoadState",  "-p", "ActiveState", "-p", "SubState",
                                           "-p", "Result",     "-p", "ExecMainStatus", "-p", "NRestarts"};
    const CommandResult c = runCapture(argv, deadlineMs, cancel_, 8192);
    if (!c.error.empty()) {
        r.error = c.error;
        return r;
    }
    if (c.cancelled) return cancelledResult();
    if (c.timed_out) {
        r.status = "timeout";
        r.error = "systemctl did not answer before the deadline";
        return r;
    }
    const std::string& out = c.out;
    if (!c.exited || c.exit_code != 0) {
        r.status = c.exited && c.exit_code == 127 ? "unsupported" : "error";
        r.error = "systemctl failed";
        return r;
    }
    r.data = Json::object();
    r.data.set("service_id", Json::string(unit));
    size_t start = 0;
    while (start < out.size()) {
        size_t end = out.find('\n', start);
        if (end == std::string::npos) end = out.size();
        const std::string line = out.substr(start, end - start);
        start = end + 1;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(0, eq);
        const std::string value = line.substr(eq + 1);
        static const std::pair<const char*, const char*> names[] = {
            {"LoadState", "load_state"}, {"ActiveState", "active_state"}, {"SubState", "sub_state"},
            {"Result", "result"},        {"ExecMainStatus", "exec_main_status"}, {"NRestarts", "restarts"}};
        for (const auto& n : names) {
            if (key != n.first) continue;
            const bool numeric = !value.empty() && std::all_of(value.begin(), value.end(), ::isdigit);
            if (numeric && (key == "ExecMainStatus" || key == "NRestarts")) {
                r.data.set(n.second, Json::integer(std::stoll(value)));
            } else {
                r.data.set(n.second, Json::string(value));
            }
        }
    }
    r.status = "ok";
    return r;
}

ToolResult ToolExecutor::run(const std::string& tool, const Json& arguments, int64_t deadlineMs) {
    if (tool == "get_system_snapshot") {
        return systemSnapshot(arguments.find("sample_ms")->asInt(), deadlineMs);
    }
    if (tool == "get_process_stats") {
        return processStats(arguments.find("sort_by")->asString(), arguments.find("limit")->asInt(), deadlineMs);
    }
    if (tool == "get_service_status") {
        if (!services_) {
            ToolResult r;
            r.status = "unsupported";
            r.error = "no service query backend";
            return r;
        }
        return services_->query(arguments.find("service_id")->asString(), deadlineMs);
    }
    ToolResult r;
    r.error = "tool has no executor: " + tool;
    return r;
}

ToolResult ToolExecutor::systemSnapshot(int64_t sampleMs, int64_t deadlineMs) {
    ToolResult r;
    if (ipc::monotonicMs() + sampleMs > deadlineMs) {
        r.status = "timeout";
        r.error = "sample window exceeds the tool deadline";
        return r;
    }
    resource::ProcfsReader reader(procRoot_);
    const resource::Sample before = reader.read(resource::systemClock());
    if (!ipc::sleepUntil(ipc::monotonicMs() + sampleMs, cancel_)) return cancelledResult();
    const resource::Sample after = reader.read(resource::systemClock());
    const auto snap = resource::computeSnapshot(before, after, {5});
    JsonParseResult parsed = parseJson(resource::toJson(snap));
    if (!parsed.ok) {
        r.error = "snapshot serialisation failed";
        return r;
    }
    r.status = "ok";
    r.data = std::move(parsed.value);
    return r;
}

ToolResult ToolExecutor::processStats(const std::string& sortBy, int64_t limit, int64_t deadlineMs) {
    ToolResult r;
    constexpr int64_t kSampleMs = 1000;
    if (ipc::monotonicMs() + kSampleMs > deadlineMs) {
        r.status = "timeout";
        r.error = "sample window exceeds the tool deadline";
        return r;
    }
    resource::ProcfsReader reader(procRoot_);
    const resource::Sample before = reader.read(resource::systemClock());
    if (!ipc::sleepUntil(ipc::monotonicMs() + kSampleMs, cancel_)) return cancelledResult();
    const resource::Sample after = reader.read(resource::systemClock());
    auto snap = resource::computeSnapshot(before, after, {1u << 20});
    if (!snap.processes.ok()) {
        r.status = resource::statusName(snap.processes.status);
        r.error = "process statistics unavailable";
        return r;
    }
    auto top = snap.processes.value.top;
    if (sortBy == "rss") {
        std::stable_sort(top.begin(), top.end(), [](const resource::ProcessUsage& a, const resource::ProcessUsage& b) {
            if (a.rss_kb != b.rss_kb) return a.rss_kb > b.rss_kb;
            return a.pid < b.pid;
        });
    }
    if (top.size() > static_cast<size_t>(limit)) top.resize(static_cast<size_t>(limit));

    r.data = Json::object();
    r.data.set("sort_by", Json::string(sortBy));
    r.data.set("interval_ms", Json::integer(snap.interval_ms));
    if (snap.cpu.ok()) r.data.set("cpu_online", Json::integer(snap.cpu.value.online));
    r.data.set("process_count", Json::integer(snap.processes.value.count));
    r.data.set("new_during_interval", Json::integer(snap.processes.value.new_count));
    Json list = Json::array();
    for (const auto& p : top) {
        Json e = Json::object();
        e.set("pid", Json::integer(p.pid));
        e.set("starttime_ticks", Json::integer(static_cast<int64_t>(p.starttime_ticks)));
        e.set("comm", Json::string(p.comm));
        e.set("state", Json::string(std::string(1, p.state)));
        e.set("cpu_pct_core", Json::number(p.cpu_pct_core, 2));
        e.set("cpu_pct_system", Json::number(p.cpu_pct_system, 2));
        e.set("rss_kb", Json::integer(static_cast<int64_t>(p.rss_kb)));
        e.set("threads", Json::integer(p.threads));
        list.push(std::move(e));
    }
    r.data.set("processes", std::move(list));
    r.status = "ok";
    return r;
}

}  // namespace edgeagent::tools
