// edgeagent-ctl: the operator's side of agentd's approvals (ADR-22) and of the log baselines (C1).
//
//   edgeagent-ctl baseline learn --unit UNIT [--since TIME [--until TIME]] [--runs N] [--out FILE] [--skip-unclean] [--force]
//   edgeagent-ctl baseline show  --unit UNIT [--out FILE]
//     learn: from this boot's journal, or with --since from every boot since TIME (journalctl
//     --since syntax; needs the persistent journal; --until closes the window, and runs that begin
//     after it are not used), the newest N finished runs of UNIT (default all, at least 3) that
//     ended cleanly become the baseline; a run that did not (crash, watchdog, power loss: no clean
//     stop logged) refuses the learning, or with --skip-unclean is left out. Runs right after boot
//     differ from restarts (clock not yet synchronised, other services starting), so learn from
//     both. Boots are told apart by _BOOT_ID, not by `-b -K`: on this board every boot's first
//     entries carry the same early clock (before the RTC module loads), which makes relative boot
//     offsets pick the wrong boots. The baseline is tied to the unit's binary (SHA-256). Each learning run must then check as normal against it (else
//     refused, unless --force). Written atomically to
//     --out, or the unit's `baseline` in --apps-dir (/etc/edgeagentrt/apps.d), or the default path.
//     agentd's application monitor picks it up on its next poll.
//     Options for tests: --journalctl PATH, --systemctl PATH, --proc-root DIR.
//     For an application in apps.d, learn also takes the configuration snapshot (learn-config).
//   edgeagent-ctl baseline learn-config --unit UNIT [--force]
//   edgeagent-ctl baseline show-config --unit UNIT
//     learn-config (P1, docs/design/unit-config.md): the configuration as it is now becomes the
//     normal state get_unit_config compares with: the files apps.d names, the unit files, and the
//     metadata of private files. Run it after an intended change, once the service works with it. It
//     refuses a configuration the service has not started with. Secrets are masked; the files are
//     read as agentd's user, not as root, so the snapshot holds nothing agentd could not read.
//   edgeagent-ctl baseline learn-memory [--seconds N] [--out FILE]
//   edgeagent-ctl baseline show-memory [--out FILE]
//     learn-memory (§12.1 H, 2026-12-21): run it while the system is known to be normal. It samples
//     every process each second for N seconds (default 60) and keeps the highest RSS of one process
//     of each name: the usual sizes (resource/usual_rss.hpp; default
//     /var/lib/edgeagent/baselines/usual-rss.json). agentd then judges memory suspects by how much
//     a process holds above its usual size; a name not in the file counts from zero. Learn again
//     after the software changes. Option for tests: --proc-root DIR.
//   edgeagent-ctl [--socket PATH] [--json] list
//   edgeagent-ctl [--socket PATH] [--json] approve APPROVAL_ID UNIT [--note TEXT]
//   edgeagent-ctl [--socket PATH] [--json] deny    APPROVAL_ID UNIT [--note TEXT]
//   edgeagent-ctl history [--db FILE] [--unit UNIT] [--type EVENT_TYPE] [--last N] [--json]
//     the newest tasks in agentd's history (T08; default /var/lib/edgeagent/history.db), read-only.
//   edgeagent-ctl [--socket PATH] [--json] investigate UNIT [--note TEXT]
//     asks agentd for a report on an application it investigates (apps.d) now, without a detected
//     anomaly: queued as an app_anomaly event with source "operator" (root only).
//
// One request per connection on agentd's control socket (default /run/edgeagent/control.sock):
// a 4-byte length prefix and a JSON object, the same framing as the rest of agentd. agentd
// decides who may decide (root only, never agentd's own user); this tool only asks.
// Exit status: 0 ok, 1 refused or failed, 2 usage or connection error.

#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <map>
#include <sstream>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "edgeagent/history/history.hpp"
#include "edgeagent/investigate/appconf.hpp"
#include "edgeagent/investigate/applog.hpp"
#include "edgeagent/investigate/sha256.hpp"
#include "edgeagent/investigate/unitconfig.hpp"
#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/json.hpp"
#include "edgeagent/logbase/logbase.hpp"
#include "edgeagent/resource/usual_rss.hpp"
#include "edgeagent/tools/registry.hpp"

using edgeagent::Json;

