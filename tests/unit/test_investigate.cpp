// C1 investigation: probes, app config, candidates, rule assessment, grounding of a model
// assessment, the report facts, the app and connection anomaly detectors, SHA-256.

#include "check.hpp"
#include "edgeagent/investigate/appconf.hpp"
#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/investigate/applog.hpp"
#include "edgeagent/investigate/assess.hpp"
#include "edgeagent/investigate/connwatch.hpp"
#include "edgeagent/investigate/probes.hpp"
#include "edgeagent/investigate/sha256.hpp"
#include "edgeagent/scheduler/investigation_runner.hpp"
#include "pcap_writer.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

using namespace edgeagent;
using namespace edgeagent::investigate;

namespace {

std::string tmpdir() {
    char t[] = "/tmp/test-investigate-XXXXXX";
    return mkdtemp(t);
}

void put(const std::string& path, const std::string& content) {
    const auto slash = path.rfind('/');
    std::string dir;
    for (size_t i = 1; i <= slash; ++i)
        if (path[i] == '/' || i == slash) {
            dir = path.substr(0, i);
            mkdir(dir.c_str(), 0755);
        }
    std::ofstream(path) << content;
}

Json obs(const std::string& id, const std::string& tool, Json data, Json args = Json::object()) {
    return Json::object()
        .set("evidence_id", Json::string(id))
        .set("tool", Json::string(tool))
        .set("arguments", std::move(args))
        .set("status", Json::string("ok"))
        .set("data", std::move(data));
}

Json probe(const std::string& status, const std::string& finding = "") {
    Json f = Json::array();
    if (!finding.empty()) f.push(Json::string(finding));
    return Json::object().set("status", Json::string(status)).set("findings", std::move(f));
}

Json dev(const std::string& kind, const std::string& tmpl, const std::string& level = "", const std::string& key = "") {
    Json d = Json::object().set("kind", Json::string(kind)).set("template", Json::string(tmpl));
    if (!level.empty()) d.set("level", Json::string(level));
    if (!key.empty()) d.set("key", Json::string(key));
    return d;
}

Json logObs(const std::string& id, std::vector<Json> devs, int reached = 30, const std::string& last = "") {
    Json ds = Json::array();
    for (auto& d : devs) ds.push(std::move(d));
    Json spine = Json::object().set("steps", Json::integer(30)).set("reached", Json::integer(reached));
    if (!last.empty()) spine.set("last_reached", Json::string(last)).set("last_reached_ms", Json::integer(400));
    Json check = Json::object().set("verdict", Json::string("deviates")).set("spine", std::move(spine)).set("deviations", std::move(ds));
    return obs(id, "get_app_log_deviation",
               Json::object().set("run_pid", Json::integer(812)).set("run_start_boot_ms", Json::integer(12000)).set("check", std::move(check)));
}

Json event(const std::string& type = "app_anomaly") {
    return Json::object().set("type", Json::string(type)).set("resource_id", Json::string("edgeagent-simapp.service"));
}

// A copy: CHECK_EQ keeps a reference, which must not point into a temporary.
std::string sv(const Json& j, const char* k) {
    const std::string* v = j.findString(k);
    return v ? *v : std::string();
}

Json arr(std::vector<Json> v) {
    Json a = Json::array();
    for (auto& x : v) a.push(std::move(x));
    return a;
}

std::string pick(const Json& observations) {
    const Json c = categoryCandidates(event(), observations);
    const Json r = ruleAssessment(event(), c, observations);
    return *r.findString("category") + "/" + *r.findString("side");
}

bool offered(const Json& cands, const std::string& cat) {
    for (const Json& c : cands.items())
        if (*c.findString("category") == cat) return true;
    return false;
}

void testSha256() {
    CHECK_EQ(sha256Hex(""), std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    CHECK_EQ(sha256Hex("abc"), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    CHECK_EQ(sha256Hex(std::string(1000, 'a')).substr(0, 16), std::string("41edece42d63e8d9"));
}

void testAreas() {
    auto has = [](const std::string& t, const char* a) {
        const auto v = areasOf(t);
        return std::find(v.begin(), v.end(), a) != v.end();
    };
    CHECK(has("ERROR code=E045 - network not ready after <n> ms: sim<n> has no carrier", "network"));
    CHECK(has("ERROR code=E066 - certificate expired", "time"));
    CHECK(has("ERROR code=E066 - certificate expired", "network"));
    CHECK(has("WARN code=W031 - camera missing, test pattern used", "video"));
    CHECK(has("ERROR code=E025 - low space on the data volume", "storage"));
    CHECK(has("rss_kib", "memory"));
    CHECK(areasOf("INFO code=I090 - ready").empty());
    // the app's interface, from apps.d: "sim<n> is down" (the template) is about the network
    CHECK(areasOf("WARN [init] simapp.init code=W041 - sim<n> is down, retry <n>").empty());
    addAreaWord("network", "sim0");
    CHECK(areasOf("WARN [init] simapp.init code=W041 - sim<n> is down, retry <n>") == std::vector<std::string>{"network"});
    CHECK(areasOf("WARN [init] simapp.init code=W041 - sim0 is down, retry 1") == std::vector<std::string>{"network"});
    CHECK(areasOf("INFO [main] simapp.main code=I000 - starting").empty());  // "simapp" is not "sim"
    // the app's storage path, from apps.d
    const std::string e025 = "ERROR [init] simapp.init code=E025 - only <n> MiB free on /var/lib/edgeagent-simapp/data (need <n>)";
    addAreaPhrase("storage", "/");  // too short: ignored
    addAreaPhrase("storage", "/var/lib/edgeagent-simapp");
    const auto st = areasOf(e025);
    CHECK(std::find(st.begin(), st.end(), "storage") != st.end());
    CHECK(areasOf("INFO [main] simapp.main code=I000 - starting").empty());
    // a deviation's area: a value by its key, a stopped step by the step before it too
    CHECK(deviationAreas(dev("rate_out_of_range", "heartbeat uptime_s=<n> fps=<n> rss_kib=<n>", "", "rss_kib")) ==
          std::vector<std::string>{"memory"});
    Json stop = Json::object().set("kind", Json::string("spine_stopped")).set("after", Json::string("I060 tls stage: loading certificate")).set("template", Json::string("I069 ok"));
    CHECK(!deviationAreas(stop).empty());
    CHECK(deviationAreas(dev("novel", "[supervisor] Main process exited, code=killed")).empty());
}

void testProbes() {
    const std::string d = tmpdir();
    ProbeEnv env;
    env.sysRoot = d + "/sys";
    env.procRoot = d + "/proc";
    env.devRoot = d + "/dev";
    env.runRoot = d + "/run";
    env.addresses = [](const std::string& i) { return i == "sim0" ? std::vector<std::string>{"10.99.0.2"} : std::vector<std::string>{}; };
    put(env.sysRoot + "/class/net/sim0/operstate", "unknown\n");
    put(env.sysRoot + "/class/net/sim0/flags", "0x1083\n");
    put(env.sysRoot + "/class/net/sim0/carrier", "1\n");
    put(env.sysRoot + "/class/net/sim0/statistics/rx_errors", "0\n");
    put(env.sysRoot + "/class/net/eth9/operstate", "down\n");
    put(env.sysRoot + "/class/net/eth9/flags", "0x1002\n");
    put(env.procRoot + "/net/tcp",
        "  sl  local_address rem_address   st\n   0: 00000000:20FB 00000000:0000 0A 00000000:00000000 00:00000000 00000000   997        0 1234\n"
        "   1: 0100007F:1F90 0100007F:9C40 01 0\n");
    put(env.procRoot + "/net/route", "Iface\tDestination\tGateway\tFlags\neth0\t00000000\t0100A8C0\t0003\n");
    Json n = probeNetwork(env, "sim0", {8443});
    CHECK_EQ(*n.findString("status"), std::string("normal"));
    CHECK_EQ(*n.findString("default_route_interface"), std::string("eth0"));
    n = probeNetwork(env, "sim0", {8443, 8080});  // 8080 is only in an established connection
    CHECK_EQ(*n.findString("status"), std::string("normal"));  // the application's state, not the network's
    CHECK(n.dump().find("nothing listens on TCP port 8080") != std::string::npos);
    // The listener's uid; a port held by another user than the application's is abnormal.
    CHECK(n.dump().find("\"listener_uid\":997") != std::string::npos);
    CHECK_EQ(sv(probeNetwork(env, "sim0", {8443}, 997), "status"), std::string("normal"));
    n = probeNetwork(env, "sim0", {8443}, 1000);
    CHECK_EQ(sv(n, "status"), std::string("abnormal"));
    CHECK(n.dump().find("\"held_by_other\":true") != std::string::npos);
    CHECK(n.dump().find("held by uid 997") != std::string::npos);
    CHECK_EQ(sv(probeNetwork(env, "eth9", {}), "status"), std::string("abnormal"));
    n = probeNetwork(env, "nope0", {});
    CHECK(n.dump().find("does not exist") != std::string::npos);

    Json s = probeStorage(env, {d, d + "/missing"});
    CHECK_EQ(*s.findString("status"), std::string("abnormal"));
    CHECK(s.dump().find("missing does not exist") != std::string::npos);

    // Read-only is the file system's own state (mountinfo super options), not agentd's sandboxed
    // view: ProtectSystem=strict binds / read-only in agentd's namespace (C1 held-out, 2026-12-04).
    put(env.procRoot + "/self/mountinfo",
        "339 112 259:1 / / ro,nosuid,relatime shared:138 master:1 - ext4 /dev/nvme0n1p1 rw\n"
        "430 339 259:1 /var/lib/edgeagent /var/lib/edgeagent rw,nosuid,relatime shared:366 master:1 - ext4 "
        "/dev/nvme0n1p1 rw\n");
    s = probeStorage(env, {d});
    CHECK_EQ(*s.findString("status"), std::string("normal"));
    CHECK(s.dump().find("\"read_only\":false") != std::string::npos);
    CHECK(s.dump().find("\"mount\":\"/\"") != std::string::npos);
    put(env.procRoot + "/self/mountinfo",
        "339 112 259:1 / / rw,relatime shared:138 - ext4 /dev/nvme0n1p1 ro,errors=remount-ro\n");
    s = probeStorage(env, {d});
    CHECK_EQ(*s.findString("status"), std::string("abnormal"));
    CHECK(s.dump().find("is on a read-only file system") != std::string::npos);
    put(env.procRoot + "/self/mountinfo",  // a mount point with a space, escaped as \040
        "339 112 259:1 / / rw shared:1 - ext4 /dev/a rw\n"
        "340 339 259:2 / " + d + "\\040x ro shared:2 - ext4 /dev/b ro\n");
    s = probeStorage(env, {d});
    CHECK_EQ(*s.findString("status"), std::string("normal"));  // "d x" is not d
    // A mount below a configured path is checked too: the app writes there (C1's B2 put a full
    // tmpfs on the data directory below the configured storage path, which the probe did not see).
    const std::string sub = d + "/data";
    mkdir(sub.c_str(), 0755);
    put(env.procRoot + "/self/mountinfo",
        "339 112 259:1 / / ro shared:1 - ext4 /dev/a rw\n"
        "166 339 0:48 / " + sub + " ro,relatime shared:301 - tmpfs tmpfs ro,size=1024k\n"
        "167 339 0:49 / " + d + "x rw shared:302 - tmpfs tmpfs ro\n");  // a sibling, not below d
    s = probeStorage(env, {d});
    CHECK_EQ(*s.findString("status"), std::string("abnormal"));
    CHECK(s.dump().find(sub + " is on a read-only file system") != std::string::npos);
    CHECK(s.dump().find(d + " is on a read-only") == std::string::npos);
    CHECK(s.dump().find(d + "x") == std::string::npos);

    CHECK_EQ(sv(probeVideo(env, ""), "status"), std::string("abnormal"));  // no video device
    put(env.sysRoot + "/class/video4linux/video0/name", "vi-output, imx219 7-0010\n");
    put(env.devRoot + "/video0", "");
    put(env.sysRoot + "/bus/i2c/devices/7-0010/name", "imx219\n");
    Json v = probeVideo(env, "7-0010");
    CHECK_EQ(*v.findString("status"), std::string("abnormal"));  // no driver bound
    CHECK(v.dump().find("no driver bound") != std::string::npos);
    mkdir((env.sysRoot + "/bus/i2c/devices/7-0010/driver").c_str(), 0755);
    CHECK_EQ(sv(probeVideo(env, "7-0010"), "status"), std::string("normal"));

    env.wallClockS = [] { return int64_t{1800000000}; };
    env.kernelClockSynced = [] { return 0; };
    put(env.sysRoot + "/class/rtc/rtc0/since_epoch", "1800000010\n");
    Json t = probeTime(env, 1700000000);
    CHECK_EQ(*t.findString("status"), std::string("abnormal"));  // not synchronised
    put(env.runRoot + "/systemd/timesync/synchronized", "");
    CHECK_EQ(sv(probeTime(env, 1700000000), "status"), std::string("normal"));
    CHECK_EQ(sv(probeTime(env, 1900000000), "status"), std::string("abnormal"));  // before the build
    put(env.sysRoot + "/class/rtc/rtc0/since_epoch", "1799990000\n");
    CHECK(probeTime(env, 1700000000).dump().find("differ by") != std::string::npos);
    std::system(("rm -rf " + d).c_str());
}

void testAppConfig() {
    AppConfig c;
    std::string err;
    CHECK(parseAppConfig("unit = edgeagent-simapp.service\ninterface = sim0  # dummy\nports = 8443, 9000\n"
                         "storage = /var/lib/edgeagent-simapp\ncamera_i2c = 7-0010\n",
                         c, err));
    CHECK_EQ(c.baseline, std::string("/var/lib/edgeagent/baselines/edgeagent-simapp.service.json"));
    CHECK_EQ(c.ports.size(), size_t{2});
    CHECK_EQ(c.storage.front(), std::string("/"));
    CHECK(c.video);
    AppConfig b;
    CHECK(!parseAppConfig("unit = x.service\nport = 1\n", b, err));  // typo: unknown key
    CHECK(!parseAppConfig("unit = x.service\nports = 70000\n", b, err));
    AppConfig fresh;
    CHECK(!parseAppConfig("interface = sim0\n", fresh, err));  // no unit
    CHECK(!parseAppConfig("unit = a.service\nbaseline = rel/path\n", b, err));
    AppConfig h;
    CHECK(parseAppConfig("unit = a.service\nhigh_only = rss_kib, heap_kib\n", h, err));
    CHECK_EQ(h.highOnly.size(), size_t{2});
    CHECK_EQ(h.highOnly[1], std::string("heap_kib"));
    AppConfig h2;
    CHECK(!parseAppConfig("unit = a.service\nhigh_only = rss kib\n", h2, err));  // not a key
}

// The scenarios of the pre-registration, as the evidence agentd would gather for them.
void testCandidatesAndRule() {
    const Json netOk = obs("e3", "probe_network", probe("normal"));
    const Json timeOk = obs("e4", "probe_time", probe("normal"));
    // A1: killed at the tls stage
    Json a1 = arr({logObs("e1", {Json::object().set("kind", Json::string("spine_stopped")).set("after", Json::string("I060 tls stage: loading certificate")).set("template", Json::string("I069 certificate ok")),
                                dev("novel", "[supervisor] edgeagent-simapp.service: Main process exited, code=killed, status=<n>/ABRT", "error")},
                          12, "I060 tls stage"),
                   obs("e2", "get_service_status", Json::object().set("service_id", Json::string("edgeagent-simapp.service")).set("active_state", Json::string("failed")).set("result", Json::string("signal"))),
                   netOk, timeOk});
    CHECK_EQ(pick(a1), std::string("app_crash/local_app"));
    // A2: hung thread, watchdog
    Json a2 = arr({logObs("e1", {dev("novel", "WARN code=H190 - thread video stalled for <n> s", "warn"),
                                dev("novel", "[supervisor] edgeagent-simapp.service: Watchdog timeout (limit 30s)!", "error"),
                                dev("novel", "[supervisor] edgeagent-simapp.service: Main process exited, code=killed, status=<n>/ABRT", "error")}),
                   obs("e2", "get_service_status", Json::object().set("result", Json::string("watchdog"))),
                   obs("e3", "probe_video", probe("normal"))});
    CHECK_EQ(pick(a2), std::string("app_hang/local_app"));
    CHECK(!offered(categoryCandidates(event(), a2), "misleading_log"));
    // A2 before the watchdog acts: the app's own line (board wording, 2026-12-04)
    Json a2early = arr({logObs("e1", {dev("novel", "ERROR [health] simapp.health code=H190 - thread video has not responded for <n> s", "error")}),
                        obs("e3", "probe_video", probe("normal"))});
    CHECK_EQ(pick(a2early), std::string("app_hang/local_app"));
    // A3: leak
    Json a3 = arr({logObs("e1", {dev("rate_out_of_range", "INFO code=H100 - heartbeat uptime_s=<n> fps=<n> rss_kib=<n>", "", "rss_kib")})});
    CHECK_EQ(pick(a3), std::string("resource_pressure/local_app"));
    // a resident size below its normal range is not pressure
    Json low = dev("value_out_of_range", "INFO code=H100 - heartbeat rss_kib=<n>", "", "rss_kib");
    low.set("worst", Json::integer(20596)).set("baseline", arr({Json::integer(23720), Json::integer(23892)}));
    CHECK_EQ(pick(arr({logObs("e1", {low})})), std::string("app_degraded/local_app"));
    // A4: the log says the network is down; it is not
    Json a4 = arr({logObs("e1", {dev("novel", "ERROR [simapp.net] code=N145 - upstream connection lost (errno <n>, No route to host)", "error")}), netOk, timeOk});
    CHECK_EQ(pick(a4), std::string("misleading_log/local_app"));
    // A true application error about the same area is not "misleading": the certificate really expired.
    Json own = arr({logObs("e1", {dev("novel", "ERROR code=E066 - certificate expired at <n> (subject CN=lb)", "error")}), netOk, timeOk});
    CHECK(!offered(categoryCandidates(event(), own), "misleading_log"));
    // A5: a slow init stage
    Json a5 = arr({logObs("e1", {Json::object().set("kind", Json::string("spine_slow")).set("from", Json::string("I040 waiting for an address on sim<n>")).set("to", Json::string("I049 sim<n> up")).set("took_ms", Json::integer(3300)).set("baseline_max_ms", Json::integer(400))}),
                   netOk, timeOk});
    CHECK_EQ(pick(a5), std::string("app_degraded/local_app"));
    // B1: the interface is down; the app stops at the network stage and exits
    Json b1 = arr({logObs("e1", {dev("novel", "ERROR code=E045 - network not ready after <n> ms: sim<n> is down", "error"),
                                Json::object().set("kind", Json::string("spine_stopped")).set("after", Json::string("I040 waiting for sim<n>")).set("template", Json::string("I049 sim<n> up"))}),
                   obs("e3", "probe_network", probe("abnormal", "interface sim0 is administratively down")), timeOk});
    CHECK_EQ(pick(b1), std::string("network_environment/local_system"));
    // B2: the volume is full
    Json b2 = arr({logObs("e1", {dev("novel", "ERROR code=E025 - low space on the data volume: <n> MiB free", "error")}),
                   obs("e3", "probe_storage", probe("abnormal", "/var/lib/edgeagent-simapp has 3 MiB free"))});
    CHECK_EQ(pick(b2), std::string("storage/local_system"));
    // B3: the camera's driver is not bound
    Json b3 = arr({logObs("e1", {dev("novel", "WARN code=W031 - camera missing, test pattern used", "warn")}),
                   obs("e3", "probe_video", probe("abnormal", "camera I2C device 7-0010 has no driver bound"))});
    CHECK_EQ(pick(b3), std::string("video_device/local_system"));
    // B4: the clock is past the certificate; the network is fine
    Json b4 = arr({logObs("e1", {dev("novel", "ERROR code=E066 - certificate expired", "error")}), netOk,
                   obs("e4", "probe_time", probe("abnormal", "the system clock is not synchronised"))});
    CHECK_EQ(pick(b4), std::string("clock/environment"));
    CHECK(!offered(categoryCandidates(event(), b4), "misleading_log"));
    // C1: the peer kept using a connection this host no longer knew
    Json trace = Json::object().set("time_base", Json::string("boot")).set("findings", arr({Json::object()
        .set("kind", Json::string("stale_connection_reset")).set("peer", Json::string("10.0.0.5")).set("peer_port", Json::integer(40000))
        .set("stale_first_s", Json::number(9.5, 3)).set("stale_segments", Json::integer(3)).set("reset_s", Json::number(9.5, 3))
        .set("reconnect", Json::object().set("syn_s", Json::number(10.1, 3)).set("after_reset_s", Json::number(0.6, 3)))}));
    Json c1 = arr({obs("e1", "get_connection_timeline", trace), netOk});
    Json cand = categoryCandidates(event("peer_connection_anomaly"), c1);
    CHECK_EQ(sv(ruleAssessment(event(), cand, c1), "category"), std::string("peer_behaviour"));
    CHECK_EQ(sv(ruleAssessment(event(), cand, c1), "side"), std::string("peer"));
    // an app_anomaly of a run that began after that reset (another fault earlier in the boot): the
    // old finding is not evidence about this run (B4 after C1 in the board rehearsal)
    Json appEv = event();
    appEv.set("data", Json::object().set("run_start_boot_ms", Json::integer(300000)));
    CHECK(!offered(categoryCandidates(appEv, c1), "peer_behaviour"));
    appEv.set("data", Json::object().set("run_start_boot_ms", Json::integer(5000)));
    CHECK(offered(categoryCandidates(appEv, c1), "peer_behaviour"));
    // no evidence of anything
    CHECK_EQ(pick(arr({logObs("e1", {})})), std::string("unknown/unknown"));
    // the rule's ruled_out cites normal probes only, never the chosen area
    const Json rb4 = ruleAssessment(event(), categoryCandidates(event(), b4), b4);
    CHECK(rb4.find("ruled_out")->dump().find("\"e3\"") != std::string::npos);
    CHECK(rb4.find("ruled_out")->dump().find("\"e4\"") == std::string::npos);
}

Json goodB4() {
    return Json::object()
        .set("category", Json::string("clock"))
        .set("side", Json::string("environment"))
        .set("most_likely_cause", Json::object().set("text", Json::string("The clock is not synchronised, so the certificate (E066) looks expired.")).set("evidence_ids", arr({Json::string("e4"), Json::string("e1")})))
        .set("ruled_out", arr({Json::object().set("cause", Json::string("a network problem")).set("evidence_ids", arr({Json::string("e3")}))}))
        .set("reproduce", Json::string("Set the clock past the certificate's end date with NTP off and start the service."))
        .set("next_checks", arr({Json::string("Check timesyncd and the RTC battery")}))
        .set("confidence", Json::string("high"));
}

void testCheckAssessment() {
    Json b4 = arr({logObs("e1", {dev("novel", "ERROR code=E066 - certificate expired", "error")}),
                   obs("e3", "probe_network", probe("normal")),
                   obs("e4", "probe_time", probe("abnormal", "the system clock is not synchronised"))});
    const Json cands = categoryCandidates(event(), b4);
    auto check = [&](const Json& a) { return checkAssessment(a, cands, b4); };
    CHECK(check(goodB4()).ok);
    {
        // the worker's fixed ruled_out text (chosen per normal probe, ai_worker/planner.py) is accepted
        Json fixed = goodB4();
        fixed.set("ruled_out", arr({Json::object().set("cause", Json::string("network: probe_network found it normal"))
                                        .set("evidence_ids", arr({Json::string("e3")}))}));
        CHECK(check(fixed).ok);
    }
    Json a = goodB4();
    a.set("category", Json::string("peer_behaviour"));
    CHECK(!check(a).ok);  // not offered
    a = goodB4();
    a.set("side", Json::string("peer"));
    CHECK(!check(a).ok);  // does not fit the category
    a = goodB4();
    a.set("most_likely_cause", Json::object().set("text", Json::string("clock")).set("evidence_ids", arr({Json::string("e9")})));
    CHECK(!check(a).ok);  // id does not exist
    a = goodB4();
    a.set("most_likely_cause", Json::object().set("text", Json::string("clock")).set("evidence_ids", arr({Json::string("e3")})));
    CHECK(!check(a).ok);  // does not cite the evidence that supports "clock"
    a = goodB4();
    a.set("ruled_out", arr({Json::object().set("cause", Json::string("a clock problem")).set("evidence_ids", arr({Json::string("e4")}))}));
    CHECK(!check(a).ok);  // the time probe was abnormal: it cannot rule the clock out
    a = goodB4();
    a.set("ruled_out", arr({Json::object().set("cause", Json::string("a storage problem")).set("evidence_ids", arr({Json::string("e3")}))}));
    CHECK(!check(a).ok);  // a network probe cannot rule storage out
    a = goodB4();
    a.set("most_likely_cause", Json::object().set("text", Json::string("E067 says the certificate is not yet valid")).set("evidence_ids", arr({Json::string("e4"), Json::string("e1")})));
    const auto r = check(a);
    CHECK(!r.ok);  // E067 is not in the evidence
    CHECK(r.reason.find("E067") != std::string::npos);
    a = goodB4();
    a.set("next_checks", arr({Json::string("Restart nvargus-daemon.service")}));
    CHECK(!check(a).ok);  // a unit the evidence never shows
    CHECK(!check(Json::object().set("category", Json::string("clock"))).ok);  // shape
    // Untrusted shapes: every field replaced by each wrong type is refused, never a crash.
    const Json wrong[] = {Json(), Json::integer(7), Json::string(""), Json::array(), Json::object(),
                          arr({Json::integer(1)}), Json::string(std::string(400, 'x'))};
    size_t refused = 0, tried = 0;
    const Json good = goodB4();
    for (const auto& m : good.members()) {
        for (const Json& w : wrong) {
            Json a2 = goodB4();
            a2.set(m.first, w);
            ++tried;
            if (!check(a2).ok) ++refused;
        }
        for (const char* inner : {"text", "evidence_ids"}) {
            if (m.first != "most_likely_cause") continue;
            for (const Json& w : wrong) {
                Json c = *good.find("most_likely_cause");
                c.set(inner, w);
                Json a2 = goodB4();
                a2.set("most_likely_cause", c);
                ++tried;
                if (!check(a2).ok) ++refused;
            }
        }
    }
    // ruled_out and next_checks may legitimately be empty lists; everything else must be refused
    CHECK(refused >= tried - 2);
    CHECK(!check(Json::array()).ok);
    CHECK(!check(Json::string("x")).ok);
}

void testFacts() {
    Json o = arr({logObs("e1", {Json::object().set("kind", Json::string("spine_stopped")).set("after", Json::string("I060 tls")).set("template", Json::string("I069")).set("first_ms", Json::integer(500))}, 12, "I060 tls"),
                  obs("e2", "get_service_status", Json::object().set("service_id", Json::string("edgeagent-simapp.service")).set("active_state", Json::string("failed")).set("result", Json::string("signal"))),
                  obs("e3", "probe_network", probe("abnormal", "interface sim0 has no carrier"))});
    const Json f = rdFacts(event(), o);
    const std::string s = *f.findString("summary");
    CHECK(s.find("init reached 12 of 30 steps") != std::string::npos);
    CHECK(s.find("failed (result signal)") != std::string::npos);
    CHECK(s.find("probes found problems: network") != std::string::npos);
    const auto& tl = f.find("timeline")->items();
    CHECK(tl.size() >= 4);
    CHECK_EQ(tl[0].find("t_boot_ms")->asInt(), int64_t{12000});  // run start first; untimed entries last
    CHECK(tl.back().find("t_boot_ms")->isNull());
    CHECK(f.find("probes")->find("network") != nullptr);
    const Json c = compactEvidence(event(), o);
    CHECK_EQ(c.items().size(), size_t{3});
    CHECK(c.dump().find("untrusted_log_deviations") != std::string::npos);
}

std::string journalLine(int pid, int64_t ms, const std::string& msg, int n) {
    Json j = Json::object();
    j.set("__CURSOR", Json::string("c" + std::to_string(n)));
    j.set("__MONOTONIC_TIMESTAMP", Json::string(std::to_string(ms * 1000)));
    j.set("_PID", Json::string(std::to_string(pid)));
    j.set("MESSAGE", Json::string(msg));
    return j.dump() + "\n";
}

void testAppLogAndDetector() {
    // Four normal runs and one that stops after the second step.
    std::string text;
    int n = 0;
    for (int r = 0; r < 4; ++r) {
        const int pid = 100 + r;
        const int64_t t0 = 10000 * (r + 1);
        text += journalLine(1, t0, "Starting edgeagent-simapp.service...", ++n);
        text += journalLine(pid, t0 + 10, "INFO code=I010 - config", ++n);
        text += journalLine(pid, t0 + 50 + r, "INFO code=I040 - network", ++n);
        text += journalLine(pid, t0 + 90 + r, "INFO code=I090 - ready", ++n);
        text += journalLine(pid, t0 + 2000, "INFO code=S900 - shutdown complete", ++n);
    }
    AppLog log("edgeagent-simapp.service");
    log.ingest(text);
    auto runs = log.runs();
    CHECK_EQ(runs.size(), size_t{4});
    const auto learned = logbase::learn(runs);
    CHECK(learned.ok);
    std::string more = journalLine(1, 60000, "Starting edgeagent-simapp.service...", ++n);
    more += journalLine(200, 60010, "INFO code=I010 - config", ++n);
    more += journalLine(200, 60050, "ERROR code=E045 - network not ready", ++n);
    more += journalLine(1, 60100, "edgeagent-simapp.service: Main process exited, code=exited, status=3/NOTIMPLEMENTED", ++n);
    log.ingest(more);
    runs = log.runs();
    CHECK_EQ(runs.size(), size_t{5});
    const Json d = appLogDeviation(runs, learned.baseline, 200, 0, "/nonexistent-proc");
    CHECK(d.find("run_finished")->asBool());
    CHECK_EQ(d.find("run_start_boot_ms")->asInt(), int64_t{60000});
    CHECK(d.find("check")->dump().find("E045") != std::string::npos);
    CHECK(!d.find("lines")->items().empty());

    AppAnomalyDetector det;
    const Json check = *d.find("check");
    const Json ev = det.feed("edgeagent-simapp.service", runs.back(), true, check);
    CHECK(!ev.isNull());
    CHECK_EQ(*ev.findString("type"), std::string("app_anomaly"));
    CHECK_EQ(ev.find("data")->find("run_pid")->asInt(), int64_t{200});
    CHECK(det.feed("edgeagent-simapp.service", runs.back(), true, check).isNull());  // same deviations: once
    // agentd restarted in the same boot: a detector loaded with the saved state does not raise them again.
    const Json saved = parseJson(det.state().dump()).value;
    AppAnomalyDetector restarted;
    restarted.load(saved);
    CHECK(restarted.feed("edgeagent-simapp.service", runs.back(), true, check).isNull());
    AppAnomalyDetector fresh;
    fresh.load(Json::object().set("runs", arr({Json::string("garbage")})));  // ignored
    CHECK(!fresh.feed("edgeagent-simapp.service", runs.back(), true, check).isNull());
    CHECK(det.feed("x.service", runs[0], true, logbase::check(learned.baseline, runs[0])).isNull());  // normal run
}

// 2026-12-25: a unit that runs another program than its baseline's is reported once.
void testProgramWatch() {
    BaselineFile b;
    b.ok = true;
    b.binaryPath = "/usr/bin/app";
    b.binarySha256 = "aaa";
    ProgramWatch w;
    CHECK(w.feed("app.service", b, "/usr/bin/app", "aaa").isNull());
    CHECK(!w.pending());
    CHECK(w.feed("app.service", b, "/bin/sh", "bbb").isNull());  // seen once: an update may be under way
    CHECK(w.pending());
    CHECK(w.feed("app.service", b, "/bin/sh", "").isNull());  // unreadable: neither confirms nor clears
    const Json ev = w.feed("app.service", b, "/bin/sh", "bbb");
    CHECK(!ev.isNull());
    CHECK(!w.pending());
    CHECK_EQ(*ev.findString("type"), std::string("app_anomaly"));
    CHECK_EQ(*ev.findString("resource_id"), std::string("app.service"));
    CHECK_EQ(*ev.find("data")->find("program_changed")->findString("what"), std::string("path"));
    CHECK(w.feed("app.service", b, "/bin/sh", "bbb").isNull());  // once
    ProgramWatch restarted;  // agentd restarted, or the board rebooted
    restarted.load(w.reported());
    CHECK(restarted.feed("app.service", b, "/bin/sh", "bbb").isNull());
    CHECK(restarted.feed("app.service", b, "/bin/sh", "bbb").isNull());
    // A partly written update: two different contents, then the final one twice.
    ProgramWatch u;
    CHECK(u.feed("app.service", b, "/usr/bin/app", "c1").isNull());
    CHECK(u.feed("app.service", b, "/usr/bin/app", "c2").isNull());
    const Json up = u.feed("app.service", b, "/usr/bin/app", "c2");
    CHECK(!up.isNull());
    CHECK_EQ(*up.find("data")->find("program_changed")->findString("what"), std::string("content"));
    // Back to the baseline's program: armed again.
    CHECK(w.feed("app.service", b, "/usr/bin/app", "aaa").isNull());
    CHECK(w.reported().empty());
    CHECK(w.feed("app.service", b, "/bin/sh", "bbb").isNull());
    CHECK(!w.feed("app.service", b, "/bin/sh", "bbb").isNull());
    // The report's summary says it first, also when the log shows nothing.
    const std::string sum = *rdFacts(ev, Json::array()).findString("summary");
    CHECK(sum.find("/bin/sh") != std::string::npos && sum.find("/usr/bin/app") != std::string::npos);
    CHECK(sum.find("not watched until") != std::string::npos);
}

// 2026-12-20: after a restart, a run older than the first poll's window (the newest 15000
// entries) was seen without its start. The log is now read from the start of the boot in chunks,
// and is caught up only when a poll comes back short.
void testAppLogChunkedPoll(const std::string& fakeJournalctl) {
    if (fakeJournalctl.empty()) return;
    char dir[] = "/tmp/ea-chunk-XXXXXX";
    if (!mkdtemp(dir)) return;
    const std::string path = std::string(dir) + "/journal.json";
    {
        std::ofstream f(path);
        int n = 0;
        f << journalLine(1, 1000, "Starting app...", ++n);
        f << journalLine(500, 1100, "INFO init code=I010 - start", ++n);
        for (int i = 0; i < 12000; ++i) f << journalLine(500, 2000 + i * 10, "INFO code=H100 - heartbeat n=" + std::to_string(i), ++n);
    }
    setenv("FAKE_JOURNAL_JSON", path.c_str(), 1);
    AppLog log("x.service", fakeJournalctl);
    std::string err;
    int polls = 0;
    while (!log.caughtUp() && polls < 10) {
        CHECK(log.poll(ipc::monotonicMs() + 10000, err));
        ++polls;
    }
    CHECK_EQ(polls, 3);  // 12002 entries: 5000 + 5000 + 2002
    const auto runs = log.runs();
    CHECK(!runs.empty());
    if (!runs.empty()) {
        CHECK_EQ(runs.back().entries.front().message, std::string("Starting app..."));  // the run keeps its start
        CHECK_EQ(runs.back().pid, 500);
    }
    CHECK(log.poll(ipc::monotonicMs() + 10000, err));  // nothing new: still caught up
    CHECK(log.caughtUp());
    AppLog once("x.service", fakeJournalctl);
    CHECK(once.pollAll(ipc::monotonicMs() + 30000, err));
    const auto onceRuns = once.runs();
    CHECK(!onceRuns.empty() && onceRuns.back().entries.front().message == "Starting app...");
    unsetenv("FAKE_JOURNAL_JSON");
    std::remove(path.c_str());
    rmdir(dir);
}

// AppLog builds its runs as lines arrive (E5): the same runs as logbase::runsFromEntries over all
// the entries, for any split of the lines into polls, with service-manager lines anywhere (also
// out of time order and trailing), and without copying on read.
void testAppLogIncremental() {
    unsigned seed = 12345;
    auto rnd = [&](unsigned n) {
        seed = seed * 1103515245u + 12345u;
        return (seed >> 16) % n;
    };
    const char* sup[] = {"Starting edgeagent-simapp.service...", "Started edgeagent-simapp.service.",
                         "edgeagent-simapp.service: Main process exited, code=killed, status=9/KILL",
                         "edgeagent-simapp.service: Scheduled restart job, restart counter is at 1.",
                         "Stopping edgeagent-simapp.service..."};
    for (int round = 0; round < 200; ++round) {
        std::vector<std::string> lines;
        int pid = 100, n = 0;
        int64_t t = 1000;
        const int count = 1 + static_cast<int>(rnd(60));
        for (int i = 0; i < count; ++i) {
            t += rnd(50);
            const unsigned k = rnd(10);
            if (k < 3) {
                // a service-manager line, sometimes stamped a little earlier than the line before it
                lines.push_back(journalLine(1, t - (rnd(4) == 0 ? 20 : 0), sup[rnd(5)], ++n));
            } else {
                if (k == 3) ++pid;  // a new run
                lines.push_back(journalLine(pid, t, "INFO code=H100 - heartbeat n=" + std::to_string(i), ++n));
            }
        }
        std::string all;
        for (const auto& l : lines) all += l;
        const auto expected = logbase::runsFromJournal(all);
        AppLog log("edgeagent-simapp.service");
        size_t i = 0;
        while (i < lines.size()) {  // in polls of 1..5 lines, reading after each
            std::string chunk;
            for (size_t m = 1 + rnd(5); m > 0 && i < lines.size(); --m) chunk += lines[i++];
            log.ingest(chunk);
            (void)log.runs();
        }
        const auto got = log.runs();
        bool same = got.size() == expected.size();
        for (size_t r = 0; same && r < got.size(); ++r) {
            same = got[r].pid == expected[r].pid && got[r].startMs == expected[r].startMs &&
                   got[r].entries.size() == expected[r].entries.size();
            for (size_t e = 0; same && e < got[r].entries.size(); ++e)
                same = got[r].entries[e].tMs == expected[r].entries[e].tMs &&
                       got[r].entries[e].message == expected[r].entries[e].message &&
                       got[r].entries[e].pid == expected[r].entries[e].pid;
        }
        if (!same) std::cerr << "  round " << round << ": " << got.size() << " vs " << expected.size() << " runs\n";
        CHECK(same);
        CHECK_EQ(log.entryCount(), lines.size());
    }
    // visitRuns hands over the kept runs themselves when nothing is waiting.
    AppLog log("x.service");
    log.ingest(journalLine(1, 10, "Starting x.service...", 1) + journalLine(7, 20, "INFO code=I010 - a", 2));
    const logbase::Run* first = nullptr;
    log.visitRuns([&](const std::vector<logbase::Run>& r) { first = r.data(); });
    const logbase::Run* again = nullptr;
    log.visitRuns([&](const std::vector<logbase::Run>& r) { again = r.data(); });
    CHECK(first != nullptr && first == again);
    // Bounded: a run longer than kMaxRunEntries keeps its head and its newest lines.
    AppLog big("y.service");
    std::string text;
    for (int k = 0; k < 20000; ++k) text += journalLine(9, 100 + k, "INFO code=H100 - heartbeat n=" + std::to_string(k), k + 1);
    big.ingest(text);
    const auto br = big.runs();
    CHECK_EQ(br.size(), size_t{1});
    CHECK(big.entryCount() <= AppLog::kMaxRuns * AppLog::kMaxRunEntries / 2);
    CHECK_EQ(br[0].entries.front().message, std::string("INFO code=H100 - heartbeat n=0"));
    CHECK_EQ(br[0].entries.back().message, std::string("INFO code=H100 - heartbeat n=19999"));
}

void testConnections() {
    const std::string snmp =
        "Ip: Forwarding DefaultTTL\nIp: 1 64\nTcp: RtoAlgorithm RtoMin ActiveOpens OutRsts InCsumErrors\nTcp: 1 200 5 17 0\n";
    CHECK_EQ(outRstsFromSnmp(snmp), int64_t{17});
    CHECK_EQ(outRstsFromSnmp("Ip: a\nIp: 1\n"), int64_t{-1});
    Json stale = Json::object().set("kind", Json::string("stale_connection_reset")).set("peer", Json::string("10.0.0.5"))
                     .set("peer_port", Json::integer(40000)).set("stale_first_s", Json::number(9.5, 3));
    Json refusedEarly = Json::object().set("kind", Json::string("connection_refused")).set("peer", Json::string("10.0.0.5"))
                            .set("first_s", Json::number(5, 3)).set("last_s", Json::number(6, 3));
    Json reset = Json::object().set("kind", Json::string("peer_reset")).set("peer", Json::string("10.0.0.5:40001"));
    Json trace = Json::object().set("time_base", Json::string("boot")).set("findings", arr({stale, refusedEarly, reset}));
    ConnAnomalyDetector det;
    auto evs = det.feed(trace, 8443, "edgeagent-simapp.service", 8000);  // ready at 8 s: refusals before are normal
    CHECK_EQ(evs.size(), size_t{1});
    CHECK(evs[0].dump().find("stale_connection_reset") != std::string::npos);
    CHECK(det.feed(trace, 8443, "edgeagent-simapp.service", 8000).empty());  // reported once
    Json refusedLate = refusedEarly;
    refusedLate.set("last_s", Json::number(30, 3));
    trace.set("findings", arr({stale, refusedLate}));
    evs = det.feed(trace, 8443, "edgeagent-simapp.service", 8000);
    CHECK_EQ(evs.size(), size_t{1});
    CHECK(evs[0].find("data")->find("after_ready")->asBool());
    CHECK(det.feed(trace, 8443, "u", -1).empty());  // readiness unknown: refusals are not raised
}

// A reasoning channel that answers from a script of replies.
class ScriptedChannel : public ipc::ReasoningChannel {
public:
    std::vector<Json> replies;
    std::vector<Json> requests;
    ipc::ExchangeResult exchange(const Json& request, int64_t) override {
        requests.push_back(request);
        ipc::ExchangeResult r;
        if (replies.empty()) {
            r.status = ipc::IoStatus::kEof;
            return r;
        }
        r.status = ipc::IoStatus::kOk;
        r.reply = replies.front();
        replies.erase(replies.begin());
        r.reply.set("task_id", *request.find("task_id")).set("step", *request.find("step"));
        return r;
    }
};

// F14 end to end in the runner: a stale connection in the capture files -> timeline, candidates,
// the rule's or the model's assessment.
void testRunnerPeer() {
    using namespace edgeagent::test;
    const std::string d = tmpdir();
    const int64_t boot = 1700000000LL * 1000000;
    auto at = [&](double sec) { return boot + static_cast<int64_t>(sec * 1e6); };
    PcapWriter w(113);
    w.tcp(at(41.20), true, 50000, netcap::kAck | netcap::kPsh, std::string("\x17\x03\x03\x00\x40", 5), 120);
    w.tcp(at(41.2003), false, 50000, netcap::kRst);
    w.tcp(at(41.50), true, 50001, netcap::kSyn);
    w.tcp(at(41.5002), false, 50001, netcap::kSyn | netcap::kAck);
    put(d + "/cap/abcdef12-000001.pcap", w.bytes);
    put(d + "/cap/abcdef12-000001.meta.json", "{\"boot_realtime_us\": " + std::to_string(boot) +
                                                   ", \"file_start_realtime_us\": " + std::to_string(at(3)) + "}");
    put(d + "/proc/sys/kernel/random/boot_id", "abcdef12-3456-7890-abcd-ef1234567890\n");
    put(d + "/sys/class/net/sim0/flags", "0x1083\n");
    put(d + "/sys/class/net/sim0/operstate", "unknown\n");
    put(d + "/run/systemd/timesync/synchronized", "");

    scheduler::InvestigationConfig cfg;
    scheduler::InvestigatedApp app;
    std::string err;
    CHECK(parseAppConfig("unit = edgeagent-simapp.service\ninterface = sim0\nports = 8443\nbaseline = " + d + "/none.json\n",
                         app.config, err));
    cfg.apps.push_back(app);
    cfg.captureDir = d + "/cap";
    cfg.systemctl = "/bin/false";
    cfg.probe.sysRoot = d + "/sys";
    cfg.probe.procRoot = d + "/proc";
    cfg.probe.runRoot = d + "/run";
    cfg.probe.journalctl = "/bin/false";
    cfg.probe.addresses = [](const std::string&) { return std::vector<std::string>{"10.99.0.2"}; };
    cfg.probe.kernelClockSynced = [] { return 1; };
    cfg.minWallS = 0;
    tools::ToolExecutor tools(d + "/proc", nullptr);
    Json ev = Json::object()
                  .set("type", Json::string("peer_connection_anomaly"))
                  .set("resource_id", Json::string("edgeagent-simapp.service"))
                  .set("data", Json::object().set("port", Json::integer(8443)));
    std::vector<Json> trace;
    auto sink = [&](const Json& r) { trace.push_back(r); };

    // No worker: the rule writes the assessment.
    scheduler::InvestigationRunner rule(cfg, nullptr, tools, sink);
    Json rep = rule.run(ev, "t1");
    const Json* rd = rep.find("rd_report");
    CHECK(rd != nullptr);
    if (!rd) return;
    CHECK_EQ(*rd->find("assessment")->findString("category"), std::string("peer_behaviour"));
    CHECK_EQ(*rd->find("assessment")->findString("side"), std::string("peer"));
    CHECK_EQ(*rep.findString("fallback_reason"), std::string("no_worker"));
    CHECK(rd->find("summary")->asString().find("kept using a connection") != std::string::npos);
    bool resetAt = false;
    for (const Json& e : rd->find("timeline")->items())
        if (e.find("t_boot_ms")->isInt() && e.find("t_boot_ms")->asInt() == 41200 &&
            e.findString("what")->find("no longer knew") != std::string::npos)
            resetAt = true;
    CHECK(resetAt);  // times since boot, from the capture's metadata
    CHECK(rep.find("hypotheses")->items().empty());

    // The model: a first answer that blames the network (its probe was normal) is rejected; the
    // second is accepted.
    const std::string tl = "t2-ev1", net = "t2-ev2";
    auto answer = [&](const std::string& cat, const std::string& side, const std::string& cite) {
        return Json::object()
            .set("type", Json::string("assessment"))
            .set("assessment", Json::object()
                                   .set("category", Json::string(cat))
                                   .set("side", Json::string(side))
                                   .set("most_likely_cause", Json::object().set("text", Json::string("The peer kept using its old connection after this device restarted.")).set("evidence_ids", arr({Json::string(cite)})))
                                   .set("ruled_out", arr({Json::object().set("cause", Json::string("a network problem")).set("evidence_ids", arr({Json::string(net)}))}))
                                   .set("reproduce", Json::string("Power-cycle the device while the peer holds a connection."))
                                   .set("next_checks", arr({Json::string("Check the peer's keep-alive settings")}))
                                   .set("confidence", Json::string("high")));
    };
    ScriptedChannel ch;
    ch.replies = {answer("network_environment", "local_system", net), answer("peer_behaviour", "peer", tl)};
    scheduler::InvestigationRunner model(cfg, &ch, tools, sink);
    rep = model.run(ev, "t2");
    CHECK_EQ(*rep.findString("diagnosis_source"), std::string("model"));
    CHECK_EQ(rep.find("counters")->find("worker_exchanges")->asInt(), int64_t{2});
    CHECK(ch.requests.size() == 2 && ch.requests[1].find("context")->find("last_rejection") != nullptr);
    const Json* a = rep.find("rd_report")->find("assessment");
    CHECK_EQ(*a->findString("category"), std::string("peer_behaviour"));
    CHECK_EQ(*a->find("grounding")->findString("status"), std::string("accepted"));
    // the first, rejected answer stays in the report with why (for the evaluation and for R&D)
    const Json* att = a->find("grounding")->find("rejected_attempts");
    CHECK(att && att->items().size() == 1 && *att->items()[0].findString("reason") == "grounding" &&
          att->items()[0].find("assessment") != nullptr);
    CHECK(rep.find("rd_report")->find("rule_assessment") != nullptr);
    // the request carries the compact evidence and the candidates, not the raw capture
    const Json* ctx = ch.requests[0].find("context");
    CHECK(ctx->find("category_candidates") != nullptr && ctx->find("evidence") != nullptr);
    CHECK(ctx->dump().find("\"connections\"") == std::string::npos);

    // Open mode (C2): a call outside the catalog and a repeat of fixed evidence (no longer offered)
    // are refused with the reason and count as steps; an accepted call runs with origin "model"; "other" is offered and
    // accepted when its cause cites this task's evidence; the rule's assessment of the fixed
    // evidence stays in the report.
    auto call = [](const std::string& tool, Json args) {
        return Json::object().set("type", Json::string("action_proposal")).set("tool", Json::string(tool)).set("arguments", std::move(args));
    };
    scheduler::InvestigationConfig ocfg = cfg;
    ocfg.openSteps = 3;
    ScriptedChannel och;
    och.replies = {call("restart_service", Json::object().set("service_id", Json::string("edgeagent-simapp.service"))),
                   call("probe_network", Json::object()),
                   call("get_process_stats", Json::object().set("limit", Json::integer(3)).set("sort_by", Json::string("cpu"))),
                   [&] {
                       Json r = answer("other", "peer", "t3-ev1");
                       Json asg = *r.find("assessment");
                       asg.set("ruled_out", arr({Json::object().set("cause", Json::string("a network problem")).set("evidence_ids", arr({Json::string("t3-ev2")}))}));
                       return r.set("assessment", std::move(asg));
                   }()};
    scheduler::InvestigationRunner openRunner(ocfg, &och, tools, sink);
    rep = openRunner.run(ev, "t3");
    CHECK_EQ(*rep.findString("investigation_mode"), std::string("open"));
    CHECK_EQ(*rep.findString("diagnosis_source"), std::string("model"));
    CHECK_EQ(rep.find("counters")->find("open_steps")->asInt(), int64_t{3});
    CHECK_EQ(*rep.find("counters")->findString("open_end"), std::string("steps_used"));
    CHECK_EQ(rep.find("counters")->find("worker_exchanges")->asInt(), int64_t{4});
    CHECK(och.requests.size() == 4);
    if (och.requests.size() == 4) {
        const Json* c0 = och.requests[0].find("context");
        CHECK_EQ(*c0->findString("phase"), std::string("investigate"));
        CHECK(c0->find("open_tools") != nullptr && c0->find("open_tools")->dump().find("edgeagent-simapp.service") != std::string::npos);
        CHECK_EQ(*och.requests[1].find("context")->find("last_rejection")->findString("reason"), std::string("invalid_call"));
        CHECK_EQ(*och.requests[2].find("context")->find("last_rejection")->findString("reason"), std::string("invalid_call"));
        CHECK(och.requests[1].find("context")->find("open_tools")->dump().find("\"probe_network\"") == std::string::npos);
        CHECK(och.requests[3].find("context")->find("category_candidates")->dump().find("\"other\"") != std::string::npos);
    }
    const Json& last = rep.find("observations")->items().back();
    CHECK_EQ(*last.findString("tool"), std::string("get_process_stats"));
    CHECK_EQ(*last.findString("origin"), std::string("model"));
    CHECK_EQ(last.find("arguments")->dump(), std::string("{\"sort_by\":\"cpu\",\"limit\":3}"));  // the catalog's order
    CHECK_EQ(*rep.find("rd_report")->find("assessment")->findString("category"), std::string("other"));
    CHECK_EQ(*rep.find("rd_report")->find("rule_assessment")->findString("category"), std::string("peer_behaviour"));

    // The rule alone in open mode (no worker): the C1 workflow, nothing asked.
    scheduler::InvestigationRunner openNoWorker(ocfg, nullptr, tools, sink);
    rep = openNoWorker.run(ev, "t4");
    CHECK_EQ(*rep.findString("investigation_mode"), std::string("fixed"));
    CHECK_EQ(*rep.find("rd_report")->find("assessment")->findString("category"), std::string("peer_behaviour"));
    std::system(("rm -rf " + d).c_str());
}

// The open mode's tool catalog and call checks (C2).
void testOpenCatalog() {
    scheduler::InvestigatedApp app;
    std::string err;
    CHECK(parseAppConfig("unit = edgeagent-simapp.service\ninterface = sim0\nports = 8443\nstorage = /var/lib/x\n", app.config, err));
    Json deps = Json::object()
                    .set("evidence_id", Json::string("t-ev3"))
                    .set("tool", Json::string("get_service_dependencies"))
                    .set("status", Json::string("ok"))
                    .set("data", Json::object().set("dependencies", arr({Json::object().set("unit", Json::string("dep-a.service"))})));
    const Json cat = scheduler::openToolCatalog(&app, arr({deps}));
    const std::string dump = cat.dump();
    CHECK(dump.find("dep-a.service") != std::string::npos);  // a unit a dependency observation lists
    CHECK(dump.find("edgeagent-simapp.service") != std::string::npos);  // the application's unit
    CHECK(dump.find("nvfancontrol.service") == std::string::npos);  // not the registry allow-list
    CHECK(dump.find("\"probe_video\"") == std::string::npos);  // the app has no video
    CHECK(dump.find("\"get_connection_timeline\"") != std::string::npos);
    Json args;
    CHECK(!scheduler::resolveOpenCall(cat, "get_service_logs", Json::object().set("service_id", Json::string("sshd.service")).set("lines", Json::integer(10)), &app, 0, args, err));
    CHECK(err.find("must be one of") != std::string::npos);
    CHECK(!scheduler::resolveOpenCall(cat, "get_service_logs", Json::object().set("service_id", Json::string("dep-a.service")).set("lines", Json::integer(99)), &app, 0, args, err));
    CHECK(!scheduler::resolveOpenCall(cat, "probe_time", Json::object().set("x", Json::integer(1)), &app, 0, args, err));
    CHECK(!scheduler::resolveOpenCall(cat, "get_process_stats", Json::object().set("sort_by", Json::string("cpu")), &app, 0, args, err));
    CHECK(scheduler::resolveOpenCall(cat, "get_service_logs", Json::object().set("lines", Json::integer(20)).set("service_id", Json::string("dep-a.service")), &app, 0, args, err));
    CHECK_EQ(args.dump(), std::string("{\"service_id\":\"dep-a.service\",\"lines\":20}"));
    CHECK(scheduler::resolveOpenCall(cat, "probe_storage", Json::object(), &app, 0, args, err));
    CHECK_EQ(args.dump(), std::string("{\"paths\":[\"/\",\"/var/lib/x\"]}"));
    CHECK(scheduler::resolveOpenCall(cat, "probe_kernel_log", Json::object().set("area", Json::string("storage")), &app, 1234, args, err));
    CHECK_EQ(args.dump(), std::string("{\"area\":\"storage\",\"since_boot_ms\":1234}"));
    CHECK(!scheduler::resolveOpenCall(cat, "get_connection_timeline", Json::object().set("port", Json::integer(22)), &app, 0, args, err));
    // What the task holds is not offered again: the unit's status, a held probe, a held sort order.
    auto held = [](const char* tool, Json a) {
        return Json::object().set("evidence_id", Json::string("t-evx")).set("tool", Json::string(tool)).set("arguments", std::move(a)).set("status", Json::string("ok"));
    };
    const Json cat2 = scheduler::openToolCatalog(&app, arr({held("get_service_status", Json::object().set("service_id", Json::string("edgeagent-simapp.service"))),
                                                           held("probe_storage", Json::object().set("paths", arr({Json::string("/")}))),
                                                           held("get_process_stats", Json::object().set("sort_by", Json::string("cpu")).set("limit", Json::integer(5)))}));
    CHECK(!scheduler::resolveOpenCall(cat2, "get_service_status", Json::object().set("service_id", Json::string("edgeagent-simapp.service")), &app, 0, args, err));
    CHECK(scheduler::resolveOpenCall(cat2, "get_service_logs", Json::object().set("service_id", Json::string("edgeagent-simapp.service")).set("lines", Json::integer(5)), &app, 0, args, err));
    CHECK(!scheduler::resolveOpenCall(cat2, "probe_storage", Json::object(), &app, 0, args, err));
    CHECK(!scheduler::resolveOpenCall(cat2, "get_process_stats", Json::object().set("sort_by", Json::string("cpu")).set("limit", Json::integer(3)), &app, 0, args, err));
    CHECK(scheduler::resolveOpenCall(cat2, "get_process_stats", Json::object().set("sort_by", Json::string("rss")).set("limit", Json::integer(3)), &app, 0, args, err));

    // "other": offered before "unknown"; its cause must cite evidence.
    Json cands = arr({Json::object().set("category", Json::string("app_crash")).set("sides", arr({Json::string("local_app")})).set("evidence_ids", arr({Json::string("t-ev1")})),
                      Json::object().set("category", Json::string("unknown")).set("sides", arr({Json::string("unknown")})).set("evidence_ids", Json::array())});
    const Json withOther = investigate::withOtherCategory(cands);
    CHECK_EQ(withOther.items().size(), size_t{3});
    CHECK_EQ(*withOther.items()[1].findString("category"), std::string("other"));
    Json obs = arr({Json::object().set("evidence_id", Json::string("t-ev1")).set("tool", Json::string("get_service_status")).set("status", Json::string("ok")).set("data", Json::object())});
    auto other = [&](Json ids) {
        return Json::object().set("category", Json::string("other")).set("side", Json::string("local_system"))
            .set("most_likely_cause", Json::object().set("text", Json::string("Something outside the known families.")).set("evidence_ids", std::move(ids)))
            .set("ruled_out", Json::array()).set("reproduce", Json::string("Repeat it.")).set("next_checks", Json::array())
            .set("confidence", Json::string("low"));
    };
    CHECK(investigate::checkAssessment(other(arr({Json::string("t-ev1")})), withOther, obs).ok);
    CHECK(!investigate::checkAssessment(other(arr({Json::string("t-ev9")})), withOther, obs).ok);
    CHECK(!investigate::checkAssessment(other(arr({Json::string("t-ev1")})), cands, obs).ok);  // not offered
    // "unknown" with high confidence is accepted with the confidence lowered.
    Json unk = Json::object().set("category", Json::string("unknown")).set("side", Json::string("unknown"))
                   .set("most_likely_cause", Json::object().set("text", Json::string("Nothing in the evidence explains it.")).set("evidence_ids", arr({Json::string("t-ev1")})))
                   .set("ruled_out", Json::array()).set("reproduce", Json::string("Not known.")).set("next_checks", Json::array())
                   .set("confidence", Json::string("high"));
    const auto ru = investigate::checkAssessment(unk, withOther, obs);
    CHECK(ru.ok);
    if (!ru.ok) {
        std::cerr << "unknown assessment: " << ru.reason << "\n";
        return;
    }
    CHECK_EQ(*ru.assessment.findString("confidence"), std::string("low"));
    bool lowered = false;
    for (const Json& c : ru.checks.items()) lowered = lowered || (*c.findString("check") == "confidence" && *c.findString("result") == "lowered");
    CHECK(lowered);
}

// side = where the cause starts (owner, 2026-12-09): a symptom category may take any side, but one
// other than local_app needs cited evidence of that origin, else it is lowered to unknown.
void testSideOrigin() {
    CHECK_EQ(sidesFor("app_degraded").size(), size_t{5});
    CHECK_EQ(sidesFor("misleading_log").size(), size_t{1});
    auto ob = [](const char* id, const char* tool, Json data) {
        return Json::object().set("evidence_id", Json::string(id)).set("tool", Json::string(tool)).set("status", Json::string("ok")).set("data", std::move(data));
    };
    auto proc = [](int pid, const char* comm, double cpu) {
        return Json::object().set("pid", Json::integer(pid)).set("comm", Json::string(comm)).set("cpu_pct_core", Json::number(cpu, 1));
    };
    const Json obs = arr({ob("t-ev1", "get_app_log_deviation", Json::object().set("unit", Json::string("edgeagent-simapp.service")).set("run_pid", Json::integer(42))
                                                                  .set("run_start_boot_ms", Json::integer(300000))),
                          ob("t-ev2", "get_process_stats", Json::object().set("processes", arr({proc(500, "sh", 98.0), proc(42, "edgeagent-simap", 60.0)}))),
                          ob("t-ev3", "get_process_stats", Json::object().set("processes", arr({proc(42, "edgeagent-simap", 99.0), proc(7, "llama-server", 90.0)}))),
                          ob("t-ev4", "get_service_status", Json::object().set("service_id", Json::string("edgeagent-simapp.service")).set("active_state", Json::string("active"))
                                                              .set("drop_ins", arr({Json::string("/run/systemd/system/x.d/limit.conf")}))),
                          ob("t-ev5", "get_service_dependencies", Json::object().set("dependencies", arr({Json::object().set("unit", Json::string("cam.service")).set("relation", Json::string("after")).set("active_state", Json::string("inactive"))}))),
                          // connection findings: one from an earlier run (at 100 s), one from this run (from 300 s)
                          ob("t-ev6", "get_connection_timeline", Json::object().set("time_base", Json::string("boot"))
                                                                     .set("findings", arr({Json::object().set("kind", Json::string("peer_reset")).set("peer", Json::string("10.0.0.9:41000")).set("at_s", Json::number(100.0, 3))}))),
                          ob("t-ev7", "get_connection_timeline", Json::object().set("time_base", Json::string("boot"))
                                                                     .set("findings", arr({Json::object().set("kind", Json::string("connection_refused")).set("peer", Json::string("10.0.0.9")).set("last_s", Json::number(305.0, 3))})))});
    Json side = Json::array();
    for (const auto& x : sidesFor("app_degraded")) side.push(Json::string(x));
    const Json cands = arr({Json::object().set("category", Json::string("app_degraded")).set("sides", side).set("evidence_ids", arr({Json::string("t-ev1")}))});
    auto reply = [](const char* s, std::vector<const char*> ids) {
        Json e = Json::array();
        for (const char* i : ids) e.push(Json::string(i));
        return Json::object().set("category", Json::string("app_degraded")).set("side", Json::string(s))
            .set("most_likely_cause", Json::object().set("text", Json::string("Another program keeps the CPUs busy.")).set("evidence_ids", std::move(e)))
            .set("ruled_out", Json::array()).set("reproduce", Json::string("Run a busy loop beside it.")).set("next_checks", Json::array())
            .set("confidence", Json::string("medium"));
    };
    auto sideOf = [&](const Json& r) {
        const auto c = checkAssessment(r, cands, obs);
        CHECK(c.ok);
        return c.ok ? *c.assessment.findString("side") : std::string("?");
    };
    CHECK_EQ(sideOf(reply("local_system", {"t-ev1", "t-ev2"})), std::string("local_system"));  // another busy process
    CHECK_EQ(sideOf(reply("local_system", {"t-ev1"})), std::string("unknown"));  // the app's log only
    CHECK_EQ(sideOf(reply("local_system", {"t-ev1", "t-ev3"})), std::string("unknown"));  // the app itself and the agent
    CHECK_EQ(sideOf(reply("local_system", {"t-ev1", "t-ev4"})), std::string("local_system"));  // a drop-in
    CHECK_EQ(sideOf(reply("local_system", {"t-ev1", "t-ev5"})), std::string("local_system"));  // a unit it starts after, inactive
    CHECK_EQ(sideOf(reply("peer", {"t-ev1", "t-ev2"})), std::string("unknown"));  // no connection evidence
    CHECK_EQ(sideOf(reply("peer", {"t-ev1", "t-ev6"})), std::string("unknown"));  // only an earlier run's finding
    CHECK_EQ(sideOf(reply("peer", {"t-ev1", "t-ev7"})), std::string("peer"));     // a finding from this run
    CHECK_EQ(sideOf(reply("local_app", {"t-ev1"})), std::string("local_app"));
    const auto c = checkAssessment(reply("environment", {"t-ev1"}), cands, obs);
    bool lowered = false;
    for (const Json& x : c.checks.items()) lowered = lowered || (*x.findString("check") == "side_origin" && *x.findString("result") == "lowered");
    CHECK(lowered);
    // The model sees the limits, drop-ins and dependencies.
    const std::string ev = compactEvidence(Json::object(), obs).dump();
    CHECK(ev.find("limit.conf") != std::string::npos);
    CHECK(ev.find("\"relation\":\"after\"") != std::string::npos);
}


// C2 (2026-12-19): a timeline with hours of resets overflowed the model's context. The model's view
// keeps stale-connection resets as they are and merges the rest by kind and peer host.
void testConnectionFindingsSummary() {
    Json fs = Json::array();
    for (int i = 0; i < 5; ++i)
        fs.push(Json::object().set("kind", Json::string("stale_connection_reset")).set("peer", Json::string("10.0.0.9"))
                    .set("peer_port", Json::integer(40000 + i)).set("reset_s", Json::number(100.0 + i, 3)));
    fs.push(Json::object().set("kind", Json::string("connection_refused")).set("peer", Json::string("127.0.0.1"))
                .set("count", Json::integer(5)).set("first_s", Json::number(10.0, 3)).set("last_s", Json::number(20.0, 3)));
    for (int i = 0; i < 128; ++i)
        fs.push(Json::object().set("kind", Json::string("peer_reset"))
                    .set("peer", Json::string("192.168.0.177:" + std::to_string(42000 + i))).set("at_s", Json::number(200.0 + i, 3)));
    for (int i = 0; i < 41; ++i)
        fs.push(Json::object().set("kind", Json::string("local_reset"))
                    .set("peer", Json::string("192.168.0.177:" + std::to_string(43000 + i))).set("at_s", Json::number(400.0 + i, 3)));
    Json d = Json::object().set("findings", fs).set("connections_total", Json::integer(180));
    const Json c = compactEvidence(Json::object(), arr({obs("t1", "get_connection_timeline", d)}));
    const Json& e = c.items()[0];
    CHECK_EQ(e.find("findings_total")->asInt(), int64_t{175});
    const auto& shown = e.find("findings")->items();
    CHECK_EQ(shown.size(), size_t{6});  // 3 stale (newest first) + 3 merged groups
    CHECK_EQ(*shown[0].findString("kind"), std::string("stale_connection_reset"));
    CHECK_EQ(shown[0].find("peer_port")->asInt(), int64_t{40004});
    CHECK_EQ(*shown[3].findString("kind"), std::string("peer_reset"));  // the largest group first
    CHECK_EQ(*shown[3].findString("peer"), std::string("192.168.0.177"));
    CHECK_EQ(shown[3].find("count")->asInt(), int64_t{128});
    CHECK(shown[3].find("first_s")->asDouble() == 200.0);
    CHECK(shown[3].find("last_s")->asDouble() == 327.0);
    CHECK_EQ(*shown[5].findString("kind"), std::string("connection_refused"));
    CHECK_EQ(shown[5].find("count")->asInt(), int64_t{5});
    CHECK(e.dump().size() < 1500);
}

// C2 (2026-12-20): the capture covers the whole boot, so a timeline also holds earlier faults'
// connections. The rule skipped findings from before the investigated run; the model saw them
// all. Now the model sees only this run's findings and how many earlier ones there were, and a
// "peer" side needs a finding from this run.
void testConnectionFindingsOfThisRunOnly() {
    Json fs = Json::array();
    for (int i = 0; i < 50; ++i)  // an earlier fault: 50 peer resets before the run started at 300 s
        fs.push(Json::object().set("kind", Json::string("peer_reset")).set("peer", Json::string("10.0.0.9:" + std::to_string(41000 + i)))
                    .set("at_s", Json::number(100.0 + i, 3)));
    fs.push(Json::object().set("kind", Json::string("stale_connection_reset")).set("peer", Json::string("10.0.0.9"))
                .set("reset_s", Json::number(120.0, 3)));
    fs.push(Json::object().set("kind", Json::string("connection_refused")).set("peer", Json::string("10.0.0.9"))
                .set("count", Json::integer(3)).set("first_s", Json::number(301.0, 3)).set("last_s", Json::number(305.0, 3)));
    Json d = Json::object().set("time_base", Json::string("boot")).set("findings", fs).set("connections_total", Json::integer(60));
    Json ev = Json::object().set("type", Json::string("app_anomaly"))
                  .set("data", Json::object().set("run_start_boot_ms", Json::integer(300000)));
    const Json o = arr({obs("t1", "get_connection_timeline", d)});
    const Json c = compactEvidence(ev, o);
    const Json& e = c.items()[0];
    CHECK_EQ(e.find("findings_total")->asInt(), int64_t{1});
    CHECK_EQ(e.find("findings_before_run")->asInt(), int64_t{51});
    CHECK_EQ(e.find("findings")->items().size(), size_t{1});
    CHECK_EQ(*e.find("findings")->items()[0].findString("kind"), std::string("connection_refused"));
    // Without a run start (not an app_anomaly), nothing is left out.
    const Json c2 = compactEvidence(Json::object(), o);
    const Json& all = c2.items()[0];
    CHECK_EQ(all.find("findings_total")->asInt(), int64_t{52});
    CHECK(all.find("findings_before_run") == nullptr);
}
}  // namespace

int main(int argc, char** argv) {
    const std::string fakeJournalctl = argc > 1 ? argv[1] : "";
    testSha256();
    testAreas();
    testProbes();
    testAppConfig();
    testCandidatesAndRule();
    testCheckAssessment();
    testSideOrigin();
    testFacts();
    testAppLogAndDetector();
    testAppLogIncremental();
    testConnectionFindingsSummary();
    testConnectionFindingsOfThisRunOnly();
    testProgramWatch();
    testAppLogChunkedPoll(fakeJournalctl);
    testConnections();
    testRunnerPeer();
    testOpenCatalog();
    return edgeagent::test::finish();
}
