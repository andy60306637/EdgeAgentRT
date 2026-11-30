// M2-2: every blocking wait in agentd returns promptly once the CancelToken fires,
// long before its own deadline.

#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "check.hpp"
#include "edgeagent/ipc/cancel.hpp"
#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/ipc/worker.hpp"
#include "edgeagent/tools/registry.hpp"

using namespace edgeagent;
using namespace edgeagent::ipc;

namespace {

constexpr int64_t kCancelAfterMs = 100;
constexpr int64_t kPromptMs = 600;  // generous for sanitizer builds; real waits would be 1-30 s

// Runs `fn` while another thread cancels `token` after kCancelAfterMs; returns elapsed ms.
template <typename Fn>
int64_t elapsedWithCancel(CancelToken& token, Fn fn) {
    std::thread canceller([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(kCancelAfterMs));
        token.cancel();
    });
    const int64_t t0 = monotonicMs();
    fn();
    const int64_t ms = monotonicMs() - t0;
    canceller.join();
    return ms;
}

}  // namespace

static void tokenBasics() {
    CancelToken t;
    CHECK(!t.cancelled());
    CHECK(t.fd() >= 0);
    CHECK(t.sleepUntil(monotonicMs() + 30));  // not cancelled: full sleep, returns true
    bool slept = true;
    const int64_t ms = elapsedWithCancel(t, [&] { slept = t.sleepUntil(monotonicMs() + 30000); });
    CHECK(!slept);
    CHECK(ms >= kCancelAfterMs - 5 && ms < kPromptMs);
    t.cancel();  // idempotent
    CHECK(t.cancelled());
    CHECK(!t.sleepUntil(monotonicMs() + 1000));  // already cancelled: returns at once
    CHECK(sleepUntil(monotonicMs() + 20, nullptr));  // the free function without a token
}

static void frameRead() {
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0);
    CancelToken t;
    FrameDecoder d;
    std::string payload;
    IoStatus st = IoStatus::kOk;
    const int64_t ms = elapsedWithCancel(t, [&] { st = readFrame(sv[0], d, payload, monotonicMs() + 30000, &t); });
    CHECK(st == IoStatus::kCancelled);
    CHECK(ms < kPromptMs);
    CHECK_EQ(std::string(ioStatusName(st)), std::string("cancelled"));
    // Once cancelled, writes return at once too.
    CHECK(writeFrame(sv[0], "{}", monotonicMs() + 30000, &t) == IoStatus::kCancelled);
    close(sv[0]);
    close(sv[1]);
}

static void workerExchange() {
    // `sleep 30` never answers: without cancellation this exchange would wait 10 s.
    CancelToken t;
    SpawningChannel ch({"sleep", "30"}, nullptr, &t);
    Json req = Json::object();
    req.set("task_id", Json::string("t")).set("step", Json::integer(1));
    ExchangeResult r;
    const int64_t ms = elapsedWithCancel(t, [&] { r = ch.exchange(req, monotonicMs() + 10000); });
    CHECK(r.status == IoStatus::kCancelled);
    CHECK(ms < kPromptMs);
    CHECK(!ch.stop(100).empty());

    // Cancelled before the first exchange: the worker is never started.
    CancelToken done;
    done.cancel();
    int starts = 0;
    SpawningChannel lazy({"sleep", "30"}, [&](bool, pid_t, const std::string&) { ++starts; }, &done);
    CHECK(lazy.exchange(req, monotonicMs() + 10000).status == IoStatus::kCancelled);
    CHECK_EQ(starts, 0);
    CHECK(!lazy.started());
}

static void toolSampling() {
    // get_process_stats samples for 1 s; cancellation cuts it short.
    CancelToken t;
    tools::ToolExecutor exec("/proc", nullptr, &t);
    Json args = Json::object();
    args.set("sort_by", Json::string("cpu")).set("limit", Json::integer(3));
    tools::ToolResult r;
    const int64_t ms = elapsedWithCancel(t, [&] { r = exec.run("get_process_stats", args, monotonicMs() + 10000); });
    CHECK_EQ(r.status, std::string("cancelled"));
    CHECK(ms < kPromptMs);

    // Without a token the same tool still works (regression guard).
    tools::ToolExecutor plain("/proc", nullptr);
    Json snap = Json::object();
    snap.set("sample_ms", Json::integer(100));
    CHECK_EQ(plain.run("get_system_snapshot", snap, monotonicMs() + 5000).status, std::string("ok"));
}

static void systemctlHang() {
    // A "systemctl" that hangs for 30 s: cancellation kills it and returns at once.
    char path[] = "/tmp/edgeagent-test-systemctl-XXXXXX";
    const int fd = mkstemp(path);
    CHECK(fd >= 0);
    const std::string script = "#!/bin/sh\nexec sleep 30\n";
    CHECK(write(fd, script.data(), script.size()) == static_cast<ssize_t>(script.size()));
    close(fd);
    chmod(path, 0700);
    CancelToken t;
    tools::SystemctlQuery q(path, &t);
    tools::ToolResult r;
    const int64_t ms = elapsedWithCancel(t, [&] { r = q.query("edgeagent-demo-worker.service", monotonicMs() + 20000); });
    CHECK_EQ(r.status, std::string("cancelled"));
    CHECK(ms < kPromptMs);
    unlink(path);
}

int main() {
    tokenBasics();
    frameRead();
    workerExchange();
    toolSampling();
    systemctlHang();
    return edgeagent::test::finish();
}
