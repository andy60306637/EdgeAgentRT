#include "edgeagent/tools/registry.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <sstream>

#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/resource/snapshot.hpp"
#include "edgeagent/resource/usual_rss.hpp"

namespace edgeagent::tools {

namespace {

using Kind = ArgSpec::Kind;

std::vector<ToolSpec> makeSpecs() {
    std::vector<ToolSpec> v;
    v.push_back({"get_system_snapshot", {{"sample_ms", Kind::kInt, 100, 5000, {}, 0}}, false});
    v.push_back({"get_process_stats",
                 {{"sort_by", Kind::kEnum, 0, 0, {"cpu", "rss"}, 0}, {"limit", Kind::kInt, 1, 10, {}, 0}},
                 false});
    // M3 (schema v2): demo-backend joins the allow-list; dependencies and logs of the same units.
    const std::vector<std::string> units = {"edgeagent-demo-worker.service", "edgeagent-demo-backend.service",
                                            "systemd-networkd.service", "nvfancontrol.service"};
    v.push_back({"get_service_status", {{"service_id", Kind::kEnum, 0, 0, units, 0}}, false});
    v.push_back({"get_service_dependencies", {{"service_id", Kind::kEnum, 0, 0, units, 0}}, false});
    v.push_back({"get_service_logs",
                 {{"service_id", Kind::kEnum, 0, 0, units, 0}, {"lines", Kind::kInt, 1, 30, {}, 0}},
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

namespace {

// Maps a finished command to a failed ToolResult, or returns false when it succeeded.
bool commandFailed(const CommandResult& c, const char* what, ToolResult& r) {
    if (!c.error.empty()) {
        r.error = c.error;
        return true;
    }
    if (c.cancelled) {
        r = cancelledResult();
        return true;
    }
    if (c.timed_out) {
        r.status = "timeout";
        r.error = std::string(what) + " did not answer before the deadline";
        return true;
    }
    if (!c.exited || c.exit_code != 0) {
        r.status = c.exited && c.exit_code == 127 ? "unsupported" : "error";
        r.error = std::string(what) + " failed";
        return true;
    }
    return false;
}

bool isUnitName(const std::string& s) {
    if (s.empty() || s.size() > 128) return false;
    return std::all_of(s.begin(), s.end(), [](unsigned char c) {
        return std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '@' || c == ':' || c == '\\';
    });
}

bool endsWith(const std::string& s, const char* suffix) {
    const std::size_t n = std::strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

Json unitStateJson(const UnitProps& p) {
    Json j = Json::object();
    static const std::pair<const char*, const char*> names[] = {
        {"LoadState", "load_state"}, {"ActiveState", "active_state"}, {"SubState", "sub_state"},
        {"Result", "result"},        {"ExecMainStatus", "exec_main_status"}, {"NRestarts", "restarts"}};
    for (const auto& n : names) {
        auto it = p.find(n.first);
        if (it == p.end()) continue;
        const std::string& value = it->second;
        const bool numeric = !value.empty() && value.size() < 12 && std::all_of(value.begin(), value.end(), ::isdigit);
        if (numeric && (std::strcmp(n.first, "ExecMainStatus") == 0 || std::strcmp(n.first, "NRestarts") == 0)) {
            j.set(n.second, Json::integer(std::stoll(value)));
        } else {
            j.set(n.second, Json::string(value));
        }
    }
    return j;
}

// One journal line as evidence: control characters become spaces, at most kMaxLogLine
// bytes (cut on a UTF-8 boundary). The content stays untrusted text.
constexpr std::size_t kMaxLogLine = 200;
std::string cleanLogLine(const std::string& in) {
    std::string out;
    for (char ch : in) {
        const auto c = static_cast<unsigned char>(ch);
        out.push_back(c < 0x20 || c == 0x7f ? ' ' : ch);
    }
    if (out.size() > kMaxLogLine) {
        std::size_t cut = kMaxLogLine;
        while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) --cut;
        out.resize(cut);
        out += "...";
    }
    return out;
}

bool wordChar(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.'; }

bool mentionsWord(const std::string& text, const std::string& word) {
    for (std::size_t pos = text.find(word); pos != std::string::npos; pos = text.find(word, pos + 1)) {
        const std::size_t end = pos + word.size();
        const bool left = pos == 0 || !wordChar(text[pos - 1]);
        // A trailing '.' ends a sentence; it does not extend the name.
        const bool right = end >= text.size() || !wordChar(text[end]) ||
                           (text[end] == '.' && (end + 1 >= text.size() || !wordChar(text[end + 1])));
        if (left && right) return true;
    }
    return false;
}

// Allow-listed units (other than `self`) that the log lines name: full name, "edgeagent-..."
// stem or short stem. A parsed lead for the reader, not a statement about those units.
Json mentionedUnits(const Json& lines, const std::string& self) {
    Json out = Json::array();
    for (const std::string& u : allowListedServices()) {
        if (u == self) continue;
        const std::string stem = endsWith(u, ".service") ? u.substr(0, u.size() - 8) : u;
        const std::string shortStem = stem.rfind("edgeagent-", 0) == 0 ? stem.substr(10) : stem;
        bool found = false;
        for (const Json& l : lines.items()) {
            const std::string& t = l.asString();
            found = found || mentionsWord(t, u) || mentionsWord(t, stem) || mentionsWord(t, shortStem);
        }
        if (found) out.push(Json::string(u));
    }
    return out;
}

}  // namespace

std::vector<UnitProps> parseSystemctlShow(const std::string& out) {
    std::vector<UnitProps> units;
    UnitProps cur;
    std::istringstream in(out);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) {
            if (!cur.empty()) units.push_back(std::move(cur));
            cur.clear();
            continue;
        }
        const std::size_t eq = line.find('=');
        if (eq != std::string::npos) cur[line.substr(0, eq)] = line.substr(eq + 1);
    }
    if (!cur.empty()) units.push_back(std::move(cur));
    return units;
}

// The limits systemd applies to a unit and the drop-ins that change it (C2 dev rehearsal: a
// memory limit set by a drop-in was not visible). "infinity" and empty values mean no limit and
// are left out; a number stays a number.
static void addUnitLimits(const UnitProps& p, Json& j) {
    static const std::pair<const char*, const char*> limits[] = {
        {"MemoryMax", "memory_max"}, {"MemoryHigh", "memory_high"}, {"CPUQuotaPerSecUSec", "cpu_quota_per_sec"},
        {"TasksMax", "tasks_max"}};
    Json lim = Json::object();
    for (const auto& n : limits) {
        auto it = p.find(n.first);
        if (it == p.end() || it->second.empty() || it->second == "infinity") continue;
        const std::string& v = it->second;
        const bool numeric = v.size() < 19 && std::all_of(v.begin(), v.end(), ::isdigit);
        lim.set(n.second, numeric ? Json::integer(std::stoll(v)) : Json::string(v));
    }
    j.set("limits", std::move(lim));
    Json drop = Json::array();
    if (auto it = p.find("DropInPaths"); it != p.end()) {
        std::istringstream in(it->second);
        std::string path;
        while (in >> path && drop.items().size() < 8) drop.push(Json::string(path));
    }
    j.set("drop_ins", std::move(drop));
}

ToolResult SystemctlQuery::query(const std::string& unit, int64_t deadlineMs) {
    ToolResult r;
    std::vector<std::string> argv = {systemctl_, "show", unit, "--no-pager"};
    for (const char* p : {"LoadState", "ActiveState", "SubState", "Result", "ExecMainStatus", "NRestarts", "MemoryMax",
                          "MemoryHigh", "CPUQuotaPerSecUSec", "TasksMax", "DropInPaths"}) {
        argv.push_back("-p");
        argv.push_back(p);
    }
    const CommandResult c = runCapture(argv, deadlineMs, cancel_, 8192);
    if (commandFailed(c, "systemctl", r)) return r;
    const auto blocks = parseSystemctlShow(c.out);
    const UnitProps props = blocks.empty() ? UnitProps{} : blocks.front();
    r.data = Json::object();
    r.data.set("service_id", Json::string(unit));
    const Json state = unitStateJson(props);  // keep alive: members() refers into it
    for (const auto& m : state.members()) r.data.set(m.first, m.second);
    addUnitLimits(props, r.data);
    r.status = "ok";
    return r;
}

ToolResult SystemctlQuery::dependencies(const std::string& unit, int64_t deadlineMs) {
    ToolResult r;
    // "After" (ordering only) last: a unit the application is only ordered after may still be one it
    // needs at run time (a camera daemon, C2 dev rehearsal). The deterministic M3 rule does not treat
    // an ordering-only unit as a failed dependency (task_runner.cpp dependencyDown).
    static const char* kRelations[] = {"Requires", "Requisite", "BindsTo", "Wants", "PartOf", "After"};
    std::vector<std::string> argv = {systemctl_, "show", unit, "--no-pager"};
    for (const char* rel : kRelations) {
        argv.push_back("-p");
        argv.push_back(rel);
    }
    CommandResult c = runCapture(argv, deadlineMs, cancel_, 16384);
    if (commandFailed(c, "systemctl", r)) return r;
    const auto blocks = parseSystemctlShow(c.out);
    // Declared service dependencies, in relation order, without duplicates. Targets, slices
    // and sockets are left out: every unit has some (sysinit.target, system.slice).
    std::vector<std::pair<std::string, std::string>> deps;  // unit, relation
    bool truncated = false;
    if (!blocks.empty()) {
        for (const char* rel : kRelations) {
            auto it = blocks.front().find(rel);
            if (it == blocks.front().end()) continue;
            std::size_t pos = 0;
            const std::string& list = it->second;
            while (pos < list.size()) {
                std::size_t end = list.find(' ', pos);
                if (end == std::string::npos) end = list.size();
                const std::string dep = list.substr(pos, end - pos);
                pos = end + 1;
                if (dep.empty() || dep == unit || !endsWith(dep, ".service") || !isUnitName(dep)) continue;
                if (std::any_of(deps.begin(), deps.end(), [&](const auto& d) { return d.first == dep; })) continue;
                if (deps.size() >= kMaxDependencies) {
                    truncated = true;
                    continue;
                }
                std::string relation = rel;
                std::transform(relation.begin(), relation.end(), relation.begin(), ::tolower);
                deps.emplace_back(dep, relation);
            }
        }
    }
    Json list = Json::array();
    if (!deps.empty()) {
        std::vector<std::string> show = {systemctl_, "show", "--no-pager"};
        for (const char* p : {"Id", "LoadState", "ActiveState", "SubState", "Result", "ExecMainStatus", "NRestarts"}) {
            show.push_back("-p");
            show.push_back(p);
        }
        for (const auto& d : deps) show.push_back(d.first);
        c = runCapture(show, deadlineMs, cancel_, 32768);
        if (commandFailed(c, "systemctl", r)) return r;
        const auto states = parseSystemctlShow(c.out);
        for (const auto& d : deps) {
            Json e = Json::object();
            e.set("unit", Json::string(d.first));
            e.set("relation", Json::string(d.second));
            for (const auto& st : states) {
                auto id = st.find("Id");
                if (id == st.end() || id->second != d.first) continue;
                const Json state = unitStateJson(st);  // keep alive: members() refers into it
                for (const auto& m : state.members()) e.set(m.first, m.second);
            }
            list.push(std::move(e));
        }
    }
    r.data = Json::object();
    r.data.set("service_id", Json::string(unit));
    r.data.set("dependencies", std::move(list));
    if (truncated) r.data.set("truncated", Json::boolean(true));
    r.status = "ok";
    return r;
}

ToolResult SystemctlQuery::logs(const std::string& unit, int lines, int64_t deadlineMs) {
    ToolResult r;
    // Only the current or last run: its InvocationID selects the service's own output
    // (_SYSTEMD_INVOCATION_ID) and systemd's messages about it (INVOCATION_ID). Older runs
    // of the same unit name are not this failure's evidence.
    CommandResult c = runCapture({systemctl_, "show", unit, "--no-pager", "-p", "InvocationID", "--value"},
                                 deadlineMs, cancel_, 256);
    if (commandFailed(c, "systemctl", r)) return r;
    std::string inv = c.out;
    while (!inv.empty() && (inv.back() == '\n' || inv.back() == ' ')) inv.pop_back();
    r.data = Json::object();
    r.data.set("service_id", Json::string(unit));
    r.data.set("untrusted", Json::boolean(true));
    Json out = Json::array();
    const bool validId = inv.size() == 32 && std::all_of(inv.begin(), inv.end(), ::isxdigit);
    if (validId) {
        r.data.set("invocation_id", Json::string(inv));
        c = runCapture({journalctl_, "--no-pager", "-q", "-o", "cat", "-n", std::to_string(lines),
                        "_SYSTEMD_INVOCATION_ID=" + inv, "+", "INVOCATION_ID=" + inv},
                       deadlineMs, cancel_, 32768);
        if (commandFailed(c, "journalctl", r)) return r;
        std::size_t start = 0;
        while (start < c.out.size() && out.items().size() < static_cast<std::size_t>(lines)) {
            std::size_t end = c.out.find('\n', start);
            if (end == std::string::npos) end = c.out.size();
            out.push(Json::string(cleanLogLine(c.out.substr(start, end - start))));
            start = end + 1;
        }
    } else {
        r.data.set("note", Json::string("the unit has no recorded run"));
    }
    r.data.set("mentioned_units", mentionedUnits(out, unit));
    r.data.set("lines", std::move(out));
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
    if (tool == "get_service_dependencies" || tool == "get_service_logs") {
        if (!services_) {
            ToolResult r;
            r.status = "unsupported";
            r.error = "no service query backend";
            return r;
        }
        const std::string& unit = arguments.find("service_id")->asString();
        return tool == "get_service_logs"
                   ? services_->logs(unit, static_cast<int>(arguments.find("lines")->asInt()), deadlineMs)
                   : services_->dependencies(unit, deadlineMs);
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
    resource::UsualRss usual;
    if (!usualRssPath_.empty()) {
        usual = resource::loadUsualRss(usualRssPath_);
        if (usual.ok) {
            r.data.set("usual_rss", Json::object()
                                        .set("learned_at", Json::string(usual.learnedAt))
                                        .set("names", Json::integer(static_cast<int64_t>(usual.kb.size()))));
        } else if (usual.error != "absent") {
            r.data.set("usual_rss_error", Json::string(usual.error));
        }
    }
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
        if (usual.ok) {
            const auto it = usual.kb.find(p.comm);
            e.set("usual_rss_kb", it == usual.kb.end() ? Json() : Json::integer(it->second));
        }
        e.set("threads", Json::integer(p.threads));
        list.push(std::move(e));
    }
    r.data.set("processes", std::move(list));
    r.status = "ok";
    return r;
}

}  // namespace edgeagent::tools
