#include "edgeagent/investigate/applog.hpp"

#include <pwd.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/tools/registry.hpp"

namespace edgeagent::investigate {

namespace {

Json str(std::string s) { return Json::string(std::move(s)); }

bool processExists(const std::string& procRoot, int pid) {
    struct stat st {};
    return pid > 0 && stat((procRoot + "/" + std::to_string(pid)).c_str(), &st) == 0;
}

}  // namespace

size_t AppLog::ingest(const std::string& jsonLines) {
    std::vector<logbase::Entry> fresh;
    std::string cursor;
    std::istringstream in(jsonLines);
    std::string line;
    while (std::getline(in, line)) {
        logbase::Entry e;
        if (logbase::entryFromJournalLine(line, e, &cursor)) fresh.push_back(std::move(e));
    }
    std::lock_guard<std::mutex> lk(mu_);
    if (!cursor.empty()) cursor_ = cursor;
    const size_t n = fresh.size();
    for (auto& e : fresh) addLocked(std::move(e));
    trimLocked();
    return n;
}

namespace {

bool opensRun(const std::string& m) { return m.rfind("Starting ", 0) == 0 || m.rfind("Started ", 0) == 0; }

// Into a run kept in time order: after the entries of the same or an earlier time, which is where
// runsFromEntries' stable sort puts it.
void insertSorted(std::vector<logbase::Entry>& v, logbase::Entry e) {
    if (v.empty() || v.back().tMs <= e.tMs) {
        v.push_back(std::move(e));
        return;
    }
    const auto at = std::upper_bound(v.begin(), v.end(), e.tMs,
                                     [](int64_t t, const logbase::Entry& x) { return t < x.tMs; });
    v.insert(at, std::move(e));
}

// runsFromEntries' handling of service-manager lines that no application line has followed yet.
void placeTrailing(std::vector<logbase::Run>& runs, const std::vector<logbase::Entry>& held) {
    for (const auto& h : held) {
        const bool starting = h.message.rfind("Starting ", 0) == 0;
        if (runs.empty() || (starting && runs.back().pid != 0)) runs.push_back(logbase::Run{0, h.tMs, {}});
        insertSorted(runs.back().entries, h);
    }
}

}  // namespace

// One step of logbase::runsFromEntries: service-manager lines (PID 1) wait for the next application
// line; "Starting"/"Started" go with a new run, the rest with the run that ended.
void AppLog::addLocked(logbase::Entry e) {
    ++count_;
    if (e.supervisor) {
        held_.push_back(std::move(e));
        return;
    }
    if (!runs_.empty() && runs_.back().pid == e.pid) {
        for (auto& h : held_) insertSorted(runs_.back().entries, std::move(h));
    } else {
        std::vector<logbase::Entry> next;
        int64_t start = e.tMs;  // runsFromEntries: the first line that opened the run, in journal order
        for (auto& h : held_) {
            if (opensRun(h.message) || runs_.empty()) {
                if (next.empty()) start = h.tMs;
                insertSorted(next, std::move(h));
            } else {
                insertSorted(runs_.back().entries, std::move(h));
            }
        }
        runs_.push_back(logbase::Run{e.pid, start, std::move(next)});
    }
    held_.clear();
    insertSorted(runs_.back().entries, std::move(e));
}

void AppLog::trimLocked() {
    if (count_ <= kMaxRuns * kMaxRunEntries / 2) return;
    if (runs_.size() > kMaxRuns) runs_.erase(runs_.begin(), runs_.end() - static_cast<long>(kMaxRuns));
    count_ = held_.size();
    for (auto& r : runs_) {
        auto& e = r.entries;
        if (e.size() > kMaxRunEntries) {
            e.erase(e.begin() + static_cast<long>(kRunHead), e.end() - static_cast<long>(kMaxRunEntries - kRunHead));
            e.shrink_to_fit();
        }
        count_ += e.size();
    }
}

void AppLog::visitRuns(const std::function<void(const std::vector<logbase::Run>&)>& f) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (held_.empty()) {
        f(runs_);
        return;
    }
    std::vector<logbase::Run> runs = runs_;
    placeTrailing(runs, held_);
    f(runs);
}

