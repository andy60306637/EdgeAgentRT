#include "edgeagent/runtime/model_lifecycle.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "edgeagent/ipc/frame.hpp"

namespace edgeagent::runtime {

namespace {

Json str(const std::string& s) { return Json::string(s); }

std::string nonceHex() {
    std::ifstream f("/dev/urandom", std::ios::binary);
    static const char* hex = "0123456789abcdef";
    std::string out;
    for (int i = 0; i < 16 && f; ++i) {
        const int c = f.get();
        if (c < 0) break;
        out.push_back(hex[(c >> 4) & 0xf]);
        out.push_back(hex[c & 0xf]);
    }
    return out;
}

}  // namespace

bool httpHealthOk(int port, int64_t deadlineMs, const ipc::CancelToken* cancel) {
    const int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return false;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bool ok = false;
    auto wait = [&](short events) {
        for (;;) {
            if (cancel && cancel->cancelled()) return false;
            const int64_t left = deadlineMs - ipc::monotonicMs();
            if (left <= 0) return false;
            pollfd p{fd, events, 0};
            const int r = poll(&p, 1, static_cast<int>(std::min<int64_t>(left, 200)));
            if (r < 0 && errno != EINTR) return false;
            if (r > 0) return (p.revents & (events | POLLHUP | POLLERR)) != 0;
        }
    };
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 && errno != EINPROGRESS) {
        close(fd);
        return false;
    }
    int soErr = 0;
    socklen_t len = sizeof(soErr);
    if (wait(POLLOUT) && getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &len) == 0 && soErr == 0) {
        const std::string req = "GET /health HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n";
        if (send(fd, req.data(), req.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(req.size())) {
            std::string resp;
            while (resp.size() < 64 && wait(POLLIN)) {
                char buf[256];
                const ssize_t n = recv(fd, buf, sizeof(buf), 0);
                if (n <= 0) break;
                resp.append(buf, static_cast<size_t>(n));
            }
            // "HTTP/1.1 200 OK"
            const size_t sp = resp.find(' ');
            ok = resp.compare(0, 5, "HTTP/") == 0 && sp != std::string::npos && resp.compare(sp + 1, 3, "200") == 0;
        }
    }
    close(fd);
    return ok;
}

HelperModelControl::HelperModelControl(recovery::ActionExecutor& executor, int port, std::string procRoot)
    : executor_(executor), port_(port), procRoot_(std::move(procRoot)) {}

Json HelperModelControl::request(const char* type, int64_t deadlineMs) {
    Json r = Json::object();
    const std::string id = "model-" + std::to_string(ipc::monotonicMs()) + "-" + std::to_string(++seq_);
    r.set("version", Json::integer(1)).set("type", str(type)).set("action_id", str(id));
    r.set("task_id", str("lifecycle")).set("nonce", str(nonceHex()));
    return executor_.execute(r, deadlineMs);
}

Json HelperModelControl::start(int64_t deadlineMs) { return request("start_model", deadlineMs); }
Json HelperModelControl::stop(int64_t deadlineMs) { return request("stop_model", deadlineMs); }
bool HelperModelControl::healthy(int64_t deadlineMs) { return httpHealthOk(port_, deadlineMs, nullptr); }

int64_t HelperModelControl::memAvailableMib() {
    std::ifstream f(procRoot_ + "/meminfo");
    std::string key, unit;
    int64_t kb = 0;
    while (f >> key >> kb >> unit) {
        if (key == "MemAvailable:") return kb / 1024;
    }
    return -1;
}

int64_t keepAliveFor(const ModelConfig& c, const std::deque<int64_t>& gaps, int startsLastHour) {
    if (startsLastHour * 2 >= c.startsPerHour) return c.maxKeepAliveMs;
    if (gaps.empty()) return c.minKeepAliveMs;
    std::vector<int64_t> v(gaps.begin(), gaps.end());
    std::sort(v.begin(), v.end());
    const size_t n = v.size();
    const int64_t median = n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
    const int64_t want = median + median / 2;
    if (want > c.maxKeepAliveMs) return c.minKeepAliveMs;
    return std::max(want, c.minKeepAliveMs);
}

ModelLifecycle::ModelLifecycle(ModelConfig config, ModelControl& control, std::function<void(const Json&)> trace,
                               const ipc::CancelToken* cancel)
    : config_(config), control_(control), trace_(std::move(trace)), cancel_(cancel) {
    nextBackoffMs_ = config_.backoffMs;
}

void ModelLifecycle::traceRecord(const char* kind, Json record) {
    if (!trace_) return;
    record.set("kind", str(kind));
    trace_(record);
}

void ModelLifecycle::fail(const std::string& why) {
    state_ = State::kBackoff;
    backoffUntilMs_ = ipc::monotonicMs() + nextBackoffMs_;
    Json t = Json::object();
    t.set("why", str(why)).set("backoff_ms", Json::integer(nextBackoffMs_));
    traceRecord("model_backoff", std::move(t));
    nextBackoffMs_ = std::min(nextBackoffMs_ * 2, config_.maxBackoffMs);
}

