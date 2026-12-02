// edgeagent-simapp core: configuration, fault scenarios (incl. the release-safety ownership
// rule) and HTTP request framing.

#include "check.hpp"
#include "simapp/config.hpp"
#include "simapp/http.hpp"
#include "simapp/scenario.hpp"

#include <sys/stat.h>

#include <string>

using namespace simapp;

namespace {

void configDefaultsAndOverrides() {
    const auto empty = parseConfig("");
    CHECK(empty.ok);
    CHECK_EQ(empty.config.interface, std::string("sim0"));
    CHECK_EQ(empty.config.listenPort, 8443);
    CHECK(empty.config.videoSource == VideoSource::Auto);

    const auto r = parseConfig(
        "# product config\n"
        "version = 2.0.1\n"
        "interface = lo   # host test\n"
        "listen_port=18443\n"
        "video_source = test\n"
        "workers = 3\n"
        "seed = 4000000000\n");
    CHECK(r.ok);
    CHECK_EQ(r.config.version, std::string("2.0.1"));
    CHECK_EQ(r.config.interface, std::string("lo"));
    CHECK_EQ(r.config.listenPort, 18443);
    CHECK(r.config.videoSource == VideoSource::Test);
    CHECK_EQ(r.config.workers, 3);
    CHECK_EQ(r.config.seed, 4000000000u);
}

void configErrors() {
    CHECK(!parseConfig("intreface = sim0\n").ok);  // typo: unknown key
    CHECK(!parseConfig("listen_port = 0\n").ok);
    CHECK(!parseConfig("listen_port = 70000\n").ok);
    CHECK(!parseConfig("workers = two\n").ok);
    CHECK(!parseConfig("video_source = usb\n").ok);
    CHECK(!parseConfig("just a line\n").ok);
    const auto r = parseConfig("version = 1\n\nfps = 0\n");
    CHECK(!r.ok);
    CHECK(r.error.find("line 3") != std::string::npos);
}

void scenarioParses() {
    const auto r = parseScenario(
        "# F13 cases\n"
        "crash stage=tls signal=abrt\n"
        "crash stage=network exit=7\n"
        "slow stage=network delay_ms=4000\n"
        "leak after_s=30 rate_mib_s=2 max_mib=300\n"
        "mislead after_s=20 area=video\n"
        "hang thread=net after_s=40\n");
    CHECK(r.ok);
    CHECK_EQ(r.faults.size(), static_cast<size_t>(6));
    CHECK(r.faults[0].kind == FaultKind::Crash);
    CHECK_EQ(r.faults[0].signal, std::string("abrt"));
    CHECK_EQ(r.faults[1].signal, std::string("exit"));
    CHECK_EQ(r.faults[1].exitCode, 7);
    CHECK_EQ(r.faults[2].delayMs, 4000);
    CHECK_EQ(r.faults[3].maxMib, 300);
    CHECK_EQ(r.faults[4].area, std::string("video"));
    CHECK_EQ(r.faults[5].thread, std::string("net"));
    CHECK_EQ(r.faults[5].text, std::string("hang thread=net after_s=40"));
    CHECK(parseScenario("").ok);
}

void scenarioRejects() {
    CHECK(!parseScenario("crash stage=boot signal=abrt\n").ok);  // no such stage
    CHECK(!parseScenario("crash stage=tls\n").ok);               // no signal
    CHECK(!parseScenario("crash stage=tls signal=term\n").ok);
    CHECK(!parseScenario("crash stage=tls exit=0\n").ok);
    CHECK(!parseScenario("slow stage=tls\n").ok);
    CHECK(!parseScenario("leak after_s=1 rate_mib_s=0 max_mib=10\n").ok);
    CHECK(!parseScenario("mislead after_s=1 area=gpu\n").ok);
    CHECK(!parseScenario("hang thread=init after_s=1\n").ok);
    CHECK(!parseScenario("reboot\n").ok);
    CHECK(!parseScenario("slow stage=tls delay_ms=10 extra=1\n").ok);
    CHECK(!parseScenario("slow stage=tls stage=net delay_ms=10\n").ok);
    // one bad line rejects the whole scenario: no partial injection
    const auto r = parseScenario("slow stage=tls delay_ms=10\nbogus\n");
    CHECK(!r.ok);
    CHECK(r.faults.empty());
}

void scenarioOwnership() {
    std::string why;
    CHECK(scenarioFileTrusted(0, S_IFREG | 0640, 0, why));
    CHECK(scenarioFileTrusted(0, S_IFREG | 0600, 0, why));
    CHECK(!scenarioFileTrusted(1000, S_IFREG | 0600, 0, why));  // not root
    CHECK(why.find("uid 1000") != std::string::npos);
    CHECK(!scenarioFileTrusted(0, S_IFREG | 0660, 0, why));  // group-writable
    CHECK(!scenarioFileTrusted(0, S_IFREG | 0602, 0, why));  // world-writable
    CHECK(!scenarioFileTrusted(0, S_IFDIR | 0750, 0, why));
    CHECK(scenarioFileTrusted(1000, S_IFREG | 0600, 1000, why));  // test mode: own uid

    // a missing file is a normal run
    const auto none = loadScenario("/nonexistent/simapp-scenario.conf", 0);
    CHECK(none.ok);
    CHECK(none.faults.empty());
}

void httpFraming() {
    std::string buf = "POST /register HTTP/1.1\r\nHost: x\r\nContent-Length: 4\r\n\r\nabcdGET /status HTTP/1.1\r\n\r\n";
    http::Request req;
    CHECK(http::take(buf, req) == http::Parse::Ok);
    CHECK_EQ(req.method, std::string("POST"));
    CHECK_EQ(req.path, std::string("/register"));
    CHECK_EQ(req.body, std::string("abcd"));
    CHECK(http::take(buf, req) == http::Parse::Ok);
    CHECK_EQ(req.path, std::string("/status"));
    CHECK(buf.empty());

    std::string partial = "POST /data HTTP/1.1\r\ncontent-length: 10\r\n\r\n12345";
    CHECK(http::take(partial, req) == http::Parse::Incomplete);
    partial += "67890";
    CHECK(http::take(partial, req) == http::Parse::Ok);
    CHECK_EQ(req.body, std::string("1234567890"));

    std::string bad = "HELLO\r\n\r\n";
    CHECK(http::take(bad, req) == http::Parse::Bad);
    std::string huge = "POST /data HTTP/1.1\r\nContent-Length: 999999999\r\n\r\n";
    CHECK(http::take(huge, req) == http::Parse::Bad);
    std::string noEnd(20000, 'a');
    CHECK(http::take(noEnd, req) == http::Parse::Bad);

    const std::string resp = http::response(200, "{}");
    CHECK(resp.rfind("HTTP/1.1 200 OK\r\n", 0) == 0);
    CHECK(resp.find("Content-Length: 2\r\n") != std::string::npos);
}

}  // namespace

int main() {
    configDefaultsAndOverrides();
    configErrors();
    scenarioParses();
    scenarioRejects();
    scenarioOwnership();
    httpFraming();
    return edgeagent::test::finish();
}