std::vector<logbase::Run> AppLog::runs() const {
    std::vector<logbase::Run> out;
    visitRuns([&](const std::vector<logbase::Run>& r) { out = r; });
    return out;
}

size_t AppLog::entryCount() const {
    std::lock_guard<std::mutex> lk(mu_);
    return count_;
}

bool AppLog::poll(int64_t deadlineMs, std::string& error) {
    std::string cursor;
    {
        std::lock_guard<std::mutex> lk(mu_);
        cursor = cursor_;
    }
    std::vector<std::string> argv = {journalctl_, "-u", unit_, "-b", "-o", "json", "--no-pager", "-q",
                                     "--output-fields=MESSAGE,_PID,__MONOTONIC_TIMESTAMP",
                                     "-n", "+" + std::to_string(kPollEntries)};  // the oldest N (systemd >= 254)
    if (!cursor.empty()) argv.push_back("--after-cursor=" + cursor);
    const auto r = tools::runCapture(argv, deadlineMs, cancel_, kPollEntries * 4096);
    if (!r.error.empty() || r.timed_out || r.cancelled || !r.exited || r.exit_code != 0) {
        error = !r.error.empty() ? r.error : r.timed_out ? "journalctl timed out" : r.cancelled ? "cancelled"
                                                                                       : "journalctl failed";
        return false;
    }
    const size_t n = ingest(r.out);
    std::lock_guard<std::mutex> lk(mu_);
    polled_ = true;
    caughtUp_ = n < kPollEntries;
    return true;
}

bool AppLog::pollAll(int64_t deadlineMs, std::string& error) {
    do {
        if (!poll(deadlineMs, error)) return false;
    } while (!caughtUp() && ipc::monotonicMs() < deadlineMs);
    if (!caughtUp()) error = "journal not read to its end before the deadline";
    return caughtUp();
}

bool AppLog::caughtUp() const {
    std::lock_guard<std::mutex> lk(mu_);
    return caughtUp_;
}

bool AppLog::polled() const {
    std::lock_guard<std::mutex> lk(mu_);
    return polled_;
}

namespace {
// path= of an ExecStart value as systemctl prints it.
std::string execPath(const std::string& execStart) {
    const auto p = execStart.find("path=");
    if (p == std::string::npos) return {};
    const auto e = execStart.find_first_of(" ;}", p + 5);
    return execStart.substr(p + 5, e == std::string::npos ? std::string::npos : e - p - 5);
}
}  // namespace

std::string unitExecutable(const std::string& systemctl, const std::string& unit, int64_t deadlineMs,
                           const ipc::CancelToken* cancel) {
    const auto r = tools::runCapture({systemctl, "show", unit, "--no-pager", "-p", "ExecStart", "--value"}, deadlineMs,
                                     cancel, 8192);
    if (!r.exited || r.exit_code != 0) return {};
    return execPath(r.out);
}

UnitProgram unitProgram(const std::string& systemctl, const std::string& unit, int64_t deadlineMs,
                        const ipc::CancelToken* cancel) {
    UnitProgram u;
    const auto r = tools::runCapture({systemctl, "show", unit, "--no-pager", "-p", "ExecStart", "-p", "ExecMainStartTimestampMonotonic"},
                                     deadlineMs, cancel, 8192);
    if (!r.exited || r.exit_code != 0) return u;
    const auto props = tools::parseSystemctlShow(r.out);
    if (props.empty()) return u;
    if (const auto e = props.front().find("ExecStart"); e != props.front().end()) u.exe = execPath(e->second);
    if (const auto s = props.front().find("ExecMainStartTimestampMonotonic"); s != props.front().end())
        u.startMs = std::strtoll(s->second.c_str(), nullptr, 10) / 1000;
    return u;
}

