// edgeagent-helper decision logic (M4, ADR-21): every refusal path, the happy paths, and
// that limits survive a helper restart. No systemd: a fake HelperSystem.

#include <unistd.h>

#include <cstdio>
#include <fstream>
#include <sstream>
#include <map>
#include <string>
#include <vector>

#include "check.hpp"
#include "edgeagent/actions/helper_core.hpp"
#include "edgeagent/json.hpp"

using namespace edgeagent;
using actions::HelperConfig;
using actions::HelperCore;

namespace {

Json parse(const std::string& text) { return parseJson(text).value; }

class FakeSystem : public actions::HelperSystem {
public:
    std::map<std::string, tools::UnitProps> units;
    std::vector<uint64_t> cpuSamples;  // successive usage_usec readings
    uint64_t memoryBytes = 0;
    std::vector<std::string> restarts;
    bool restartFails = false;
    int64_t now = 100000;

    bool unitState(const std::string& unit, tools::UnitProps& props, std::string& error) override {
        auto it = units.find(unit);
        if (it == units.end()) {
            error = "not found";
            return false;
        }
        props = it->second;
        return true;
    }
    bool cpuUsageUsec(const std::string&, uint64_t& usec) override {
        if (cpuSamples.empty()) return false;
        usec = cpuSamples.front();
        cpuSamples.erase(cpuSamples.begin());
        return true;
    }
    bool memoryCurrent(const std::string&, uint64_t& bytes) override {
        bytes = memoryBytes;
        return true;
    }
    void sleepMs(int64_t) override {}
    std::vector<std::string> commands;  // "verb unit"
    int64_t memAvailable = 3000;
    bool unitCommand(const std::string& verb, const std::string& unit, int64_t, std::string& error) override {
        commands.push_back(verb + " " + unit);
        if (verb == "restart") restarts.push_back(unit);
        if (restartFails) {
            error = "systemctl " + verb + " exited 1";
            return false;
        }
        if (verb == "stop") {
            units[unit] = {{"ActiveState", "inactive"}, {"SubState", "dead"}, {"Result", "success"}};
        } else {
            units[unit] = {{"ActiveState", "active"}, {"SubState", "running"}, {"Result", "success"}, {"MainPID", "77"}};
        }
        return true;
    }
    bool memAvailableMib(int64_t& mib) override {
        mib = memAvailable;
        return true;
    }
    int64_t wallSeconds() override { return now; }
};

const char* kWorker = "edgeagent-demo-worker.service";

HelperConfig config() {
    HelperConfig c;
    c.agentd_uid = 996;
    c.units = {kWorker};
    c.cooldown_s = 60;
    c.max_per_hour = 2;
    return c;
}

int nonceSeq = 0;

Json request(const std::string& unit = kWorker, const std::string& reason = "failed", std::string nonce = "") {
    if (nonce.empty()) nonce = "nonce-0000000000-" + std::to_string(++nonceSeq);
    Json r = Json::object();
    r.set("version", Json::integer(1)).set("type", Json::string("restart_service"));
    r.set("action_id", Json::string("task-1-a1")).set("task_id", Json::string("task-1"));
    r.set("unit", Json::string(unit)).set("reason", Json::string(reason)).set("nonce", Json::string(nonce));
    return r;
}

std::string code(const Json& reply) { return reply.findString("code") ? *reply.findString("code") : ""; }
std::string status(const Json& reply) { return reply.findString("status") ? *reply.findString("status") : ""; }

void setFailed(FakeSystem& sys) {
    sys.units[kWorker] = {{"ActiveState", "failed"}, {"SubState", "failed"}, {"Result", "exit-code"}, {"MainPID", "0"}};
}

}  // namespace

static void refusals() {
    FakeSystem sys;
    setFailed(sys);
    HelperCore core(config(), sys, "");
    // Not agentd.
    CHECK_EQ(code(core.handle(request(), 1000)), std::string("peer_not_allowed"));
    // Malformed: extra key, missing nonce, short nonce, not a .service, unknown reason, other type.
    Json extra = request();
    extra.set("command", Json::string("rm -rf /"));
    CHECK_EQ(code(core.handle(extra, 996)), std::string("bad_request"));
    CHECK_EQ(code(core.handle(parse(R"({"version":1,"type":"restart_service","action_id":"a","task_id":"t",
                                         "unit":"edgeagent-demo-worker.service","reason":"failed"})"),
                              996)),
             std::string("bad_request"));
    CHECK_EQ(code(core.handle(request(kWorker, "failed", "short"), 996)), std::string("bad_request"));
    CHECK_EQ(code(core.handle(request("../../etc/passwd", "failed"), 996)), std::string("bad_request"));
    CHECK_EQ(code(core.handle(request(kWorker, "reboot"), 996)), std::string("bad_request"));
    Json other = request();
    other.set("type", Json::string("kill_process"));
    CHECK_EQ(code(core.handle(other, 996)), std::string("bad_request"));
    CHECK_EQ(code(core.handle(Json(), 996)), std::string("bad_request"));
    // Not in the helper's own allow-list, whatever agentd's policy says.
    CHECK_EQ(code(core.handle(request("systemd-networkd.service"), 996)), std::string("unit_not_allowed"));
    // Not failed: nothing to fix.
    sys.units[kWorker] = {{"ActiveState", "active"}, {"SubState", "running"}, {"Result", "success"}};
    CHECK_EQ(code(core.handle(request(), 996)), std::string("precondition_failed"));
    CHECK(sys.restarts.empty());
}