bool ModelLifecycle::acquire(std::string& reason, Json& record) {
    record = Json::object();
    record.set("managed", Json::boolean(config_.managed));
    if (!config_.managed) return true;
    const int64_t t0 = ipc::monotonicMs();
    if (lastReleaseMs_ >= 0) {
        const int64_t gap = std::max<int64_t>(0, now() - lastReleaseMs_);
        gaps_.push_back(gap);
        if (gaps_.size() > kGapHistory) gaps_.pop_front();
        record.set("idle_gap_ms", Json::integer(gap));
        lastReleaseMs_ = -1;
    }
    auto done = [&](bool ok, const std::string& action, const std::string& why) {
        record.set("action", str(action)).set("ms", Json::integer(ipc::monotonicMs() - t0));
        if (!why.empty()) record.set("detail", str(why));
        if (ok) {
            inUse_ = true;
        } else {
            reason = action + (why.empty() ? "" : ": " + why);
        }
        traceRecord("model_acquire", record);
        return ok;
    };
    if (state_ == State::kReady) {
        if (control_.healthy(t0 + 3000)) return done(true, "reused", "");
        // Crashed or hung since the last task: clean up, then try one fresh start below.
        Json t = Json::object();
        t.set("why", str("model stopped answering /health"));
        traceRecord("model_unhealthy", std::move(t));
        control_.stop(t0 + 20000);
        state_ = State::kUnloaded;
    }
    if (state_ == State::kBackoff) {
        if (t0 < backoffUntilMs_) {
            return done(false, "backoff", std::to_string((backoffUntilMs_ - t0) / 1000) + " s left after a failed start");
        }
        state_ = State::kUnloaded;
    }
    // Admission: the model's footprint plus a margin must fit in what is available now.
    const int64_t avail = control_.memAvailableMib();
    record.set("mem_available_mib", Json::integer(avail));
    const int64_t need = config_.needMib + config_.marginMib;
    if (avail >= 0 && avail < need) {
        return done(false, "admission_denied",
                    "MemAvailable " + std::to_string(avail) + " MiB < " + std::to_string(config_.needMib) +
                        " MiB model + " + std::to_string(config_.marginMib) + " MiB margin");
    }
    Json r = control_.start(ipc::monotonicMs() + 40000);
    record.set("helper", r);
    const std::string hs = r.findString("status") ? *r.findString("status") : "error";
    const std::string code = r.findString("code") ? *r.findString("code") : "";
    // The helper counts every start it accepted towards its hourly cap, whether or not it loaded.
    if (hs != "denied") starts_.push_back(now());
    if (hs != "done") {
        // The helper's own memory check refusing is admission, not a failure to back off from.
        if (code == "precondition_failed") return done(false, "admission_denied", "helper: " + code);
        fail("start: " + hs + "/" + code);
        return done(false, "start_failed", hs + "/" + code);
    }
    const int64_t deadline = ipc::monotonicMs() + config_.loadTimeoutMs;
    while (ipc::monotonicMs() < deadline) {
        if (control_.healthy(std::min(deadline, ipc::monotonicMs() + 2000))) {
            state_ = State::kReady;
            nextBackoffMs_ = config_.backoffMs;
            lastUseMs_ = now();
            return done(true, code == "already_running" ? "adopted" : "started", "");
        }
        if (!ipc::sleepUntil(ipc::monotonicMs() + 500, cancel_)) {
            control_.stop(ipc::monotonicMs() + 20000);
            state_ = State::kUnloaded;
            return done(false, "cancelled", "");
        }
    }
    control_.stop(ipc::monotonicMs() + 20000);
    fail("load timeout");
    return done(false, "load_timeout", "no /health 200 within " + std::to_string(config_.loadTimeoutMs / 1000) + " s");
}

void ModelLifecycle::release() {
    if (!inUse_) return;
    inUse_ = false;
    lastUseMs_ = now();
    lastReleaseMs_ = lastUseMs_;
}

int ModelLifecycle::startsLastHour() {
    const int64_t t = now();
    while (!starts_.empty() && starts_.front() <= t - 3600000) starts_.pop_front();
    return static_cast<int>(starts_.size());
}

int64_t ModelLifecycle::keepAliveMs() const {
    if (!config_.adaptive) return config_.keepAliveMs;
    const int64_t t = now();
    int recent = 0;
    for (int64_t s : starts_) recent += s > t - 3600000;
    return keepAliveFor(config_, gaps_, recent);
}

void ModelLifecycle::tick(bool workPending) {
    startsLastHour();  // ages the start history even while nothing runs
    if (!config_.managed || state_ != State::kReady || inUse_ || workPending) return;
    if (now() - lastUseMs_ >= keepAliveMs()) unload("idle");
}

bool ModelLifecycle::unload(const std::string& why) {
    if (!config_.managed || state_ != State::kReady) return false;
    const int64_t idle = now() - lastUseMs_;
    const int64_t window = keepAliveMs();
    Json r = control_.stop(ipc::monotonicMs() + 20000);
    state_ = State::kUnloaded;
    Json t = Json::object();
    t.set("why", str(why)).set("helper", r);
    t.set("idle_ms", Json::integer(idle)).set("keepalive_ms", Json::integer(window));
    t.set("policy", str(config_.adaptive ? "adaptive" : "fixed"));
    traceRecord("model_unloaded", std::move(t));
    return true;
}

}  // namespace edgeagent::runtime
