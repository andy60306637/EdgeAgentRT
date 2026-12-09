#pragma once

// Read-only system probes for anomaly investigation (C1): network, storage, video, time, kernel log.
//
// Each probe returns {"status": "normal" | "abnormal", "findings": [short sentences], ...data}.
// "abnormal" is decided here, by fixed thresholds, so the rule assessment and grounding can rely on
// it: a report may rule an area out only with a probe of that area that came back normal.
//
// The probes read only /sys, /proc, /dev, /run and statvfs; the kernel log comes from the journal
// (fixed argv). Roots and the two kernel queries are injectable for tests.

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "edgeagent/ipc/cancel.hpp"
#include "edgeagent/json.hpp"

namespace edgeagent::investigate {

struct ProbeEnv {
    std::string sysRoot = "/sys";
    std::string procRoot = "/proc";
    std::string devRoot = "/dev";
    std::string runRoot = "/run";
    // IPv4/IPv6 addresses of an interface (default: getifaddrs).
    std::function<std::vector<std::string>(const std::string& iface)> addresses;
    // Kernel clock state: 1 = synchronised, 0 = not, -1 = unknown (default: adjtimex, read only).
    std::function<int()> kernelClockSynced;
    // Wall clock in seconds (default: time()).
    std::function<int64_t()> wallClockS;
    std::string journalctl = "journalctl";
    const ipc::CancelToken* cancel = nullptr;
};

// Link, carrier, addresses, error counters of `iface`; the default route; whether each of `ports`
// is listening (TCP, IPv4 or IPv6) and the listener's uid. Abnormal: interface missing, down, no
// carrier or no address, or a port held by a uid other than `ownerUid` (the application's user; -1:
// not known, not checked), as `held_by_other`. A port nobody listens on is reported as a finding but
// is the application's state, not a network problem.
Json probeNetwork(const ProbeEnv& env, const std::string& iface, const std::vector<int>& ports, long ownerUid = -1);

// Free space and inodes of each path (statvfs), read-only or not, its mount. Abnormal: a path
// missing, read-only, under 5 % or 16 MiB free, or under 5 % inodes free.
Json probeStorage(const ProbeEnv& env, const std::vector<std::string>& paths);

// Video devices (/sys/class/video4linux: node, name) and, when `cameraI2c` is set (e.g. "7-0010"),
// whether that I2C device exists and has a driver bound. Abnormal: no video device, or the camera's
// I2C device missing or unbound.
Json probeVideo(const ProbeEnv& env, const std::string& cameraI2c);

// Clock synchronisation (systemd-timesyncd's flag file and the kernel's state), RTC time against the
// system clock, time since boot. Abnormal: not synchronised, or RTC and system clock more than 60 s
// apart, or the system clock before `minWallS` (the build time: the clock cannot be right).
Json probeTime(const ProbeEnv& env, int64_t minWallS);

// Kernel messages of the current boot matching `area` (network, storage, video, memory, time, any), the newest
// `maxLines`. Untrusted text. Abnormal: a matching line reports an error, a failure, a timeout or an
// out-of-memory kill.
// Only lines at or after `sinceMs` (since boot) can make it abnormal; earlier ones are context.
Json probeKernelLog(const ProbeEnv& env, const std::string& area, int maxLines, int64_t sinceMs, int64_t deadlineMs);

// The area words used to classify text (log templates, kernel lines): "network", "storage",
// "video", "memory", "time". Several may match.
std::vector<std::string> areasOf(const std::string& text);

// Adds a word that marks an area in areasOf, for names only the application's configuration knows
// (its network interface, e.g. "sim0"; the stem "sim" too, since log templates replace numbers).
// Call before any thread uses areasOf (agentd does it while loading apps.d).
void addAreaWord(const std::string& area, const std::string& word);
// The same for a phrase matched as a substring, such as a storage path from apps.d
// ("/var/lib/edgeagent-simapp"); phrases shorter than 4 characters ("/") are ignored.
void addAreaPhrase(const std::string& area, const std::string& phrase);

}  // namespace edgeagent::investigate
