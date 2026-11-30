#include "edgeagent/ipc/cancel.hpp"

#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>

#include "edgeagent/ipc/frame.hpp"

namespace edgeagent::ipc {

CancelToken::CancelToken() : fd_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {}

CancelToken::~CancelToken() {
    if (fd_ >= 0) close(fd_);
}

void CancelToken::cancel() {
    if (cancelled_.exchange(true, std::memory_order_acq_rel)) return;
    if (fd_ >= 0) {
        const uint64_t one = 1;
        // Never read back: the fd stays readable for every later poll.
        while (write(fd_, &one, sizeof(one)) < 0 && errno == EINTR) {
        }
    }
}

bool CancelToken::sleepUntil(int64_t deadlineMs) const {
    for (;;) {
        if (cancelled()) return false;
        const int64_t left = deadlineMs - monotonicMs();
        if (left <= 0) return true;
        const int slice = static_cast<int>(left > 1000 ? 1000 : left);
        if (fd_ >= 0) {
            pollfd p{fd_, POLLIN, 0};
            if (poll(&p, 1, slice) < 0 && errno != EINTR) usleep(1000);
        } else {
            usleep(static_cast<useconds_t>(slice > 50 ? 50 : slice) * 1000);
        }
    }
}

bool sleepUntil(int64_t deadlineMs, const CancelToken* token) {
    if (token) return token->sleepUntil(deadlineMs);
    for (;;) {
        const int64_t left = deadlineMs - monotonicMs();
        if (left <= 0) return true;
        usleep(static_cast<useconds_t>(left > 100 ? 100 : left) * 1000);
    }
}

}  // namespace edgeagent::ipc