namespace {

void usage(const char* prog) {
    std::fprintf(stderr,
                 "usage: %s [--socket PATH] [--json] list\n"
                 "       %s [--socket PATH] [--json] approve APPROVAL_ID UNIT [--note TEXT]\n"
                 "       %s [--socket PATH] [--json] deny APPROVAL_ID UNIT [--note TEXT]\n"
                 "       %s [--socket PATH] [--json] investigate UNIT [--note TEXT]\n"
                 "       %s history [--db FILE] [--unit UNIT] [--type EVENT_TYPE] [--last N] [--json]\n"
                 "       %s baseline learn --unit UNIT [--since TIME [--until TIME]] [--runs N] [--out FILE] [--apps-dir DIR] [--skip-unclean] [--force]\n"
                 "       %s baseline show --unit UNIT [--out FILE] [--apps-dir DIR]\n"
                 "       %s baseline learn-config --unit UNIT [--apps-dir DIR] [--force]\n"
                 "       %s baseline show-config --unit UNIT [--apps-dir DIR]\n"
                 "       %s baseline learn-memory [--seconds N] [--out FILE]\n"
                 "       %s baseline show-memory [--out FILE]\n",
                 prog, prog, prog, prog, prog, prog, prog, prog, prog, prog, prog);
}

bool exchange(const std::string& path, const Json& request, Json& reply, std::string& error) {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        error = "socket path too long";
        return false;
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        error = "connect " + path + ": " + std::strerror(errno);
        if (fd >= 0) close(fd);
        return false;
    }
    const int64_t deadline = edgeagent::ipc::monotonicMs() + 10000;
    edgeagent::ipc::IoStatus s = edgeagent::ipc::writeFrame(fd, request.dump(), deadline);
    std::string payload;
    edgeagent::ipc::FrameDecoder dec;
    if (s == edgeagent::ipc::IoStatus::kOk) s = edgeagent::ipc::readFrame(fd, dec, payload, deadline);
    close(fd);
    if (s != edgeagent::ipc::IoStatus::kOk) {
        error = std::string("exchange with agentd: ") + edgeagent::ipc::ioStatusName(s);
        return false;
    }
    edgeagent::JsonParseResult p = edgeagent::parseJson(payload);
    if (!p.ok || !p.value.isObject()) {
        error = "unparseable reply from agentd";
        return false;
    }
    reply = std::move(p.value);
    return true;
}

std::string field(const Json& j, const char* key) {
    if (const std::string* s = j.findString(key)) return *s;
    if (const Json* v = j.find(key); v && v->isInt()) return std::to_string(v->asInt());
    return "";
}

void printList(const Json& reply) {
    const Json* list = reply.find("approvals");
    if (!list || !list->isArray() || list->items().empty()) {
        std::printf("no approvals waiting\n");
        return;
    }
    for (const Json& a : list->items()) {
        std::printf("%s  %s  %s\n", field(a, "approval_id").c_str(), field(a, "state").c_str(), field(a, "unit").c_str());
        std::printf("    reason: %s; %s\n", field(a, "reason").c_str(), field(a, "precondition").c_str());
        if (!field(a, "then_restart").empty()) std::printf("    then restarts: %s\n", field(a, "then_restart").c_str());
        std::printf("    diagnosis by %s in %s; waiting %s s, expires in %s s\n", field(a, "diagnosis_source").c_str(),
                    field(a, "task_id").c_str(), field(a, "age_s").c_str(), field(a, "expires_in_s").c_str());
    }
}

// Whether a run ended cleanly, from systemd's lines about it: no failure, and a clean stop seen (a
// run cut by a power loss has no stop at all).
std::string uncleanEnd(const edgeagent::logbase::Run& run) {
    bool stopped = false;
    for (const auto& e : run.entries) {
        if (e.supervisor && (e.message.find("Deactivated successfully") != std::string::npos ||
                             e.message.rfind("Stopped ", 0) == 0))
            stopped = true;
        if (!e.supervisor) continue;
        const std::string& m = e.message;
        if (m.find("Failed with result") != std::string::npos || m.find("code=killed") != std::string::npos ||
            m.find("code=dumped") != std::string::npos || m.find("Watchdog timeout") != std::string::npos)
            return m.substr(0, 160);
        const auto x = m.find("code=exited, status=");
        if (x != std::string::npos && m.compare(x + 20, 2, "0/") != 0) return m.substr(0, 160);
    }
    if (!stopped) return "no clean stop by the service manager (power lost, or the journal ends there)";
    return {};
}

