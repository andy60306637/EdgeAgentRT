#include <sys/socket.h>
#include <unistd.h>

#include <string>
#include <thread>

#include "check.hpp"
#include "edgeagent/ipc/frame.hpp"
#include "edgeagent/ipc/worker.hpp"

using namespace edgeagent;
using namespace edgeagent::ipc;

static void decoder() {
    const std::string a = encodeFrame("{\"a\":1}");
    const std::string b = encodeFrame("[2]");
    CHECK_EQ(a.size(), 4u + 7u);
    CHECK(encodeFrame("").empty());
    CHECK(encodeFrame(std::string(kMaxFrameBytes + 1, 'x')).empty());

    // Byte-by-byte delivery of two frames.
    FrameDecoder d;
    const std::string both = a + b;
    for (char c : both) CHECK(d.feed(&c, 1));
    std::string p;
    CHECK(d.pop(p));
    CHECK_EQ(p, std::string("{\"a\":1}"));
    CHECK(d.pop(p));
    CHECK_EQ(p, std::string("[2]"));
    CHECK(!d.pop(p));
    CHECK_EQ(d.pending(), 0u);

    // Oversize and zero lengths are protocol errors; the decoder stays failed.
    FrameDecoder big;
    const char over[4] = {0x00, 0x01, 0x00, 0x01};  // 65537
    CHECK(!big.feed(over, 4));
    CHECK(big.failed());
    CHECK(!big.feed("x", 1));
    FrameDecoder zero;
    const char z[4] = {0, 0, 0, 0};
    CHECK(!zero.feed(z, 4));
}

static void socketIo() {
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    CHECK(writeFrame(sv[0], "{\"x\":1}", monotonicMs() + 1000) == IoStatus::kOk);
    FrameDecoder d;
    std::string p;
    CHECK(readFrame(sv[1], d, p, monotonicMs() + 1000) == IoStatus::kOk);
    CHECK_EQ(p, std::string("{\"x\":1}"));

    // Nothing to read: deadline respected.
    const int64_t t0 = monotonicMs();
    CHECK(readFrame(sv[1], d, p, t0 + 100) == IoStatus::kTimeout);
    CHECK(monotonicMs() - t0 >= 90);

    // EOF in the middle of a frame.
    const std::string half = encodeFrame("{\"partial\":true}").substr(0, 8);
    CHECK(write(sv[0], half.data(), half.size()) == static_cast<ssize_t>(half.size()));
    close(sv[0]);
    CHECK(readFrame(sv[1], d, p, monotonicMs() + 1000) == IoStatus::kEof);
    CHECK(d.pending() > 0u);
    // Writing to a closed peer is an error, never SIGPIPE.
    CHECK(writeFrame(sv[1], "{}", monotonicMs() + 200) != IoStatus::kOk);
    close(sv[1]);
}

static void channelDropsStale() {
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    std::thread peer([fd = sv[1]] {
        FrameDecoder d;
        std::string req;
        if (readFrame(fd, d, req, monotonicMs() + 2000) != IoStatus::kOk) return;
        writeFrame(fd, R"({"task_id":"task-1","step":1,"type":"action_proposal"})", monotonicMs() + 1000);  // stale
        writeFrame(fd, R"({"task_id":"task-9","step":2,"type":"action_proposal"})", monotonicMs() + 1000);  // other task
        writeFrame(fd, R"({"task_id":"task-1","step":2,"type":"diagnosis"})", monotonicMs() + 1000);
    });
    WorkerChannel ch(sv[0]);
    Json req = Json::object();
    req.set("task_id", Json::string("task-1")).set("step", Json::integer(2));
    ExchangeResult r = ch.exchange(req, monotonicMs() + 2000);
    peer.join();
    CHECK(r.status == IoStatus::kOk);
    CHECK_EQ(r.stale_dropped, 2u);
    CHECK_EQ(*r.reply.findString("type"), std::string("diagnosis"));

    // Invalid JSON from the peer is a protocol error, not a crash.
    std::thread bad([fd = sv[1]] {
        FrameDecoder d;
        std::string req2;
        if (readFrame(fd, d, req2, monotonicMs() + 2000) != IoStatus::kOk) return;
        writeFrame(fd, "{not json", monotonicMs() + 1000);
    });
    ExchangeResult r2 = ch.exchange(req, monotonicMs() + 2000);
    bad.join();
    CHECK(r2.status == IoStatus::kProtocolError);
    close(sv[0]);
    close(sv[1]);
}

static void workerProcess() {
    WorkerProcess w;
    std::string err;
    // `sleep` never reads fd 3, so the exchange must time out at the deadline.
    CHECK(w.start({"sleep", "30"}, err));
    CHECK(w.running());
    WorkerChannel ch(w.fd());
    Json req = Json::object();
    req.set("task_id", Json::string("t")).set("step", Json::integer(1));
    const int64_t t0 = monotonicMs();
    CHECK(ch.exchange(req, t0 + 200).status == IoStatus::kTimeout);
    const std::string how = w.stop(100);
    CHECK(how.find("terminated") == 0 || how.find("killed") == 0);
    CHECK(!w.running());

    WorkerProcess missing;
    CHECK(missing.start({"/nonexistent/worker-binary"}, err));  // exec fails in the child
    CHECK_EQ(missing.stop(1000), std::string("exited status=127"));
}

static void spawningChannel() {
    int starts = 0;
    SpawningChannel ch({"sleep", "30"}, [&](bool ok, pid_t, const std::string&) { starts += ok ? 1 : 0; });
    CHECK(!ch.started());
    CHECK_EQ(ch.stop(), std::string(""));  // never started: nothing to stop
    Json req = Json::object();
    req.set("task_id", Json::string("t")).set("step", Json::integer(1));
    CHECK(ch.exchange(req, monotonicMs() + 200).status == IoStatus::kTimeout);  // starts, then times out
    CHECK(ch.started());
    CHECK_EQ(starts, 1);
    CHECK(ch.exchange(req, monotonicMs() + 100).status == IoStatus::kTimeout);  // no second start
    CHECK_EQ(starts, 1);
    CHECK(!ch.stop(100).empty());

    // A worker that cannot run: the exchange fails instead of hanging.
    SpawningChannel bad({"/nonexistent/worker-binary"}, nullptr);
    CHECK(bad.exchange(req, monotonicMs() + 2000).status != IoStatus::kOk);
    bad.stop(1000);
}

int main() {
    spawningChannel();
    decoder();
    socketIo();
    channelDropsStale();
    workerProcess();
    return edgeagent::test::finish();
}