long unitUid(const std::string& systemctl, const std::string& unit, int64_t deadlineMs, const ipc::CancelToken* cancel) {
    const auto r = tools::runCapture({systemctl, "show", unit, "--no-pager", "-p", "User", "-p", "DynamicUser"}, deadlineMs,
                                     cancel, 4096);
    if (!r.exited || r.exit_code != 0) return -1;
    const auto props = tools::parseSystemctlShow(r.out);
    if (props.empty()) return -1;
    const auto dyn = props.front().find("DynamicUser");
    if (dyn != props.front().end() && dyn->second == "yes") return -1;
    const auto user = props.front().find("User");
    if (user == props.front().end()) return -1;
    if (user->second.empty()) return 0;  // no User=: root
    const std::string& name = user->second;
    if (std::all_of(name.begin(), name.end(), ::isdigit)) return std::strtol(name.c_str(), nullptr, 10);
    struct passwd pw {};
    struct passwd* res = nullptr;
    std::vector<char> buf(4096);
    if (getpwnam_r(name.c_str(), &pw, buf.data(), buf.size(), &res) != 0 || !res) return -1;
    return static_cast<long>(pw.pw_uid);
}

BaselineFile loadBaselineFile(const std::string& path) {
    BaselineFile b;
    std::ifstream f(path);
    if (!f) {
        b.error = "no baseline at " + path;
        return b;
    }
    std::stringstream ss;
    ss << f.rdbuf();
    auto p = parseJson(ss.str(), JsonLimits{32, 1 << 20});
    if (!p.ok) {
        b.error = "baseline " + path + ": " + p.error;
        return b;
    }
    const std::string* fmt = p.value.findString("format");
    const std::string* unit = p.value.findString("unit");
    const Json* bin = p.value.find("binary");
    if (!fmt || *fmt != "edgeagent-logbase/1" || !unit || !bin || !bin->findString("path") || !bin->findString("sha256")) {
        b.error = "baseline " + path + ": not an agentd baseline (learn it with edgeagent-ctl baseline learn)";
        return b;
    }
    b.unit = *unit;
    b.binaryPath = *bin->findString("path");
    b.binarySha256 = *bin->findString("sha256");
    b.baseline = std::move(p.value);
    b.ok = true;
    return b;
}

Json appLogDeviation(const std::vector<logbase::Run>& runs, const Json& baseline, int pid, int64_t nowMs,
                     const std::string& procRoot, const std::vector<std::string>& highOnly) {
    Json d = Json::object();
    if (runs.empty()) {
        d.set("error", str("no run of the application in this boot's journal"));
        return d;
    }
    size_t idx = runs.size() - 1;
    if (pid > 0) {
        bool found = false;
        for (size_t i = runs.size(); i-- > 0;)
            if (runs[i].pid == pid) {
                idx = i;
                found = true;
                break;
            }
        if (!found) d.set("note", str("run of pid " + std::to_string(pid) + " not found; the newest run is shown"));
    }
    const logbase::Run& run = runs[idx];
    const bool finished = idx + 1 < runs.size() || !processExists(procRoot, run.pid);
    logbase::CheckOptions o;
    o.nowMs = finished ? 0 : nowMs;
    o.highOnly.insert(highOnly.begin(), highOnly.end());
    Json check = logbase::check(baseline, run, o);
    d.set("run_pid", Json::integer(run.pid));
    d.set("run_start_boot_ms", Json::integer(run.startMs));
    d.set("run_finished", Json::boolean(finished));
    d.set("runs_in_boot", Json::integer(static_cast<int64_t>(runs.size())));
    // Raw lines from 2 s before the first deviation, at most 20 (untrusted).
    Json lines = Json::array();
    if (const Json* fd = check.find("first_deviation_ms"); fd && fd->isInt()) {
        const int64_t from = run.startMs + fd->asInt() - 2000;
        for (const auto& e : run.entries) {
            if (e.tMs < from) continue;
            if (lines.items().size() >= 20) break;
            lines.push(Json::object()
                           .set("t_boot_ms", Json::integer(e.tMs))
                           .set("text", str((e.supervisor ? "[systemd] " : "") + e.message.substr(0, 200))));
        }
    }
    d.set("lines", std::move(lines));
    d.set("untrusted", Json::boolean(true));
    d.set("check", std::move(check));
    return d;
}

