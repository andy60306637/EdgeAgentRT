#pragma once

// sd_notify(3) protocol without libsystemd (T09): datagrams to $NOTIFY_SOCKET.
// A no-op outside systemd (no NOTIFY_SOCKET). The watchdog interval comes from
// $WATCHDOG_USEC, honoured only when $WATCHDOG_PID is unset or is this process.
//
// The constructor removes NOTIFY_SOCKET and WATCHDOG_* from the environment (like
// sd_notify(unset_environment=1)). Otherwise every child (systemctl, the ai-worker)
// inherits the socket and can talk to systemd as agentd. On the device, systemctl
// children did send notifications. A child that sent WATCHDOG=1 would keep a stalled
// agentd alive. Construct it before any thread starts: unsetenv is not thread-safe.

#include <cstdint>
#include <string>

namespace edgeagent::runtime {

class SystemdNotifier {
public:
    SystemdNotifier();  // reads the environment
    ~SystemdNotifier();
    SystemdNotifier(const SystemdNotifier&) = delete;
    SystemdNotifier& operator=(const SystemdNotifier&) = delete;

    bool enabled() const { return fd_ >= 0; }
    int64_t watchdogMs() const { return watchdogMs_; }  // 0 = no watchdog requested
    // e.g. "READY=1", "WATCHDOG=1", "STOPPING=1", "STATUS=...". Returns false if not sent.
    bool send(const std::string& message);

private:
    int fd_ = -1;
    std::string path_;  // '\0'-prefixed for an abstract socket
    int64_t watchdogMs_ = 0;
};

}  // namespace edgeagent::runtime