// baseline learn-memory / show-memory: the usual resident sizes (§12.1 H).
int usualRssCommand(const std::string& sub, int argc, char** argv) {
    namespace res = edgeagent::resource;
    std::string out = res::kUsualRssPath, procRoot = "/proc";
    long seconds = 60;
    for (int i = 3; i < argc; ++i) {
        const std::string a = argv[i];
        auto val = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (a == "--out") out = val();
        else if (a == "--proc-root") procRoot = val();
        else if (a == "--seconds" && sub == "learn-memory") seconds = std::strtol(val().c_str(), nullptr, 10);
        else {
            usage(argv[0]);
            return 2;
        }
    }
    if (sub == "show-memory") {
        const res::UsualRss u = res::loadUsualRss(out);
        if (!u.ok) {
            std::fprintf(stderr, "edgeagent-ctl: %s\n", u.error == "absent" ? (out + ": not learned yet").c_str() : u.error.c_str());
            return 1;
        }
        std::vector<std::pair<int64_t, std::string>> bySize;
        for (const auto& [comm, kb] : u.kb) bySize.emplace_back(kb, comm);
        std::sort(bySize.rbegin(), bySize.rend());
        std::printf("%s: usual sizes of %zu process names, learned at %s; the largest:\n", out.c_str(), u.kb.size(),
                    u.learnedAt.c_str());
        for (size_t i = 0; i < bySize.size() && i < 15; ++i)
            std::printf("  %-20s %9.1f MiB\n", bySize[i].second.c_str(), static_cast<double>(bySize[i].first) / 1024.0);
        return 0;
    }
    if (seconds < 1 || seconds > 3600) {
        std::fprintf(stderr, "edgeagent-ctl: --seconds is 1..3600\n");
        return 2;
    }
    std::map<std::string, int64_t> usual;
    const res::ProcfsReader reader(procRoot);
    int samples = 0;
    for (long i = 0; i < seconds; ++i) {
        if (i) ::sleep(1);
        const res::Sample s = reader.read(res::systemClock());
        if (!s.processes.ok()) {
            std::fprintf(stderr, "edgeagent-ctl: cannot read the processes under %s\n", procRoot.c_str());
            return 1;
        }
        res::addUsualRssSample(usual, s);
        ++samples;
    }
    const std::time_t now = std::time(nullptr);
    char when[32];
    std::strftime(when, sizeof when, "%Y-%m-%dT%H:%M:%SZ", std::gmtime(&now));
    const Json b = res::usualRssJson(usual, when, samples);
    const auto slash = out.rfind('/');
    if (slash != std::string::npos && slash > 0) mkdir(out.substr(0, slash).c_str(), 0755);
    const std::string tmp = out + ".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc);
        f << b.dump() << "\n";
        if (!f) {
            std::fprintf(stderr, "edgeagent-ctl: cannot write %s\n", tmp.c_str());
            return 1;
        }
    }
    chmod(tmp.c_str(), 0644);
    if (std::rename(tmp.c_str(), out.c_str()) != 0) {
        std::fprintf(stderr, "edgeagent-ctl: cannot write %s: %s\n", out.c_str(), std::strerror(errno));
        return 1;
    }
    std::printf("learned the usual sizes of %zu process names from %d samples -> %s\n", usual.size(), samples, out.c_str());
    return 0;
}