Json AppAnomalyDetector::state() const {
    Json runs = Json::array();
    for (const auto& [key, ids] : reported_) {
        Json a = Json::array();
        for (const auto& id : ids) a.push(str(id));
        runs.push(Json::object().set("pid", Json::integer(key.first)).set("start_ms", Json::integer(key.second)).set("ids", std::move(a)));
    }
    return Json::object().set("runs", std::move(runs));
}

void AppAnomalyDetector::load(const Json& state) {
    reported_.clear();
    const Json* runs = state.find("runs");
    for (const Json& r : runs && runs->isArray() ? runs->items() : std::vector<Json>{}) {
        const Json* pid = r.find("pid");
        const Json* start = r.find("start_ms");
        const Json* ids = r.find("ids");
        if (!pid || !pid->isInt() || !start || !start->isInt() || !ids || !ids->isArray()) continue;
        auto& seen = reported_[{static_cast<int>(pid->asInt()), start->asInt()}];
        for (const Json& id : ids->items())
            if (id.isString()) seen.insert(id.asString());
        if (reported_.size() > 16) reported_.erase(reported_.begin());
    }
}

Json AppAnomalyDetector::feed(const std::string& unit, const logbase::Run& run, bool finished, const Json& check) {
    const Json* devs = check.find("deviations");
    if (!devs || !devs->isArray() || devs->items().empty()) return Json();
    auto& seen = reported_[{run.pid, run.startMs}];
    // Keep the memory bounded: forget runs other than the newest few.
    if (reported_.size() > 16) reported_.erase(reported_.begin());
    Json compact = Json::array();
    size_t fresh = 0;
    for (const Json& d : devs->items()) {
        const std::string* k = d.findString("kind");
        const std::string* t = d.findString("template");
        const std::string* key = d.findString("key");
        const std::string id = (k ? *k : "") + "|" + (t ? *t : d.findString("to") ? *d.findString("to") : "") + "|" +
                               (key ? *key : "");
        if (seen.insert(id).second) ++fresh;
        if (compact.items().size() < 5) {
            Json c = Json::object();
            c.set("kind", k ? str(*k) : Json());
            if (t) c.set("template", str(t->substr(0, 160)));
            if (key) c.set("key", str(*key));
            compact.push(std::move(c));
        }
    }
    if (!fresh) return Json();
    Json data = Json::object();
    data.set("run_pid", Json::integer(run.pid));
    data.set("run_start_boot_ms", Json::integer(run.startMs));
    data.set("run_finished", Json::boolean(finished));
    if (const Json* sp = check.find("spine")) {
        Json s = Json::object();
        for (const char* f : {"steps", "reached", "last_reached"})
            if (const Json* v = sp->find(f)) s.set(f, *v);
        data.set("spine", std::move(s));
    }
    data.set("deviations", Json::integer(static_cast<int64_t>(devs->items().size())));
    data.set("new_deviations", Json::integer(static_cast<int64_t>(fresh)));
    data.set("first", std::move(compact));
    Json ev = Json::object();
    ev.set("type", str("app_anomaly"));
    ev.set("source", str("app_monitor"));
    ev.set("severity", str("warning"));
    ev.set("resource_id", str(unit));
    ev.set("data", std::move(data));
    return ev;
}

Json ProgramWatch::feed(const std::string& unit, const BaselineFile& baseline, const std::string& exe,
                        const std::string& sha256) {
    if (sha256.empty()) return Json();  // not readable now: says nothing about the program
    if (sha256 == baseline.binarySha256) {
        seen_.clear();
        reported_.clear();
        return Json();
    }
    const std::string key = baseline.binarySha256 + "|" + exe + "|" + sha256;
    const bool confirmed = key == seen_;
    seen_ = key;
    if (!confirmed || key == reported_) return Json();
    reported_ = key;
    Json p = Json::object();
    p.set("learned_from", str(baseline.binaryPath)).set("now", str(exe));
    p.set("what", str(exe == baseline.binaryPath ? "content" : "path"));
    Json ev = Json::object();
    ev.set("type", str("app_anomaly")).set("source", str("app_monitor")).set("severity", str("warning"));
    ev.set("resource_id", str(unit)).set("data", Json::object().set("program_changed", std::move(p)));
    return ev;
}

}  // namespace edgeagent::investigate
