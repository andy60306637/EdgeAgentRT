#include "edgeagent/ipc/worker.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace edgeagent::ipc {

WorkerProcess::~WorkerProcess() {
    stop(500);
}

bool WorkerProcess::start(const std::vector<std::string>& argv, std::string& error) {
    if (argv.empty()) {
        error = "empty worker command";
        return false;
    }
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
        error = std::string("socketpair: ") + std::strerror(errno);
        return false;
    }
    // Prepare everything that allocates before fork (the child only calls
    // async-signal-safe functions).
    std::vector<char*> args;
    args.reserve(argv.size() + 1);
    for (const auto& a : argv) args.push_back(const_cast<char*>(a.c_str()));
    args.push_back(nullptr);

    const pid_t pid = fork();
    if (pid < 0) {
        error = std::string("fork: ") + std::strerror(errno);
        close(sv[0]);
        close(sv[1]);
        return false;
    }
    if (pid == 0) {
        // Child: the worker's end becomes fd 3 (dup2 clears close-on-exec).
        if (sv[1] == 3) {
            const int flags = fcntl(3, F_GETFD);
            fcntl(3, F_SETFD, flags & ~FD_CLOEXEC);
        } else if (dup2(sv[1], 3) < 0) {
            _exit(126);
        }
        // agentd blocks SIGTERM/SIGINT and ignores SIGPIPE; both survive exec, so reset them.
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, nullptr);
        signal(SIGPIPE, SIG_DFL);
        execvp(args[0], args.data());
        _exit(127);
    }
    close(sv[1]);
    fd_ = sv[0];
    pid_ = pid;
    return true;
}

std::string WorkerProcess::stop(int64_t graceMs) {
    if (fd_ >= 0) {
        close(fd_);
        fd_ = -1;
    }
    if (pid_ <= 0) return "not running";
    const pid_t pid = pid_;
    pid_ = -1;
    auto reap = [&](int64_t waitMs, int& status) {
        const int64_t end = monotonicMs() + waitMs;
        for (;;) {
            const pid_t r = waitpid(pid, &status, WNOHANG);
            if (r == pid) return true;
            if (r < 0) return true;  // already reaped
            if (monotonicMs() >= end) return false;
            usleep(10000);
        }
    };
    int status = 0;
    std::string how = "exited";
    if (!reap(graceMs, status)) {
        kill(pid, SIGTERM);
        how = "terminated";
        if (!reap(1000, status)) {
            kill(pid, SIGKILL);
            how = "killed";
            reap(1000, status);
        }
    }
    if (WIFEXITED(status)) return how + " status=" + std::to_string(WEXITSTATUS(status));
    if (WIFSIGNALED(status)) return how + " signal=" + std::to_string(WTERMSIG(status));
    return how;
}

ExchangeResult WorkerChannel::exchange(const Json& request, int64_t deadlineMs) {
    ExchangeResult out;
    const std::string* taskId = request.findString("task_id");
    const Json* step = request.find("step");
    const std::string payload = request.dump();
    if (payload.size() > kMaxFrameBytes) {
        out.status = IoStatus::kProtocolError;
        out.error = "request exceeds frame limit";
        return out;
    }
    out.status = writeFrame(fd_, payload, deadlineMs, cancel_);
    if (out.status != IoStatus::kOk) {
        out.error = out.status == IoStatus::kCancelled ? "cancelled" : "write failed";
        return out;
    }
    for (;;) {
        std::string frame;
        out.status = readFrame(fd_, decoder_, frame, deadlineMs, cancel_);
        if (out.status != IoStatus::kOk) {
            out.error = out.status == IoStatus::kCancelled ? "cancelled" : "read failed";
            return out;
        }
        JsonParseResult parsed = parseJson(frame);
        if (!parsed.ok || !parsed.value.isObject()) {
            out.status = IoStatus::kProtocolError;
            out.error = parsed.ok ? "reply is not an object" : "invalid JSON: " + parsed.error;
            return out;
        }
        const std::string* rTask = parsed.value.findString("task_id");
        const Json* rStep = parsed.value.find("step");
        const bool matches = taskId && step && rTask && rStep && rStep->isInt() && step->isInt() &&
                             *rTask == *taskId && rStep->asInt() == step->asInt();
        if (!matches) {
            ++out.stale_dropped;  // late reply to an earlier step, or a confused worker
            continue;
        }
        out.reply = std::move(parsed.value);
        return out;
    }
}

ExchangeResult SpawningChannel::exchange(const Json& request, int64_t deadlineMs) {
    if (!attempted_) {
        if (cancel_ && cancel_->cancelled()) {
            ExchangeResult r;
            r.status = IoStatus::kCancelled;
            r.error = "cancelled before the worker was started";
            return r;
        }
        if (refused_ || (preStart_ && !preStart_(startError_))) {
            refused_ = true;
            ExchangeResult r;
            r.status = IoStatus::kIoError;
            r.error = "model unavailable: " + startError_;
            r.model_unavailable = true;
            return r;
        }
        attempted_ = true;
        const bool ok = process_.start(argv_, startError_);
        if (ok) channel_ = std::make_unique<WorkerChannel>(process_.fd(), cancel_);
        if (onStart_) onStart_(ok, process_.pid(), startError_);
    }
    if (!channel_) {
        ExchangeResult r;
        r.status = IoStatus::kIoError;
        r.error = "worker start failed: " + startError_;
        return r;
    }
    return channel_->exchange(request, deadlineMs);
}

std::string SpawningChannel::stop(int64_t graceMs) {
    if (!attempted_) return "";
    channel_.reset();
    return process_.stop(graceMs);
}

}  // namespace edgeagent::ipc