// The current state of the unit's configuration, read in a child that has dropped to `user` (agentd's):
// this command runs as root and could read files agentd cannot, and the snapshot reaches reports.
bool captureAsUser(const edgeagent::investigate::AppConfig& app, const std::string& systemctl, const std::string& user,
                   const std::string& key, Json& state, gid_t& gid, std::string& error) {
    namespace inv = edgeagent::investigate;
    const struct passwd* pw = geteuid() == 0 ? getpwnam(user.c_str()) : nullptr;
    if (geteuid() == 0 && !pw) {
        error = "no user " + user + " (agentd's)";
        return false;
    }
    gid = pw ? pw->pw_gid : getegid();
    int fds[2];
    if (pipe(fds) != 0) {
        error = "pipe failed";
        return false;
    }
    const pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        error = "fork failed";
        return false;
    }
    if (pid == 0) {
        close(fds[0]);
        if (pw && (initgroups(user.c_str(), pw->pw_gid) != 0 || setgid(pw->pw_gid) != 0 || setuid(pw->pw_uid) != 0)) _exit(3);
        inv::UnitConfigEnv env;
        env.systemctl = systemctl;
        std::string err;
        const Json s = inv::captureConfigState(app, env, key, edgeagent::ipc::monotonicMs() + 10000, err);
        if (!err.empty()) _exit(4);
        const std::string text = s.dump();
        for (size_t at = 0; at < text.size();) {
            const ssize_t n = write(fds[1], text.data() + at, text.size() - at);
            if (n <= 0) _exit(5);
            at += static_cast<size_t>(n);
        }
        _exit(0);
    }
    close(fds[1]);
    std::string text;
    char buf[8192];
    ssize_t n;
    while ((n = read(fds[0], buf, sizeof buf)) > 0) text.append(buf, static_cast<size_t>(n));
    close(fds[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        error = WIFEXITED(status) && WEXITSTATUS(status) == 3 ? "cannot become user " + user : "cannot read the unit (systemctl show)";
        return false;
    }
    const auto p = edgeagent::parseJson(text, edgeagent::JsonLimits{32, 1 << 16});
    if (!p.ok) {
        error = "internal: " + p.error;
        return false;
    }
    state = p.value;
    return true;
}

int learnConfig(const edgeagent::investigate::AppConfig& app, const std::string& systemctl, const std::string& user, bool force) {
    namespace inv = edgeagent::investigate;
    const std::string key = inv::randomHex(32);
    Json state;
    gid_t gid = 0;
    std::string error;
    if (key.empty() || !captureAsUser(app, systemctl, user, key, state, gid, error)) {
        std::fprintf(stderr, "edgeagent-ctl: configuration snapshot: %s\n", key.empty() ? "no random numbers" : error.c_str());
        return 1;
    }
    // Only a configuration the service has started with is known to work.
    std::vector<std::string> problems;
    const auto r = edgeagent::tools::runCapture({systemctl, "show", app.unit, "--no-pager", "-p", "ActiveState", "-p", "Result", "-p",
                                                 "ExecMainStartTimestampMonotonic"},
                                                edgeagent::ipc::monotonicMs() + 10000, nullptr, 4096);
    const auto props = edgeagent::tools::parseSystemctlShow(r.out);
    auto prop = [&](const char* k) {
        if (props.empty()) return std::string();
        const auto it = props.front().find(k);
        return it == props.front().end() ? std::string() : it->second;
    };
    const int64_t startMs = std::strtoll(prop("ExecMainStartTimestampMonotonic").c_str(), nullptr, 10) / 1000;
    if (startMs <= 0) problems.push_back("the service has not run in this boot");
    if (prop("ActiveState") != "active") problems.push_back("the service is " + (prop("ActiveState").empty() ? "unknown" : prop("ActiveState")) + ", not active");
    struct timespec now {};
    clock_gettime(CLOCK_REALTIME, &now);
    const int64_t startWall = static_cast<int64_t>(now.tv_sec) * 1000 + now.tv_nsec / 1000000 - (edgeagent::ipc::monotonicMs() - startMs);
    auto newer = [&](const Json& e, const std::string& name) {
        const Json* c = e.find("ctime_ms");
        if (startMs > 0 && c && c->isInt() && c->asInt() > startWall) problems.push_back(name + " changed after the service started");
    };
    for (const Json& f : state.find("config")->items()) {
        const std::string st = *f.findString("status"), name = *f.findString("file");
        newer(f, name);
        std::printf("  %s: %s%s\n", name.c_str(), st.c_str(),
                    f.find("settings") ? (", " + std::to_string(f.find("settings")->items().size()) + " settings").c_str() : "");
    }
    for (const Json& f : state.find("private_files")->items()) {
        newer(f, *f.findString("path"));
        std::printf("  %s: %s (metadata only)\n", f.findString("path")->c_str(), f.findString("status")->c_str());
    }
    for (const Json& u : state.find("units")->items()) {
        if (u.find("needs_daemon_reload")->asBool()) problems.push_back(*u.findString("unit") + " needs a daemon-reload");
        if (*u.findString("relation") == "self")
            for (const Json& f : u.find("files")->items()) newer(f, *f.findString("path"));
    }
    for (const auto& p : problems) std::fprintf(stderr, "edgeagent-ctl: %s\n", p.c_str());
    if (!problems.empty() && !force) {
        std::fprintf(stderr, "edgeagent-ctl: configuration snapshot refused: this configuration is not known to work (--force to take it anyway)\n");
        return 1;
    }
    char when[32];
    std::strftime(when, sizeof when, "%Y-%m-%dT%H:%M:%SZ", std::gmtime(&now.tv_sec));
    const std::string& out = app.configSnapshot;
    const auto slash = out.rfind('/');
    if (slash != std::string::npos && slash > 0) mkdir(out.substr(0, slash).c_str(), 0755);
    const std::string tmp = out + ".tmp", text = inv::configSnapshotJson(app.unit, when, key, state).dump() + "\n";
    unlink(tmp.c_str());
    const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0640);
    bool ok = fd >= 0 && write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size());
    if (ok && geteuid() == 0) ok = fchown(fd, 0, gid) == 0;
    if (ok) ok = fchmod(fd, 0640) == 0;
    if (fd >= 0) close(fd);
    if (!ok || std::rename(tmp.c_str(), out.c_str()) != 0) {
        std::fprintf(stderr, "edgeagent-ctl: cannot write %s: %s\n", out.c_str(), std::strerror(errno));
        return 1;
    }
    std::printf("configuration snapshot of %s: %zu configuration file(s), %zu private file(s), %zu unit(s) -> %s\n", app.unit.c_str(),
                state.find("config")->items().size(), state.find("private_files")->items().size(), state.find("units")->items().size(),
                out.c_str());
    return 0;
}

