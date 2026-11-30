#include "edgeagent/ipc/frame.hpp"

#include "edgeagent/ipc/cancel.hpp"

#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>

namespace edgeagent::ipc {

int64_t monotonicMs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

const char* ioStatusName(IoStatus status) {
    switch (status) {
        case IoStatus::kOk: return "ok";
        case IoStatus::kTimeout: return "timeout";
        case IoStatus::kEof: return "eof";
        case IoStatus::kProtocolError: return "protocol_error";
        case IoStatus::kIoError: return "io_error";
        case IoStatus::kCancelled: return "cancelled";
    }
    return "unknown";
}

std::string encodeFrame(std::string_view payload) {
    if (payload.empty() || payload.size() > kMaxFrameBytes) return {};
    const auto n = static_cast<uint32_t>(payload.size());
    std::string out;
    out.reserve(4 + payload.size());
    out += static_cast<char>((n >> 24) & 0xFF);
    out += static_cast<char>((n >> 16) & 0xFF);
    out += static_cast<char>((n >> 8) & 0xFF);
    out += static_cast<char>(n & 0xFF);
    out.append(payload);
    return out;
}

bool FrameDecoder::feed(const char* data, size_t size) {
    if (failed_) return false;
    buffer_.append(data, size);
    while (buffer_.size() >= 4) {
        const auto b = [&](size_t i) { return static_cast<uint32_t>(static_cast<unsigned char>(buffer_[i])); };
        const uint32_t n = (b(0) << 24) | (b(1) << 16) | (b(2) << 8) | b(3);
        if (n == 0 || n > kMaxFrameBytes) {
            failed_ = true;
            buffer_.clear();
            return false;
        }
        if (buffer_.size() < 4 + static_cast<size_t>(n)) break;
        frames_.push_back(buffer_.substr(4, n));
        buffer_.erase(0, 4 + static_cast<size_t>(n));
    }
    return true;
}

bool FrameDecoder::pop(std::string& payload) {
    if (frames_.empty()) return false;
    payload = std::move(frames_.front());
    frames_.pop_front();
    return true;
}

namespace {

// Waits for `events` on fd until the absolute deadline.
// 1 = ready, 0 = timeout, -1 = error, 2 = cancelled.
int waitFd(int fd, short events, int64_t deadlineMs, const CancelToken* cancel) {
    for (;;) {
        if (cancel && cancel->cancelled()) return 2;
        const int64_t left = deadlineMs - monotonicMs();
        if (left <= 0) return 0;
        pollfd p[2] = {{fd, events, 0}, {cancel ? cancel->fd() : -1, POLLIN, 0}};
        const nfds_t n = (cancel && cancel->fd() >= 0) ? 2 : 1;
        // Without an eventfd, wake periodically to notice cancelled().
        const int64_t slice = (cancel && n == 1) ? 50 : 60000;
        const int r = poll(p, n, static_cast<int>(left > slice ? slice : left));
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) continue;  // re-check the deadline
        if (n == 2 && (p[1].revents & POLLIN)) return 2;
        return 1;
    }
}

}  // namespace

IoStatus writeFrame(int fd, std::string_view payload, int64_t deadlineMs, const CancelToken* cancel) {
    const std::string frame = encodeFrame(payload);
    if (frame.empty()) return IoStatus::kProtocolError;
    size_t off = 0;
    while (off < frame.size()) {
        const int w = waitFd(fd, POLLOUT, deadlineMs, cancel);
        if (w == 2) return IoStatus::kCancelled;
        if (w == 0) return IoStatus::kTimeout;
        if (w < 0) return IoStatus::kIoError;
        const ssize_t n = send(fd, frame.data() + off, frame.size() - off, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return (errno == EPIPE || errno == ECONNRESET) ? IoStatus::kEof : IoStatus::kIoError;
        }
        off += static_cast<size_t>(n);
    }
    return IoStatus::kOk;
}

IoStatus readFrame(int fd, FrameDecoder& decoder, std::string& payload, int64_t deadlineMs,
                   const CancelToken* cancel) {
    for (;;) {
        if (decoder.pop(payload)) return IoStatus::kOk;
        if (decoder.failed()) return IoStatus::kProtocolError;
        const int w = waitFd(fd, POLLIN, deadlineMs, cancel);
        if (w == 2) return IoStatus::kCancelled;
        if (w == 0) return IoStatus::kTimeout;
        if (w < 0) return IoStatus::kIoError;
        char buf[8192];
        const ssize_t n = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return errno == ECONNRESET ? IoStatus::kEof : IoStatus::kIoError;
        }
        if (n == 0) return IoStatus::kEof;  // includes EOF in the middle of a frame
        if (!decoder.feed(buf, static_cast<size_t>(n))) return IoStatus::kProtocolError;
    }
}

}  // namespace edgeagent::ipc
