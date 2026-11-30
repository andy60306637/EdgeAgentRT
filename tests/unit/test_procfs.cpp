#include <limits>
#include <string>
#include <vector>

#include "check.hpp"
#include "edgeagent/json_writer.hpp"
#include "edgeagent/resource/procfs.hpp"

using namespace edgeagent::resource;

static void procStat() {
    std::vector<CpuTimes> cpus;
    CHECK(parseProcStat("cpu  10 1 5 100 2 3 4 5 0 0\ncpu0 10 1 5 100 2 3 4 5\nintr 1 2\n", cpus));
    CHECK_EQ(cpus.size(), 2u);
    CHECK_EQ(cpus[0].cpu, -1);
    CHECK_EQ(cpus[0].total(), 130u);
    CHECK_EQ(cpus[0].idleAll(), 102u);
    CHECK_EQ(cpus[1].cpu, 0);

    // Old kernels print only user nice system idle.
    CHECK(parseProcStat("cpu 1 2 3 4\ncpu0 1 2 3 4\n", cpus));
    CHECK_EQ(cpus[0].total(), 10u);

    CHECK(!parseProcStat("cpu0 1 2 3 4\n", cpus));           // no aggregate line
    CHECK(!parseProcStat("cpu  1 2 x 4\n", cpus));           // garbage
    CHECK(!parseProcStat("cpu  1 2 3\n", cpus));             // too short
    CHECK(!parseProcStat("cpu  1 2 3 4\ncpuX 1 2 3 4\n", cpus));
}

static void meminfo() {
    MemInfo m;
    CHECK(parseMeminfo("MemTotal: 100 kB\nMemAvailable: 40 kB\nHugePages_Total: 0\n", m));
    CHECK_EQ(*m.total_kb, 100u);
    CHECK_EQ(*m.available_kb, 40u);
    CHECK(!m.swap_total_kb.has_value());  // missing stays unknown, not 0

    CHECK(parseMeminfo("MemTotal: 100 kB\nMemFree: 60 kB\n", m));
    CHECK(!m.available_kb.has_value());   // pre-3.14 kernels
    CHECK(!parseMeminfo("MemFree: 60 kB\n", m));       // MemTotal is mandatory
    CHECK(!parseMeminfo("MemTotal: lots kB\n", m));
}

static void loadavgUptime() {
    LoadAvg l;
    CHECK(parseLoadavg("0.13 0.05 0.02 2/123 4567\n", l));
    CHECK_NEAR(l.load1, 0.13, 1e-9);
    CHECK_EQ(l.running, 2u);
    CHECK_EQ(l.total, 123u);
    CHECK(!parseLoadavg("0.13 0.05 0.02 2-123 4567\n", l));

    double up = 0;
    CHECK(parseUptime("61.23 300.50\n", up));
    CHECK_NEAR(up, 61.23, 1e-9);
    CHECK(!parseUptime("\n", up));
}

static void pressure() {
    Pressure p;
    CHECK(parsePressure("some avg10=1.50 avg60=0.50 avg300=0.10 total=123456\n", p));
    CHECK(p.some.has_value());
    CHECK(!p.full.has_value());  // cpu "full" absent on older kernels
    CHECK_EQ(p.some->total_us, 123456u);
    CHECK(parsePressure("some avg10=0 avg60=0 avg300=0 total=0\n"
                        "full avg10=0 avg60=0 avg300=0 total=7\n", p));
    CHECK_EQ(p.full->total_us, 7u);
    CHECK(!parsePressure("some avg10=a avg60=0 avg300=0 total=0\n", p));
    CHECK(!parsePressure("", p));
}

static void pidStat() {
    ProcessStat s;
    const std::string line =
        "42 (my (odd) name) R 1 42 42 0 -1 0 0 0 0 0 7 3 0 0 20 0 4 0 999 1000 25 0\n";
    CHECK(parsePidStat(line, s));
    CHECK_EQ(s.pid, 42);
    CHECK_EQ(s.comm, std::string("my (odd) name"));
    CHECK_EQ(s.state, 'R');
    CHECK_EQ(s.utime, 7u);
    CHECK_EQ(s.stime, 3u);
    CHECK_EQ(s.num_threads, 4);
    CHECK_EQ(s.starttime, 999u);
    CHECK_EQ(s.rss_pages, 25);

    CHECK(!parsePidStat("42 (truncated) R 1 2 3\n", s));
    CHECK(!parsePidStat("x (bad) R 1 42 42 0 -1 0 0 0 0 0 7 3 0 0 20 0 4 0 999 1000 25\n", s));
    CHECK(!parsePidStat("no parens here", s));
}

static void jsonWriter() {
    edgeagent::JsonWriter w;
    w.beginObject();
    w.key("s").string("a\"b\\c\n\x01\xff");
    w.key("n").integer(-3);
    w.key("f").fixed(1.005, 1);
    w.key("x").fixed(std::numeric_limits<double>::infinity());
    w.key("a").beginArray().integer(1).null().boolean(true).endArray();
    w.key("o").beginObject().endObject();
    w.endObject();
    // Plain escapes on purpose: GCC expands ÿ even inside raw strings.
    CHECK_EQ(w.str(), std::string("{\"s\":\"a\\\"b\\\\c\\n\\u0001\\u00ff\",\"n\":-3,\"f\":1.0,"
                                  "\"x\":null,\"a\":[1,null,true],\"o\":{}}"));
}

int main() {
    procStat();
    meminfo();
    loadavgUptime();
    pressure();
    pidStat();
    jsonWriter();
    return edgeagent::test::finish();
}
