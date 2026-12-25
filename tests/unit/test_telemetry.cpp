// The telemetry recorder's records, log counts and files (S1).
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "check.hpp"
#include "edgeagent/telemetry/telemetry.hpp"

namespace fs = std::filesystem;
using namespace edgeagent;
using namespace edgeagent::telemetry;

namespace {

std::string tempDir() {
    char t[] = "/tmp/telemetry-test-XXXXXX";
    return mkdtemp(t);
}

void put(const std::string& path, const std::string& text) {
    fs::create_directories(fs::path(path).parent_path());
    std::ofstream(path) << text;
}

void testSample() {
    const std::string d = tempDir();
    Roots r{d + "/proc", d + "/sys"};
    put(r.proc + "/stat", "cpu  1 2 3 4 5 6 7 8 0 0\ncpu0 1 2 3 4 5 6 7 8 0 0\n");
    put(r.proc + "/meminfo", "MemTotal: 100 kB\nMemAvailable:   42 kB\n");
    put(r.proc + "/pressure/cpu", "some avg10=0.00 avg60=0.00 avg300=0.00 total=77\nfull avg10=0.00 avg60=0.00 avg300=0.00 total=5\n");
    put(r.proc + "/pressure/io", "some avg10=0.00 avg60=0.00 avg300=0.00 total=9\n");
    put(r.proc + "/diskstats", "259 0 nvme0n1 1 2 300 4 5 6 700 8 9 1000 11\n259 1 nvme0n1p1 1 2 300 4 5 6 700 8 9 1000 11\n7 0 loop0 1 1 1 1 1 1 1 1 1 1 1\n");
    fs::create_directories(r.sys + "/block/nvme0n1");
    put(r.proc + "/net/dev", "Inter-|   Receive\n face |bytes\n    lo: 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1 1\n  eth0: 100 1 2 3 0 0 0 0 200 1 4 5 0 0 0 0\n");
    put(r.proc + "/net/snmp", "Ip: A\nIp: 1\nTcp: RtoMin OutSegs OutRsts\nTcp: 200 10 3\n");
    fs::create_directories(r.proc + "/12");
    fs::create_directories(r.proc + "/345");
    put(r.sys + "/class/thermal/thermal_zone0/temp", "41000\n");
    put(r.sys + "/class/thermal/thermal_zone1/temp", "52000\n");
    put(r.sys + "/class/thermal/thermal_zone2/temp", "");  // no value
    const std::string a = r.sys + "/fs/cgroup/system.slice/a.service";
    put(a + "/cpu.stat", "usage_usec 1000\nuser_usec 600\nsystem_usec 400\n");
    put(a + "/memory.stat", "anon 11\nfile 22\npgfault 9\npgmajfault 3\n");
    put(a + "/pids.current", "7\n");
    put(a + "/cpu.pressure", "some avg10=0.00 avg60=0.00 avg300=0.00 total=88\n");
    put(r.sys + "/fs/cgroup/system.slice/x.mount/cpu.stat", "usage_usec 1\n");
    fs::create_directories(r.sys + "/fs/cgroup/system.slice/gone.service");

    CHECK_EQ(sampleRecord(r, 5000).dump(),
             std::string("{\"k\":\"s\",\"t\":5000,\"cpu\":[1,2,3,4,5,6,7,8],\"mem_available_kb\":42,\"stall\":[77,null,9],"
                         "\"disk\":{\"nvme0n1\":[300,700,1000]},\"net\":{\"eth0\":[100,200,14]},\"tcp_resets\":3,\"temp_mc\":52000,"
                         "\"processes\":2,\"svc\":{\"a.service\":[1000,400,11,22,3,7,88,null,null]}}"));
    // Nothing readable: null everywhere, no zero.
    CHECK_EQ(sampleRecord({d + "/none", d + "/none"}, 1).dump(),
             std::string("{\"k\":\"s\",\"t\":1,\"cpu\":null,\"mem_available_kb\":null,\"stall\":[null,null,null],\"disk\":null,"
                         "\"net\":null,\"tcp_resets\":null,\"temp_mc\":null,\"processes\":null,\"svc\":{}}"));
    fs::remove_all(d);
}

void testUnits() {
    CHECK_EQ(unitName("sshd@144-192.168.0.200:22-10.0.0.1:4.service"), std::string("sshd@.service"));
    CHECK_EQ(unitName("a.b.service"), std::string("a.b.service"));
    CHECK_EQ(unitRecord("Id=a.service\nActiveState=active\nSubState=running\nNRestarts=2\nExecMainStartTimestampMonotonic=7000000\n"
                        "Requires=b.service system.slice\nWants=c@x.service b.service\nAfter=basic.target c@1.service\n\nId=d.timer\nActiveState=active\n",
                        9)
                 .dump(),
             std::string("{\"k\":\"u\",\"t\":9,\"units\":{\"a.service\":{\"active\":\"active\",\"sub\":\"running\",\"restarts\":2,"
                         "\"start_ms\":7000,\"needs\":[\"b.service\",\"c@.service\"],\"after\":[\"c@.service\"]}}}"));
}

std::string entry(int n, int64_t ms, const std::string& rest) {
    return "{\"__CURSOR\":\"c" + std::to_string(n) + "\",\"__MONOTONIC_TIMESTAMP\":\"" + std::to_string(ms * 1000) + "\"," + rest + "}\n";
}

void testLogs() {
    LogCounts c(5000);
    CHECK_EQ(c.ingest(entry(0, 100, "\"_SYSTEMD_UNIT\":\"a.service\",\"MESSAGE\":\"old\""), false), 1u);
    CHECK_EQ(c.cursor(), std::string("c0"));
    CHECK(c.take(1000000).empty());
    const std::string a = "\"_PID\":\"9\",\"_SYSTEMD_UNIT\":\"a.service\",";
    const std::string longLine = entry(7, 11000, a + "\"PRIORITY\":\"6\",\"MESSAGE\":\"" + std::string(20000, 'x') + "\"");
    CHECK_EQ(c.ingest(entry(1, 5000, a + "\"PRIORITY\":\"6\",\"MESSAGE\":\"frame 17 took 3 ms\"") +
                      entry(2, 9999, a + "\"PRIORITY\":\"4\",\"MESSAGE\":\"frame 18 took 5 ms\"") +
                      entry(3, 9999, "\"_PID\":\"1\",\"UNIT\":\"a.service\",\"MESSAGE_ID\":\"d9b373ed55a64feb8242e02dbe79a49c\",\"MESSAGE\":\"a.service: Failed\"") +
                      entry(4, 9999, "\"_PID\":\"1\",\"UNIT\":\"session-1.scope\",\"MESSAGE_ID\":\"39f53479d3a045ac8e11786248231fbf\",\"MESSAGE\":\"x\"") +
                      entry(5, 10000, a + "\"PRIORITY\":\"3\",\"MESSAGE\":[1,2,3]") + entry(6, 10001, "\"MESSAGE\":\"kernel says\"") + longLine),
             7u);
    CHECK_EQ(c.cursor(), std::string("c7"));  // also behind a line the parser refuses
    const auto first = c.take(10000);
    CHECK_EQ(first.size(), 1u);
    const std::string id = templateId("frame 1 took 1 ms");
    CHECK_EQ(id.size(), 12u);
    CHECK_EQ(first[0].dump(), "{\"k\":\"l\",\"t\":5000,\"units\":{\"a.service\":{\"n\":2,\"w\":1,\"tmpl\":{\"" + id + "\":2},\"state\":{\"failed\":1}}}}");
    const auto second = c.take(15000);
    CHECK_EQ(second.size(), 1u);
    CHECK_EQ(second[0].dump(), "{\"k\":\"l\",\"t\":10000,\"units\":{\"-\":{\"n\":1,\"w\":0,\"tmpl\":{\"" + templateId("kernel says") +
                                   "\":1}},\"a.service\":{\"n\":1,\"w\":1,\"tmpl\":{\"*\":1}}}}");
    CHECK(c.take(1000000).empty());

    std::string many;
    for (int i = 0; i < 100; ++i) many += entry(10 + i, 20000, a + "\"MESSAGE\":\"word" + std::string(1, static_cast<char>('a' + i % 26)) + std::string(1, static_cast<char>('a' + i / 26)) + "\"");
    c.ingest(many);
    const auto capped = c.take(25000);
    const Json* t = capped.at(0).find("units")->find("a.service")->find("tmpl");
    CHECK_EQ(t->members().size(), 65u);
    CHECK_EQ(t->find("*")->asInt(), 36);
}

void testWriter() {
    const std::string d = tempDir() + "/t";
    std::string err;
    const Json r = Json::object().set("x", Json::string(std::string(90, 'a')));  // 99 bytes with the newline
    auto files = [&] {
        std::vector<std::string> n;
        for (const auto& e : fs::directory_iterator(d)) n.push_back(e.path().filename().string());
        std::sort(n.begin(), n.end());
        return n;
    };
    {
        Writer w(d, 1000, 200);
        CHECK(w.needsHeader());
        for (int i = 0; i < 12; ++i) {
            CHECK(w.write(r, 1000 + i, err));
            CHECK(w.flush(err));
        }
    }
    // 12 lines, 3 to a file (297 bytes): before the fourth file the first one had to go.
    auto n = files();
    CHECK_EQ(n.size(), 3u);
    CHECK_EQ(n[0], std::string("telemetry-0000000001003-00.jsonl"));
    put(d + "/other.txt", std::string(5000, 'z'));
    {
        Writer w(d, 1000, 200);  // the same clock value as an existing file: another name, nothing is appended
        CHECK(w.write(r, 1000 + 9, err));
        CHECK(w.write(r, 1000 + 9, err));
    }
    n = files();
    CHECK_EQ(n.size(), 4u);  // one of the three was removed, one was added; other.txt is not ours
    CHECK_EQ(n.back(), std::string("telemetry-0000000001009-01.jsonl"));
    CHECK_EQ(n.front(), std::string("other.txt"));
    Writer bad("/proc/nowhere", 1000);
    CHECK(!bad.write(r, 1, err));
    CHECK(!err.empty());
    fs::remove_all(fs::path(d).parent_path());
}

}  // namespace

int main() {
    testSample();
    testUnits();
    testLogs();
    testWriter();
    return test::finish();
}
