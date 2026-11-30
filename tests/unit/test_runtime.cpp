// M2-3 runtime pieces without threads: detectors, health, event normalisation.

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include "check.hpp"
#include "edgeagent/runtime/agent.hpp"
#include "edgeagent/runtime/detectors.hpp"
#include "edgeagent/runtime/health.hpp"
#include "edgeagent/runtime/notify.hpp"
#include "edgeagent/runtime/service_watch.hpp"

using namespace edgeagent;
using namespace edgeagent::runtime;

static void cpuDetector() {
    ThresholdDetector d({85.0, 3, 10000}, true);
    CHECK(!d.feed(90, 0));
    CHECK(!d.feed(90, 1000));
    CHECK(d.feed(90, 2000));  // third consecutive breach: raise
    CHECK(d.inEpisode());
    CHECK_EQ(d.consecutive(), 3);
    CHECK(!d.feed(95, 3000));    // same episode: no repeat...
    CHECK(!d.feed(95, 11000));   // ...until reraise_ms after the last raise
    CHECK(d.feed(95, 12000));
    CHECK(!d.feed(50, 13000));   // one quiet sample ends the episode
    CHECK(!d.inEpisode());
    CHECK(!d.feed(90, 14000));
    CHECK(!d.feed(90, 15000));
    CHECK(d.feed(90, 16000));    // a new episode is raised again
    // A dip breaks the streak before it raises.
    ThresholdDetector e({85.0, 3, 10000}, true);
    CHECK(!e.feed(90, 0));
    CHECK(!e.feed(90, 1));
    CHECK(!e.feed(10, 2));
    CHECK(!e.feed(90, 3));
    CHECK(!e.feed(90, 4));
    CHECK(e.feed(90, 5));
    ThresholdDetector b({85.0, 1, 0}, true);
    CHECK(b.feed(85.0, 0));
}

static void memoryDetector() {
    ThresholdDetector d({10.0, 2, 60000}, false);  // low is bad
    CHECK(!d.feed(30.0, 0));
    CHECK(!d.feed(9.5, 1000));
    CHECK(d.feed(8.0, 2000));
    CHECK(!d.feed(8.0, 3000));
    CHECK(!d.feed(40.0, 4000));
    Json ev = makeMemoryEvent(4.0, 150000, 3700000, 2, 10.0);
    CHECK_EQ(*ev.findString("type"), std::string("memory_pressure"));
    CHECK_EQ(*ev.findString("severity"), std::string("critical"));  // <= half the threshold
    const Json warnMem = makeMemoryEvent(8.0, 300000, 3700000, 2, 10.0);
    CHECK_EQ(*warnMem.findString("severity"), std::string("warning"));
    CHECK_EQ(ev.find("data")->find("available_kb")->asInt(), 150000);
    Json cpu = makeCpuEvent(97.0, 3, 85.0);
    CHECK_EQ(*cpu.findString("type"), std::string("cpu_runaway"));
    CHECK_EQ(*cpu.findString("severity"), std::string("critical"));
    const Json warnCpu = makeCpuEvent(90.0, 3, 85.0);
    CHECK_EQ(*warnCpu.findString("severity"), std::string("warning"));
}

static void health() {
    Health h;
    h.beat("monitor", "sampling", 3000, 1000);
    h.beat("scheduler", "busy", 10000, 1000);
    std::vector<std::string> stalled;
    Json s = h.snapshot(3500, &stalled);
    CHECK_EQ(*s.findString("status"), std::string("ok"));
    CHECK(stalled.empty());
    s = h.snapshot(4500, &stalled);  // monitor 3500 ms > 3000 ms budget
    CHECK_EQ(*s.findString("status"), std::string("degraded"));
    CHECK_EQ(stalled.size(), 1u);
    CHECK_EQ(stalled[0], std::string("monitor"));
    CHECK(s.find("threads")->find("monitor")->find("stalled")->asBool());
    // A beat clears it; a finished thread is never stalled.
    h.beat("monitor", "sampling", 3000, 4600);
    h.finished("scheduler", 4600);
    stalled.clear();
    s = h.snapshot(100000 - 1, &stalled);
    CHECK_EQ(stalled.size(), 1u);  // monitor again (old beat), scheduler finished
    CHECK_EQ(*s.find("threads")->find("scheduler")->findString("state"), std::string("finished"));
}

static void normalise() {
    Json ev = parseJson(R"({"type":"x","source":"y","severity":"info"})").value;
    std::string err;
    CHECK(normaliseEvent(ev, 7, err));
    for (const char* k : {"event_id", "correlation_id", "resource_id", "observed_at"}) CHECK(ev.findString(k));
    CHECK(ev.find("monotonic_ms") && ev.find("data"));
    Json keep = parseJson(R"({"type":"x","source":"y","severity":"info","correlation_id":"c-1"})").value;
    CHECK(normaliseEvent(keep, 1, err));
    CHECK_EQ(*keep.findString("correlation_id"), std::string("c-1"));
    Json bad = parseJson(R"({"type":"x","source":"y"})").value;
    CHECK(!normaliseEvent(bad, 1, err));
    CHECK(err.find("severity") != std::string::npos);
    Json notObj = Json::array();
    CHECK(!normaliseEvent(notObj, 1, err));
}

static void systemctlParse() {
    const std::string out =
        "Id=a.service\nLoadState=loaded\nActiveState=failed\nNRestarts=2\n\n"
        "Id=b.service\nLoadState=not-found\nActiveState=inactive\n\n"
        "LoadState=loaded\n";  // no Id: dropped
    const auto units = parseSystemctlShow(out);
    CHECK_EQ(units.size(), 2u);
    CHECK_EQ(units[0].at("Id"), std::string("a.service"));
    CHECK_EQ(units[0].at("NRestarts"), std::string("2"));
    CHECK_EQ(units[1].at("LoadState"), std::string("not-found"));
    CHECK(parseSystemctlShow("").empty());
    const auto argv = systemctlShowArgv("systemctl", {"a.service", "b.service"});
    CHECK_EQ(argv.front(), std::string("systemctl"));
    CHECK_EQ(argv.back(), std::string("b.service"));
}

