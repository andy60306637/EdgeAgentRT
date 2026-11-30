// M2-3 runtime pieces without threads: detectors, health, event normalisation.

#include <string>
#include <vector>

#include "check.hpp"
#include "edgeagent/runtime/agent.hpp"
#include "edgeagent/runtime/detectors.hpp"
#include "edgeagent/runtime/health.hpp"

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

int main() {
    cpuDetector();
    memoryDetector();
    health();
    normalise();
    return edgeagent::test::finish();
}