static void restartAndLimits() {
    FakeSystem sys;
    setFailed(sys);
    HelperCore core(config(), sys, "");
    const Json r1 = request();
    Json reply = core.handle(r1, 996);
    CHECK_EQ(status(reply), std::string("done"));
    CHECK_EQ(sys.restarts.size(), 1u);
    CHECK_EQ(*reply.find("before")->findString("ActiveState"), std::string("failed"));
    CHECK_EQ(*reply.find("after")->findString("ActiveState"), std::string("active"));
    CHECK_EQ(*reply.findString("action_id"), std::string("task-1-a1"));
    // Replay of the same request: refused even after the cooldown.
    setFailed(sys);
    sys.now += 1000;
    CHECK_EQ(code(core.handle(r1, 996)), std::string("replay"));
    // Cooldown, then the hourly cap (2).
    sys.now += 4000;  // outside the hour: the first restart no longer counts
    CHECK_EQ(status(core.handle(request(), 996)), std::string("done"));
    setFailed(sys);
    sys.now += 30;
    CHECK_EQ(code(core.handle(request(), 996)), std::string("cooldown"));
    sys.now += 60;
    CHECK_EQ(status(core.handle(request(), 996)), std::string("done"));
    setFailed(sys);
    sys.now += 120;
    CHECK_EQ(code(core.handle(request(), 996)), std::string("rate_limit"));
    CHECK_EQ(sys.restarts.size(), 3u);
}

static void cpuAndMemory() {
    FakeSystem sys;
    sys.units[kWorker] = {{"ActiveState", "active"}, {"SubState", "running"}, {"Result", "success"}};
    HelperConfig c = config();
    c.cooldown_s = 0;
    c.max_per_hour = 10;
    HelperCore core(c, sys, "");
    sys.cpuSamples = {1000000, 1100000};  // 0.1 s in 1 s: 10 %
    CHECK_EQ(code(core.handle(request(kWorker, "cpu"), 996)), std::string("precondition_failed"));
    sys.cpuSamples = {1000000, 2950000};  // 1.95 s in 1 s: 195 %
    Json r = core.handle(request(kWorker, "cpu"), 996);
    CHECK_EQ(status(r), std::string("done"));
    CHECK(r.findString("detail")->find("195.0%") != std::string::npos);
    sys.memoryBytes = 100ull * 1024 * 1024;
    CHECK_EQ(code(core.handle(request(kWorker, "memory"), 996)), std::string("precondition_failed"));
    sys.memoryBytes = 600ull * 1024 * 1024;
    CHECK_EQ(status(core.handle(request(kWorker, "memory"), 996)), std::string("done"));
    // A cpu/memory reason needs an active unit; a failed one is the "failed" reason's job.
    setFailed(sys);
    sys.cpuSamples = {0, 5000000};
    CHECK_EQ(code(core.handle(request(kWorker, "cpu"), 996)), std::string("precondition_failed"));
}

static void restartFailureStillCounts() {
    FakeSystem sys;
    setFailed(sys);
    sys.restartFails = true;
    HelperCore core(config(), sys, "");
    Json r = core.handle(request(), 996);
    CHECK_EQ(status(r), std::string("failed"));
    CHECK_EQ(code(r), std::string("restart_failed"));
    sys.now += 10;
    CHECK_EQ(code(core.handle(request(), 996)), std::string("cooldown"));
}

static void historyPersists() {
    char dir[] = "/tmp/edgeagent-helper-test-XXXXXX";
    CHECK(mkdtemp(dir) != nullptr);
    const std::string state = std::string(dir) + "/state.json";
    FakeSystem sys;
    setFailed(sys);
    {
        HelperCore core(config(), sys, state);
        CHECK_EQ(status(core.handle(request(), 996)), std::string("done"));
    }
    setFailed(sys);
    sys.now += 10;
    HelperCore restarted(config(), sys, state);  // e.g. after a crash
    CHECK_EQ(restarted.history().at(kWorker).size(), 1u);
    CHECK_EQ(code(restarted.handle(request(), 996)), std::string("cooldown"));
    std::remove(state.c_str());
    rmdir(dir);
}

