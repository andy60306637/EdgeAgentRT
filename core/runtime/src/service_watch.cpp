#include "edgeagent/runtime/service_watch.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace edgeagent::runtime {

namespace {

std::string get(const UnitProps& p, const char* key) {
    auto it = p.find(key);
    return it == p.end() ? std::string() : it->second;
}

bool isNumber(const std::string& s) {
    return !s.empty() && s.size() < 12 && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c); });
}

int64_t number(const UnitProps& p, const char* key) {
    const std::string v = get(p, key);
    return isNumber(v) ? std::stoll(v) : 0;
}

}  // namespace

std::vector<UnitProps> parseSystemctlShow(const std::string& out) {
    std::vector<UnitProps> units;
    UnitProps cur;
    auto flush = [&] {
        if (cur.count("Id")) units.push_back(cur);
        cur.clear();
    };
    std::istringstream in(out);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) {
            flush();
            continue;
        }
        const std::size_t eq = line.find('=');
        if (eq != std::string::npos) cur[line.substr(0, eq)] = line.substr(eq + 1);
    }
    flush();
    return units;
}

std::vector<std::string> systemctlShowArgv(const std::string& systemctl, const std::vector<std::string>& units) {
    std::vector<std::string> argv = {systemctl, "show", "--no-pager"};
    for (const char* p : {"Id", "LoadState", "ActiveState", "SubState", "Result", "ExecMainStatus", "ExecMainCode",
                          "NRestarts"}) {
        argv.push_back("-p");
        argv.push_back(p);
    }
    argv.insert(argv.end(), units.begin(), units.end());
    return argv;
}

std::optional<Json> ServiceTracker::observe(const UnitProps& props) {
    const std::string id = get(props, "Id");
    if (id.empty()) return std::nullopt;
    const std::string active = get(props, "ActiveState");
    const int64_t restarts = number(props, "NRestarts");
    if (get(props, "LoadState") == "not-found") {
        prev_[id] = Prev{"absent", 0};
        return std::nullopt;
    }
    auto it = prev_.find(id);
    const bool seen = it != prev_.end();
    const Prev before = seen ? it->second : Prev{};
    prev_[id] = Prev{active, restarts};

    const char* trigger = nullptr;
    if (active == "failed" && (!seen || before.active != "failed")) {
        trigger = seen ? "entered_failed" : "failed_at_start";
    } else if (seen && before.active != "absent" && restarts > before.restarts) {
        trigger = "restarted";
    }
    if (!trigger) return std::nullopt;

    Json data = Json::object();
    data.set("trigger", Json::string(trigger))
        .set("active_state", Json::string(active))
        .set("sub_state", Json::string(get(props, "SubState")))
        .set("result", Json::string(get(props, "Result")))
        .set("restarts", Json::integer(restarts));
    const std::string status = get(props, "ExecMainStatus");
    if (isNumber(status)) data.set("exec_main_status", Json::integer(std::stoll(status)));
    const std::string code = get(props, "ExecMainCode");
    if (!code.empty()) data.set("exec_main_code", Json::string(code));
    Json e = Json::object();
    e.set("type", Json::string("service_failed"))
        .set("source", Json::string("service_monitor"))
        .set("severity", Json::string(active == "failed" ? "critical" : "error"))
        .set("resource_id", Json::string(id))
        .set("data", std::move(data));
    return e;
}

}  // namespace edgeagent::runtime
