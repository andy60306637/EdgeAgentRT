#pragma once

// IPC framing v1 (schemas/ipc/frame.md): 4-byte big-endian length + UTF-8 JSON,
// payload 1..65536 bytes. All blocking I/O takes an absolute CLOCK_MONOTONIC
// deadline in milliseconds, so a slow or hung peer can never stall the caller.

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <string_view>

namespace edgeagent::ipc {

constexpr size_t kMaxFrameBytes = 65536;

int64_t monotonicMs();

enum class IoStatus { kOk, kTimeout, kEof, kProtocolError, kIoError, kCancelled };

class CancelToken;
const char* ioStatusName(IoStatus status);

// Returns the 4-byte header followed by the payload. The caller must keep
// payload.size() within 1..kMaxFrameBytes (encodeFrame returns "" otherwise).
std::string encodeFrame(std::string_view payload);

// Incremental decoder: feed bytes as they arrive (any split), pop whole frames.
class FrameDecoder {
public:
    // false on a protocol error (length 0 or > kMaxFrameBytes); the decoder
    // stays in the error state and the connection must be closed.
    bool feed(const char* data, size_t size);
    bool pop(std::string& payload);
    bool failed() const { return failed_; }
    // Bytes buffered for an incomplete frame (EOF mid-frame detection).
    size_t pending() const { return buffer_.size(); }

private:
    std::string buffer_;
    std::deque<std::string> frames_;
    bool failed_ = false;
};

// Writes one whole frame (send with MSG_NOSIGNAL: a dead peer yields kEof/kIoError,
// never SIGPIPE).
// With a CancelToken, a cancel() during the wait returns kCancelled at once.
IoStatus writeFrame(int fd, std::string_view payload, int64_t deadlineMs, const CancelToken* cancel = nullptr);

// Returns the next frame, reading more from fd as needed.
IoStatus readFrame(int fd, FrameDecoder& decoder, std::string& payload, int64_t deadlineMs,
                   const CancelToken* cancel = nullptr);

}  // namespace edgeagent::ipc
