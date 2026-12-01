// On-demand model lifecycle (M4-3, T06): admission, start, reuse, idle unload, backoff after a
// failed start or load, recovery from a crashed server, unload under memory pressure.

#include <string>
#include <vector>

#include "check.hpp"
#include "edgeagent/ipc/cancel.hpp"
#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/json.hpp"
#include "edgeagent/runtime/model_lifecycle.hpp"

using namespace edgeagent;
using runtime::ModelConfig;
using runtime::ModelLifecycle;

namespace {

class FakeControl : public runtime::ModelControl {
public:
    std::vector<std::string> calls;
    int64_t mem = 3000;
    std::string startStatus = "done";
    std::string startCode = "started";
    bool running = false;
    int healthyAfter = 0;  // health polls before it answers (after a start); -1 = never
    int polls = 0;
    Json start(int64_t) override {
        calls.push_back("start");
        polls = 0;
        if (startStatus == "done") running = true;
        return Json::object().set("status", Json::string(startStatus)).set("code", Json::string(startCode));
    }
    Json stop(int64_t) override {
        calls.push_back("stop");
        running = false;
        return Json::object().set("status", Json::string("done")).set("code", Json::string("stopped"));
    }
    bool healthy(int64_t) override {
        if (!running || healthyAfter < 0) return false;
        return polls++ >= healthyAfter;
    }
    int64_t memAvailableMib() override { return mem; }
    int count(const char* c) const {
        int n = 0;
        for (const auto& x : calls) n += x == c;
        return n;
    }
};

ModelConfig config() {
    ModelConfig c;
    c.managed = true;
    c.needMib = 1600;
    c.marginMib = 512;
    c.loadTimeoutMs = 3000;
    c.keepAliveMs = 60000;
    c.backoffMs = 100;
    c.maxBackoffMs = 400;
    return c;
}

std::string action(const Json& rec) { return rec.findString("action") ? *rec.findString("action") : ""; }

}  // namespace

static void unmanaged() {
    FakeControl f;
    ModelConfig c;  // managed = false
    ModelLifecycle m(c, f, nullptr, nullptr);
    std::string why;
    Json rec;
    CHECK(m.acquire(why, rec));
    CHECK(f.calls.empty());
}

static void admissionStartReuseIdle() {
    FakeControl f;
    ModelConfig c = config();
    ModelLifecycle m(c, f, nullptr, nullptr);
    std::string why;
    Json rec;
    // Not enough memory: no start, no backoff (re-evaluated next time).
    f.mem = 1500;
    CHECK(!m.acquire(why, rec));
    CHECK_EQ(action(rec), std::string("admission_denied"));
    CHECK(why.find("MemAvailable 1500 MiB < 1600 MiB model + 512 MiB margin") != std::string::npos);
    CHECK(f.calls.empty());
    // Enough: start, poll /health until it answers.
    f.mem = 3000;
    f.healthyAfter = 2;
    CHECK(m.acquire(why, rec));
    CHECK_EQ(action(rec), std::string("started"));
    CHECK(m.ready());
    m.release();
    // Next task: reused, not restarted.
    CHECK(m.acquire(why, rec));
    CHECK_EQ(action(rec), std::string("reused"));
    CHECK_EQ(f.count("start"), 1);
    m.release();
    m.tick();  // keep-alive 60 s not reached
    CHECK(m.ready());
    CHECK(m.unload("memory_pressure"));
    CHECK(!m.ready());
    CHECK_EQ(f.count("stop"), 1);
    CHECK(!m.unload("again"));  // already stopped: no helper call
    CHECK_EQ(f.count("stop"), 1);
}

static void idleUnload() {
    FakeControl f;
    ModelConfig c = config();
    c.keepAliveMs = 0;
    ModelLifecycle m(c, f, nullptr, nullptr);
    std::string why;
    Json rec;
    CHECK(m.acquire(why, rec));
    m.tick();  // in use by a task: never unloaded, whatever the keep-alive
    CHECK(m.ready());
    m.release();
    m.tick();
    CHECK(!m.ready());
    CHECK_EQ(f.count("stop"), 1);
}

static void failuresBackOff() {
    FakeControl f;
    ModelConfig c = config();
    ModelLifecycle m(c, f, nullptr, nullptr);
    std::string why;
    Json rec;
    // The helper fails to start it: back off, and do not ask again until the backoff ends.
    f.startStatus = "failed";
    f.startCode = "start_failed";
    CHECK(!m.acquire(why, rec));
    CHECK_EQ(action(rec), std::string("start_failed"));
    CHECK(!m.acquire(why, rec));
    CHECK_EQ(action(rec), std::string("backoff"));
    CHECK_EQ(f.count("start"), 1);
    ipc::sleepUntil(ipc::monotonicMs() + 150, nullptr);
    // Started but never healthy: load timeout, stopped, backoff doubled (200 ms).
    f.startStatus = "done";
    f.startCode = "started";
    f.healthyAfter = -1;
    c.loadTimeoutMs = 1000;
    ModelLifecycle m2(c, f, nullptr, nullptr);
    const int64_t t0 = ipc::monotonicMs();
    CHECK(!m2.acquire(why, rec));
    CHECK_EQ(action(rec), std::string("load_timeout"));
    CHECK(ipc::monotonicMs() - t0 >= 1000);
    CHECK(!f.running);  // stopped after the timeout
    // The helper's own memory check refuses: admission, not a failure to back off from.
    FakeControl g;
    g.startStatus = "denied";
    g.startCode = "precondition_failed";
    ModelLifecycle m3(config(), g, nullptr, nullptr);
    CHECK(!m3.acquire(why, rec));
    CHECK_EQ(action(rec), std::string("admission_denied"));
    g.startStatus = "done";
    g.startCode = "started";
    CHECK(m3.acquire(why, rec));  // no backoff in between
}

static void crashedServerRestarted() {
    FakeControl f;
    ModelLifecycle m(config(), f, nullptr, nullptr);
    std::string why;
    Json rec;
    CHECK(m.acquire(why, rec));
    m.release();
    f.running = false;  // llama-server died between tasks
    CHECK(m.acquire(why, rec));
    CHECK_EQ(action(rec), std::string("started"));
    CHECK_EQ(f.count("start"), 2);
    CHECK_EQ(f.count("stop"), 1);  // cleanup of the dead unit first
}

static void cancelledLoad() {
    FakeControl f;
    f.healthyAfter = -1;
    ipc::CancelToken cancel;
    cancel.cancel();
    ModelLifecycle m(config(), f, nullptr, &cancel);
    std::string why;
    Json rec;
    CHECK(!m.acquire(why, rec));
    CHECK_EQ(action(rec), std::string("cancelled"));
    CHECK(!f.running);
}

int main() {
    unmanaged();
    admissionStartReuseIdle();
    idleUnload();
    failuresBackOff();
    crashedServerRestarted();
    cancelledLoad();
    return edgeagent::test::finish();
}
