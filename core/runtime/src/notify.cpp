#include "edgeagent/runtime/notify.hpp"

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <cstring>

namespace edgeagent::runtime {

namespace {

void unsetEnvironment() {
    unsetenv("NOTIFY_SOCKET");
    unsetenv("WATCHDOG_USEC");
    unsetenv("WATCHDOG_PID");
}

}  // namespace

SystemdNotifier::SystemdNotifier() {
    const char* sock = std::getenv("NOTIFY_SOCKET");
    if (!sock || (sock[0] != '/' && sock[0] != '@') || std::strlen(sock) >= sizeof(sockaddr_un::sun_path)) {
        unsetEnvironment();
        return;
    }
    path_ = sock;
    if (path_[0] == '@') path_[0] = '\0';  // abstract namespace
    fd_ = socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    const char* usec = std::getenv("WATCHDOG_USEC");
    const char* wpid = std::getenv("WATCHDOG_PID");
    if (usec && (!wpid || std::strtol(wpid, nullptr, 10) == static_cast<long>(getpid()))) {
        const long long us = std::strtoll(usec, nullptr, 10);
        if (us > 0) watchdogMs_ = us / 1000;
    }
    unsetEnvironment();
}

SystemdNotifier::~SystemdNotifier() {
    if (fd_ >= 0) close(fd_);
}

bool SystemdNotifier::send(const std::string& message) {
    if (fd_ < 0) return false;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path_.data(), path_.size());
    const socklen_t len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path_.size());
    for (;;) {
        const ssize_t n = sendto(fd_, message.data(), message.size(), MSG_NOSIGNAL, reinterpret_cast<sockaddr*>(&addr), len);
        if (n >= 0) return true;
        if (errno != EINTR) return false;
    }
}

}  // namespace edgeagent::runtime