static void configParsing() {
    HelperConfig c;
    std::string err;
    CHECK(actions::parseHelperConfig(parse(R"({"version":1,"agentd_uid":996,"units":["a-b.service"]})"), c, err));
    CHECK_EQ(c.agentd_uid, static_cast<uid_t>(996));
    CHECK(!actions::parseHelperConfig(parse(R"({"version":1,"units":["a.service"]})"), c, err));
    CHECK(actions::parseHelperConfig(parse(R"({"version":1,"agentd_user":"edgeagent","units":["a.service"]})"), c, err));
    CHECK_EQ(c.agentd_user, std::string("edgeagent"));
    CHECK(!actions::parseHelperConfig(parse(R"({"version":1,"agentd_user":"edgeagent","agentd_uid":5,
                                               "units":["a.service"]})"), c, err));
    CHECK(!actions::parseHelperConfig(parse(R"({"version":1,"agentd_user":"../x","units":["a.service"]})"), c, err));
    CHECK(!actions::parseHelperConfig(parse(R"({"version":1,"agentd_uid":1,"units":["sshd"]})"), c, err));
    CHECK(!actions::parseHelperConfig(parse(R"({"version":1,"agentd_uid":1,"units":[]})"), c, err));
    CHECK(!actions::parseHelperConfig(parse(R"({"version":1,"agentd_uid":1,"units":["a.service"],"shell":"sh"})"), c,
                                      err));
    CHECK(!actions::parseHelperConfig(parse(R"({"version":2,"agentd_uid":1,"units":["a.service"]})"), c, err));
    // The shipped config parses, and names the same units as the shipped recovery policy.
    std::ifstream f(std::string(EDGEAGENT_SOURCE_DIR) + "/configs/helper.json");
    std::stringstream ss;
    ss << f.rdbuf();
    HelperConfig shipped;
    CHECK(actions::parseHelperConfig(parse(ss.str()), shipped, err));
    CHECK_EQ(shipped.agentd_user, std::string("edgeagent"));
    CHECK_EQ(shipped.units.size(), 2u);
}

static void modelOps() {
    const char* llm = "edgeagent-llm.service";
    auto modelReq = [](const char* type) {
        Json r = Json::object();
        r.set("version", Json::integer(1)).set("type", Json::string(type));
        r.set("action_id", Json::string("task-1-m1")).set("task_id", Json::string("task-1"));
        r.set("nonce", Json::string("model-nonce-0000-" + std::to_string(++nonceSeq)));
        return r;
    };
    FakeSystem sys;
    sys.units[llm] = {{"ActiveState", "inactive"}, {"SubState", "dead"}, {"Result", "success"}};
    // Not configured: refused.
    {
        HelperCore core(config(), sys, "");
        CHECK_EQ(code(core.handle(modelReq("start_model"), 996)), std::string("not_configured"));
    }
    HelperConfig c = config();
    c.model_unit = llm;
    c.model_min_available_mib = 1800;
    c.model_starts_per_hour = 2;
    HelperCore core(c, sys, "");
    // A model request may not name a unit (it is fixed by the helper's config).
    Json named = modelReq("start_model");
    named.set("unit", Json::string("sshd.service"));
    CHECK_EQ(code(core.handle(named, 996)), std::string("bad_request"));
    // Peer check applies too.
    CHECK_EQ(code(core.handle(modelReq("start_model"), 1000)), std::string("peer_not_allowed"));
    // The helper's own admission check.
    sys.memAvailable = 1200;
    Json low = core.handle(modelReq("start_model"), 996);
    CHECK_EQ(code(low), std::string("precondition_failed"));
    CHECK(low.findString("detail")->find("MemAvailable 1200 MiB") != std::string::npos);
    sys.memAvailable = 3000;
    CHECK_EQ(code(core.handle(modelReq("start_model"), 996)), std::string("started"));
    CHECK_EQ(sys.commands.back(), std::string("start edgeagent-llm.service"));
    CHECK_EQ(code(core.handle(modelReq("start_model"), 996)), std::string("already_running"));
    CHECK_EQ(code(core.handle(modelReq("stop_model"), 996)), std::string("stopped"));
    CHECK_EQ(code(core.handle(modelReq("stop_model"), 996)), std::string("not_running"));
    // Start cap per hour (2): the second start is allowed, the third refused.
    CHECK_EQ(code(core.handle(modelReq("start_model"), 996)), std::string("started"));
    CHECK_EQ(code(core.handle(modelReq("stop_model"), 996)), std::string("stopped"));
    CHECK_EQ(code(core.handle(modelReq("start_model"), 996)), std::string("rate_limit"));
    // The model unit is never restartable through restart_service.
    CHECK_EQ(code(core.handle(request(llm), 996)), std::string("unit_not_allowed"));
    // Config: the model unit may not double as a restart target.
    HelperConfig bad;
    std::string err;
    CHECK(!actions::parseHelperConfig(parse(R"({"version":1,"agentd_uid":1,"units":["a.service"],
                                               "model_unit":"a.service"})"), bad, err));
}

int main() {
    modelOps();
    refusals();
    restartAndLimits();
    cpuAndMemory();
    restartFailureStillCounts();
    historyPersists();
    configParsing();
    return edgeagent::test::finish();
}