int showConfig(const edgeagent::investigate::AppConfig& app) {
    const auto s = edgeagent::investigate::loadConfigSnapshot(app.configSnapshot, app.unit);
    if (s.status != "ok") {
        std::fprintf(stderr, "edgeagent-ctl: %s: %s\n", app.configSnapshot.c_str(), s.status == "absent" ? "not learned yet" : "cannot be read");
        return 1;
    }
    std::printf("%s: %s, learned at %s\n", app.configSnapshot.c_str(), app.unit.c_str(), s.learnedAt.c_str());
    auto settings = [](const Json* list) {
        if (!list) return;
        for (const Json& x : list->items())
            std::printf("    %s = %s\n", x.findString("key")->c_str(), x.find("masked") ? "(masked)" : x.findString("value")->c_str());
    };
    for (const Json& f : s.state.find("config")->items()) {
        std::printf("  %s: %s\n", f.findString("file")->c_str(), f.findString("status")->c_str());
        settings(f.find("settings"));
    }
    for (const Json& u : s.state.find("units")->items()) {
        std::printf("  %s (%s): %zu file(s)\n", u.findString("unit")->c_str(), u.findString("relation")->c_str(), u.find("files")->items().size());
        if (*u.findString("relation") == "self") settings(u.find("settings"));
    }
    return 0;
}

