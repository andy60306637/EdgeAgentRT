// On-demand model lifecycle (M4-3, T06): admission, start, reuse, idle unload, backoff after a
// failed start or load, recovery from a crashed server, unload under memory pressure.
// T07: no idle unload while work is pending; the adaptive keep-alive.

#include <deque>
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
    c.adaptive = false;  // the default (E3b); the T07 adaptive tests switch it on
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

static void keepAlivePolicy() {
    CHECK(!ModelConfig{}.adaptive);  // fixed 60 s is the default (E3b)
    CHECK_EQ(ModelConfig{}.keepAliveMs, int64_t{60000});
    ModelConfig c = config();       // min 0, max 300 s, 30 starts per hour
    c.adaptive = true;
    using G = std::deque<int64_t>;
    CHECK_EQ(runtime::keepAliveFor(c, G{}, 0), int64_t{0});             // nothing known yet
    CHECK_EQ(runtime::keepAliveFor(c, G{18000}, 0), int64_t{27000});    // dense: hold through the gap
    CHECK_EQ(runtime::keepAliveFor(c, G{338000}, 0), int64_t{0});       // sparse: 507 s > 300 s
    CHECK_EQ(runtime::keepAliveFor(c, G{200000}, 0), int64_t{300000});  // 300 s exactly is still held
    CHECK_EQ(runtime::keepAliveFor(c, G{0, 0, 0, 600000}, 0), int64_t{0});  // after a queued burst
    CHECK_EQ(runtime::keepAliveFor(c, G{10000, 20000, 900000}, 0), int64_t{30000});  // median, not mean
    CHECK_EQ(runtime::keepAliveFor(c, G{10000, 30000}, 0), int64_t{30000});          // even count: mean of two
    CHECK_EQ(runtime::keepAliveFor(c, G{338000}, 14), int64_t{0});
    CHECK_EQ(runtime::keepAliveFor(c, G{338000}, 15), int64_t{300000});  // half the helper's cap
    c.minKeepAliveMs = 5000;
    CHECK_EQ(runtime::keepAliveFor(c, G{1000}, 0), int64_t{5000});
    CHECK_EQ(runtime::keepAliveFor(c, G{338000}, 0), int64_t{5000});
}

static void pendingWorkKeepsModel() {
    FakeControl f;
    ModelConfig c = config();
    c.adaptive = false;
    c.keepAliveMs = 0;  // E3's D0
    ModelLifecycle m(c, f, nullptr, nullptr);
    std::string why;
    Json rec;
    CHECK(m.acquire(why, rec));
    m.release();
    m.tick(true);  // the next event is already queued
    CHECK(m.ready());
    CHECK(m.acquire(why, rec));
    CHECK_EQ(action(rec), std::string("reused"));
    m.release();
    m.tick(false);
    CHECK(!m.ready());
    CHECK_EQ(f.count("start"), 1);
    // Memory pressure still unloads, pending work or not (it is not an idle unload).
    CHECK(m.acquire(why, rec));
    m.release();
    CHECK(m.unload("memory_pressure"));
}

static void adaptiveFollowsGaps() {
    FakeControl f;
    int64_t t = 1000000;
    std::vector<Json> traced;
    ModelConfig c = config();
    c.adaptive = true;
    ModelLifecycle m(c, f, [&](const Json& r) { traced.push_back(r); }, nullptr);
    m.setClock([&] { return t; });
    std::string why;
    Json rec;
    // First task: no gap known, window 0: unloaded at the first idle tick.
    CHECK(m.acquire(why, rec));
    CHECK(rec.find("idle_gap_ms") == nullptr);
    m.release();
    m.tick();
    CHECK(!m.ready());
    // Next event 18 s later: the gap is recorded; the window becomes 27 s.
    t += 18000;
    CHECK(m.acquire(why, rec));
    CHECK_EQ(action(rec), std::string("started"));
    CHECK(rec.find("idle_gap_ms") != nullptr);
    CHECK_EQ(m.keepAliveMs(), int64_t{27000});
    m.release();
    t += 20000;
    m.tick();
    CHECK(m.ready());  // 20 s < 27 s
    CHECK(m.acquire(why, rec));
    CHECK_EQ(action(rec), std::string("reused"));
    m.release();
    // Then the events stop. The gaps are now {18 s, 20 s}: window 1.5 x 19 s = 28.5 s.
    CHECK_EQ(m.keepAliveMs(), int64_t{28500});
    t += 28000;
    m.tick();
    CHECK(m.ready());
    t += 1000;
    m.tick();
    CHECK(!m.ready());
    CHECK_EQ(f.count("start"), 2);
    // The unload trace says why and with which window.
    const Json& last = traced.back();
    CHECK(last.findString("kind") && *last.findString("kind") == "model_unloaded");
    CHECK(last.findString("policy") && *last.findString("policy") == "adaptive");
    CHECK(last.find("keepalive_ms") != nullptr && last.find("idle_ms") != nullptr);
    // A long gap (sparse events) brings the window back towards 0.
    t += 1000000;
    CHECK(m.acquire(why, rec));
    m.release();
    t += 1000000;
    CHECK(m.acquire(why, rec));
    m.release();
    CHECK_EQ(m.keepAliveMs(), int64_t{0});  // median of {18 s, 20 s, ~1029 s, 1000 s} -> 510 s, x1.5 > 300 s
}

static void startBudgetHolds() {
    FakeControl f;
    int64_t t = 5000000;
    ModelConfig c = config();
    c.adaptive = true;
    c.startsPerHour = 4;  // hold from the 2nd start in an hour
    ModelLifecycle m(c, f, nullptr, nullptr);
    m.setClock([&] { return t; });
    std::string why;
    Json rec;
    CHECK(m.acquire(why, rec));
    m.release();
    m.tick();
    CHECK(!m.ready());
    t += 400000;  // sparse
    CHECK(m.acquire(why, rec));
    m.release();
    CHECK_EQ(m.keepAliveMs(), int64_t{300000});  // 2 starts this hour = half the cap
    t += 299000;
    m.tick();
    CHECK(m.ready());
    t += 1000;
    m.tick();
    CHECK(!m.ready());
    // An hour later the starts have aged out and the sparse gaps decide again.
    t += 3600000;
    m.tick();
    CHECK_EQ(m.keepAliveMs(), int64_t{0});
    // The helper refusing a start (its cap, or memory) is not counted as a start.
    FakeControl g;
    g.startStatus = "denied";
    g.startCode = "rate_limit";
    ModelLifecycle m2(c, g, nullptr, nullptr);
    m2.setClock([&] { return t; });
    CHECK(!m2.acquire(why, rec));
    CHECK_EQ(m2.keepAliveMs(), int64_t{0});
}

int main() {
    keepAlivePolicy();
    pendingWorkKeepsModel();
    adaptiveFollowsGaps();
    startBudgetHolds();
    unmanaged();
    admissionStartReuseIdle();
    idleUnload();
    failuresBackOff();
    crashedServerRestarted();
    cancelledLoad();
    return edgeagent::test::finish();
}