static UnitProps unit(const std::string& id, const std::string& active, int restarts = 0,
                      const std::string& load = "loaded") {
    return {{"Id", id}, {"LoadState", load}, {"ActiveState", active}, {"SubState", active},
            {"Result", active == "failed" ? "exit-code" : "success"}, {"ExecMainStatus", "3"},
            {"ExecMainCode", "1"}, {"NRestarts", std::to_string(restarts)}};
}

static std::string trigger(const std::optional<Json>& e) {
    return e ? *e->find("data")->findString("trigger") : std::string("-");
}

static void serviceTracker() {
    ServiceTracker t;
    // Already failed at first sight: raised once.
    CHECK_EQ(trigger(t.observe(unit("a.service", "failed"))), std::string("failed_at_start"));
    CHECK_EQ(trigger(t.observe(unit("a.service", "failed"))), std::string("-"));  // stays failed: silent
    // Healthy at first sight: nothing; entering failed: raised, with the unit's details.
    CHECK_EQ(trigger(t.observe(unit("b.service", "active"))), std::string("-"));
    const auto e = t.observe(unit("b.service", "failed"));
    CHECK_EQ(trigger(e), std::string("entered_failed"));
    CHECK_EQ(*e->findString("type"), std::string("service_failed"));
    CHECK_EQ(*e->findString("source"), std::string("service_monitor"));
    CHECK_EQ(*e->findString("severity"), std::string("critical"));
    CHECK_EQ(*e->findString("resource_id"), std::string("b.service"));
    CHECK_EQ(e->find("data")->find("exec_main_status")->asInt(), 3);
    // Restart=on-failure: back to active with NRestarts+1 is a crash too.
    const auto r = t.observe(unit("b.service", "active", 1));
    CHECK_EQ(trigger(r), std::string("restarted"));
    CHECK_EQ(*r->findString("severity"), std::string("error"));
    CHECK_EQ(trigger(t.observe(unit("b.service", "active", 1))), std::string("-"));
    // A crash loop that is never seen as "failed" still raises on every restart.
    CHECK_EQ(trigger(t.observe(unit("b.service", "activating", 2))), std::string("restarted"));
    // Removed (reset transient unit): history resets; the next failure is "entered_failed".
    CHECK_EQ(trigger(t.observe(unit("b.service", "inactive", 0, "not-found"))), std::string("-"));
    CHECK_EQ(trigger(t.observe(unit("b.service", "active", 0))), std::string("-"));
    CHECK_EQ(trigger(t.observe(unit("b.service", "failed", 0))), std::string("entered_failed"));
    // No Id: ignored.
    CHECK(!t.observe(UnitProps{{"ActiveState", "failed"}}).has_value());
}

static void notifier() {
    // Outside systemd: a silent no-op.
    unsetenv("NOTIFY_SOCKET");
    unsetenv("WATCHDOG_USEC");
    unsetenv("WATCHDOG_PID");
    {
        SystemdNotifier n;
        CHECK(!n.enabled());
        CHECK(!n.send("READY=1"));
        CHECK_EQ(n.watchdogMs(), 0);
    }
    // A real datagram socket standing in for systemd.
    char dir[] = "/tmp/edgeagent-notify-XXXXXX";
    CHECK(mkdtemp(dir) != nullptr);
    const std::string path = std::string(dir) + "/notify";
    const int srv = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    CHECK(bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    setenv("NOTIFY_SOCKET", path.c_str(), 1);
    setenv("WATCHDOG_USEC", "2000000", 1);
    setenv("WATCHDOG_PID", std::to_string(getpid()).c_str(), 1);
    {
        SystemdNotifier n;
        CHECK(n.enabled());
        CHECK_EQ(n.watchdogMs(), 2000);
        // Children must not inherit the socket.
        CHECK(std::getenv("NOTIFY_SOCKET") == nullptr);
        CHECK(std::getenv("WATCHDOG_USEC") == nullptr);
        CHECK(std::getenv("WATCHDOG_PID") == nullptr);
        CHECK(n.send("READY=1"));
        char buf[64] = {};
        const ssize_t got = recv(srv, buf, sizeof(buf) - 1, 0);
        CHECK_EQ(std::string(buf, got > 0 ? static_cast<size_t>(got) : 0), std::string("READY=1"));
    }
    // WATCHDOG_PID names another process: the watchdog request is not ours.
    setenv("NOTIFY_SOCKET", path.c_str(), 1);
    setenv("WATCHDOG_USEC", "2000000", 1);
    setenv("WATCHDOG_PID", "1", 1);
    {
        SystemdNotifier n;
        CHECK_EQ(n.watchdogMs(), 0);
    }
    // A relative path is not a valid NOTIFY_SOCKET.
    setenv("NOTIFY_SOCKET", "relative/path", 1);
    {
        SystemdNotifier n;
        CHECK(!n.enabled());
    }
    unsetenv("NOTIFY_SOCKET");
    unsetenv("WATCHDOG_USEC");
    unsetenv("WATCHDOG_PID");
    close(srv);
    unlink(path.c_str());
    rmdir(dir);
}

int main() {
    systemctlParse();
    serviceTracker();
    notifier();
    cpuDetector();
    memoryDetector();
    health();
    normalise();
    return edgeagent::test::finish();
}