int baselineCommand(const std::vector<std::string>& args, int argc, char** argv) {
    if (args[1] == "learn-memory" || args[1] == "show-memory") return usualRssCommand(args[1], argc, argv);
    namespace inv = edgeagent::investigate;
    namespace lb = edgeagent::logbase;
    std::string unit, out, appsDir = "/etc/edgeagentrt/apps.d", journalctl = "journalctl", systemctl = "systemctl",
                procRoot = "/proc";
    size_t want = 0;
    std::string since, until, user = "edgeagent";
    bool force = false, skipUnclean = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto val = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (a == "--unit") unit = val();
        else if (a == "--out") out = val();
        else if (a == "--apps-dir") appsDir = val();
        else if (a == "--journalctl") journalctl = val();
        else if (a == "--systemctl") systemctl = val();
        else if (a == "--proc-root") procRoot = val();
        else if (a == "--runs") want = static_cast<size_t>(std::strtoul(val().c_str(), nullptr, 10));
        else if (a == "--since") since = val();
        else if (a == "--until") until = val();
        else if (a == "--as-user") user = val();
        else if (a == "--force") force = true;
        else if (a == "--skip-unclean") skipUnclean = true;
    }
    if (unit.empty() || args.size() != 2) {
        usage(argv[0]);
        return 2;
    }
    std::vector<std::string> errors;
    std::vector<inv::AppConfig> apps;
    for (auto& c : inv::loadAppConfigs(appsDir, errors))
        if (c.unit == unit) apps.push_back(std::move(c));
    for (const auto& e : errors) std::fprintf(stderr, "edgeagent-ctl: %s: %s\n", appsDir.c_str(), e.c_str());
    if (args[1] == "learn-config" || args[1] == "show-config") {
        if (apps.empty()) {
            std::fprintf(stderr, "edgeagent-ctl: %s is not an application in %s\n", unit.c_str(), appsDir.c_str());
            return 1;
        }
        return args[1] == "learn-config" ? learnConfig(apps.front(), systemctl, user, force) : showConfig(apps.front());
    }
    if (out.empty()) {
        if (!apps.empty()) out = apps.front().baseline;
        if (out.empty()) out = inv::defaultBaselinePath(unit);
    }
    if (args[1] == "show") {
        const inv::BaselineFile b = inv::loadBaselineFile(out);
        if (!b.ok) {
            std::fprintf(stderr, "edgeagent-ctl: %s\n", b.error.c_str());
            return 1;
        }
        std::printf("%s: %s\n  unit %s\n  binary %s sha256 %s\n  learned from %s runs at %s: %zu init steps, %zu line templates\n",
                    unit.c_str(), out.c_str(), b.unit.c_str(), b.binaryPath.c_str(), b.binarySha256.substr(0, 16).c_str(),
                    field(b.baseline, "runs").c_str(), field(b.baseline, "learned_at").c_str(),
                    b.baseline.find("spine")->items().size(), b.baseline.find("vocabulary")->items().size());
        return 0;
    }
    if (args[1] != "learn") {
        usage(argv[0]);
        return 2;
    }
    std::vector<std::string> cmd = {journalctl, "-u", unit};
    if (since.empty()) cmd.emplace_back("-b");
    else cmd.insert(cmd.end(), {"--since", since});
    if (!until.empty()) cmd.insert(cmd.end(), {"--until", until});
    for (const char* x : {"-o", "json", "--no-pager", "-q", "--output-fields=MESSAGE,_PID,__MONOTONIC_TIMESTAMP,_BOOT_ID"})
        cmd.emplace_back(x);
    const auto r = edgeagent::tools::runCapture(cmd, edgeagent::ipc::monotonicMs() + 60000, nullptr, 256u << 20);
    if (!r.exited || r.exit_code != 0) {
        std::fprintf(stderr, "edgeagent-ctl: journalctl failed\n");
        return 1;
    }
    // Lines grouped by boot (in order of first appearance), then split into runs per boot:
    // monotonic times restart at each boot and PIDs can repeat across boots.
    std::vector<std::string> bootIds;
    std::vector<std::string> bootLines;
    {
        std::istringstream in(r.out);
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty()) continue;
            const auto p = edgeagent::parseJson(line);
            const std::string* id = p.ok ? p.value.findString("_BOOT_ID") : nullptr;
            const std::string boot = id ? *id : std::string();
            size_t i = 0;
            while (i < bootIds.size() && bootIds[i] != boot) ++i;
            if (i == bootIds.size()) {
                bootIds.push_back(boot);
                bootLines.emplace_back();
            }
            bootLines[i] += line;
            bootLines[i] += '\n';
        }
    }
    // With --since, each boot is then read whole by its ID, and a run is kept only if its first
    // application line is inside the window: a run already going when the window opened is not
    // complete, and a boot's first lines may carry the early clock and fall outside the window
    // although they belong to a run inside it.
    std::vector<lb::Run> runs;
    for (size_t i = 0; i < bootLines.size(); ++i) {
        if (since.empty() || bootIds[i].empty()) {
            for (auto& run : lb::runsFromJournal(bootLines[i])) runs.push_back(std::move(run));
            continue;
        }
        int64_t windowFirst = -1, windowLast = -1;
        for (const auto& run : lb::runsFromJournal(bootLines[i]))
            for (const auto& e : run.entries)
                if (!e.supervisor) {
                    if (windowFirst < 0 || e.tMs < windowFirst) windowFirst = e.tMs;
                    windowLast = std::max(windowLast, e.tMs);
                }
        std::vector<std::string> whole = {journalctl, "-u", unit, "-b", bootIds[i]};
        for (const char* x : {"-o", "json", "--no-pager", "-q", "--output-fields=MESSAGE,_PID,__MONOTONIC_TIMESTAMP"})
            whole.emplace_back(x);
        const auto w = edgeagent::tools::runCapture(whole, edgeagent::ipc::monotonicMs() + 60000, nullptr, 256u << 20);
        if (!w.exited || w.exit_code != 0) {
            std::fprintf(stderr, "edgeagent-ctl: journalctl -b %s failed\n", bootIds[i].c_str());
            return 1;
        }
        for (auto& run : lb::runsFromJournal(w.out)) {
            int64_t first = -1;
            for (const auto& e : run.entries)
                if (!e.supervisor) {
                    first = e.tMs;
                    break;
                }
            if (first >= 0 && windowFirst >= 0 && first < windowFirst) {
                std::fprintf(stderr, "edgeagent-ctl: run of pid %d began before %s (left out)\n", run.pid, since.c_str());
                continue;
            }
            if (first < 0 && run.pid > 0) continue;
            if (!until.empty() && first > windowLast) continue;  // began after the window
            runs.push_back(std::move(run));
        }
    }
    const long found = static_cast<long>(bootIds.size());
    if (!since.empty()) std::fprintf(stderr, "edgeagent-ctl: %zu run(s) in %ld boot(s) since %s\n", runs.size(), found, since.c_str());
    // Only finished runs: the newest one (this boot) may still be going, and a run of only the service
    // manager's "Starting" (pid 0) has not begun.
    while (!runs.empty() && runs.back().pid <= 0) runs.pop_back();
    if (!runs.empty()) {
        struct stat st {};
        const auto& last = runs.back();
        if (last.pid > 0 && stat((procRoot + "/" + std::to_string(last.pid)).c_str(), &st) == 0) runs.pop_back();
    }
    if (want && runs.size() > want) runs.erase(runs.begin(), runs.end() - static_cast<long>(want));
    bool bad = false;
    for (auto it = runs.begin(); it != runs.end();) {
        const std::string why = uncleanEnd(*it);
        if (why.empty()) {
            ++it;
            continue;
        }
        std::fprintf(stderr, "edgeagent-ctl: run of pid %d did not end cleanly%s: %s\n", it->pid,
                     skipUnclean ? " (skipped)" : "", why.c_str());
        if (skipUnclean) it = runs.erase(it);
        else {
            bad = true;
            ++it;
        }
    }
    if (bad) {
        std::fprintf(stderr, "edgeagent-ctl: refused; learn only from normal runs (use --runs to pick the newest ones)\n");
        return 1;
    }
    auto learned = lb::learn(runs);
    if (!learned.ok) {
        std::fprintf(stderr, "edgeagent-ctl: %s\n", learned.error.c_str());
        return 1;
    }
    size_t deviating = 0;
    for (const auto& run : runs) {
        const Json c = lb::check(learned.baseline, run);
        if (*c.findString("verdict") != "normal") {
            ++deviating;
            std::fprintf(stderr, "edgeagent-ctl: learning run of pid %d deviates from the baseline: %s\n", run.pid,
                         c.find("deviations")->dump().substr(0, 300).c_str());
        }
    }
    if (deviating && !force) {
        std::fprintf(stderr, "edgeagent-ctl: refused (%zu run(s) unlike the others); --force to keep it anyway\n", deviating);
        return 1;
    }
    const std::string exe = inv::unitExecutable(systemctl, unit, edgeagent::ipc::monotonicMs() + 10000);
    const std::string hash = exe.empty() ? std::string() : inv::sha256File(exe);
    if (hash.empty()) {
        std::fprintf(stderr, "edgeagent-ctl: cannot read the executable of %s\n", unit.c_str());
        return 1;
    }
    Json b = learned.baseline;
    b.set("unit", Json::string(unit));
    b.set("binary", Json::object().set("path", Json::string(exe)).set("sha256", Json::string(hash)));
    char when[32];
    const std::time_t now = std::time(nullptr);
    std::strftime(when, sizeof when, "%Y-%m-%dT%H:%M:%SZ", std::gmtime(&now));
    b.set("learned_at", Json::string(when));
    Json pids = Json::array();
    for (const auto& run : runs) pids.push(Json::integer(run.pid));
    b.set("learned_pids", std::move(pids));
    b.set("learned_boots", Json::integer(found));
    if (!since.empty()) b.set("learned_since", Json::string(since));
    if (!until.empty()) b.set("learned_until", Json::string(until));
    const auto slash = out.rfind('/');
    if (slash != std::string::npos && slash > 0) mkdir(out.substr(0, slash).c_str(), 0755);
    const std::string tmp = out + ".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc);
        f << b.dump() << "\n";
        if (!f) {
            std::fprintf(stderr, "edgeagent-ctl: cannot write %s\n", tmp.c_str());
            return 1;
        }
    }
    if (std::rename(tmp.c_str(), out.c_str()) != 0) {
        std::fprintf(stderr, "edgeagent-ctl: cannot write %s: %s\n", out.c_str(), std::strerror(errno));
        return 1;
    }
    std::printf("learned %s from %zu runs: %zu init steps, %zu line templates -> %s\n", unit.c_str(), runs.size(),
                b.find("spine")->items().size(), b.find("vocabulary")->items().size(), out.c_str());
    // The log baseline stands on its own: a refused snapshot is reported, not an error.
    if (!apps.empty() && out == apps.front().baseline && learnConfig(apps.front(), systemctl, user, force) != 0)
        std::fprintf(stderr, "edgeagent-ctl: the log baseline is learned; take the configuration snapshot with: baseline learn-config --unit %s\n",
                     unit.c_str());
    return 0;
}

int historyCommand(int argc, char** argv) {
    std::string db = "/var/lib/edgeagent/history.db", unit, type;
    int last = 20;
    bool json = false;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        auto val = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (a == "--db") db = val();
        else if (a == "--unit") unit = val();
        else if (a == "--type") type = val();
        else if (a == "--last") last = std::max(1, std::atoi(val().c_str()));
        else if (a == "--json") json = true;
        else {
            usage(argv[0]);
            return 2;
        }
    }
    edgeagent::history::Store store;
    std::string err;
    if (!store.open(db, true, err)) {
        std::fprintf(stderr, "edgeagent-ctl: %s: %s\n", db.c_str(), err.c_str());
        return 1;
    }
    const Json rows = store.list(unit, type, last);
    if (json) {
        std::printf("%s\n", rows.dump().c_str());
        return 0;
    }
    for (const Json& r : rows.items()) {
        const std::time_t t = static_cast<std::time_t>(r.find("at_s")->asInt());
        char when[32];
        std::strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", std::gmtime(&t));
        std::string what = field(r, "category");
        if (!field(r, "side").empty()) what += "/" + field(r, "side");
        std::string cause = field(r, "cause");
        if (cause.size() > 90) cause = cause.substr(0, 87) + "...";
        std::printf("%sZ  %-24s %-26s %-9s %-28s %s\n", when, field(r, "event_type").c_str(), field(r, "resource_id").c_str(),
                    field(r, "diagnosis_source").c_str(), what.c_str(), cause.c_str());
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 2 && std::string(argv[1]) == "history") return historyCommand(argc, argv);
    if (argc >= 3 && std::string(argv[1]) == "baseline") {
        std::vector<std::string> a = {"baseline", argv[2]};
        return baselineCommand(a, argc, argv);
    }
    std::string socketPath = "/run/edgeagent/control.sock";
    bool json = false;
    std::string note;
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--socket" && i + 1 < argc) {
            socketPath = argv[++i];
        } else if (a == "--note" && i + 1 < argc) {
            note = argv[++i];
        } else if (a == "--json") {
            json = true;
        } else if (a == "--help" || a == "-h") {
            usage(argv[0]);
            return 0;
        } else if (!a.empty() && a[0] == '-') {
            usage(argv[0]);
            return 2;
        } else {
            args.push_back(a);
        }
    }
    Json req = Json::object();
    req.set("version", Json::integer(1));
    if (args.size() == 1 && args[0] == "list") {
        req.set("type", Json::string("list"));
    } else if (args.size() == 3 && (args[0] == "approve" || args[0] == "deny")) {
        req.set("type", Json::string(args[0])).set("approval_id", Json::string(args[1]));
        req.set("unit", Json::string(args[2]));
        if (!note.empty()) req.set("note", Json::string(note));
    } else if (args.size() == 2 && args[0] == "investigate") {
        req.set("type", Json::string("investigate")).set("unit", Json::string(args[1]));
        if (!note.empty()) req.set("note", Json::string(note));
    } else {
        usage(argv[0]);
        return 2;
    }
    Json reply;
    std::string error;
    if (!exchange(socketPath, req, reply, error)) {
        std::fprintf(stderr, "edgeagent-ctl: %s\n", error.c_str());
        return 2;
    }
    const std::string status = field(reply, "status");
    if (json) {
        std::printf("%s\n", reply.dump().c_str());
    } else if (status == "ok" && args[0] == "list") {
        printList(reply);
    } else {
        std::printf("%s: %s (%s)\n", status.c_str(), field(reply, "detail").c_str(), field(reply, "code").c_str());
    }
    return status == "ok" ? 0 : 1;
}
