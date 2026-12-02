#pragma once

// The peer_connection_anomaly decision (C1, F14), from a connection trace of one service port.
// Pure, no I/O; the connection monitor feeds it.
//
// Raised once per finding:
//   stale_connection_reset  always (the peer used a connection this host no longer knew);
//   connection_refused      only when a refusal came after the service had become ready, i.e. the
//                           service stopped listening while systemd saw it active. Refusals before
//                           readiness are normal at boot (the peer is faster) and stay in the timeline.
// peer_reset and local_reset are not raised: many clients close with a RST.

#include <cstdint>
#include <set>
#include <string>
#include <vector>

#include "edgeagent/json.hpp"

namespace edgeagent::investigate {

// Reads `Tcp: OutRsts` from a /proc/net/snmp text; -1 when absent.
int64_t outRstsFromSnmp(const std::string& snmp);

class ConnAnomalyDetector {
public:
    // `readyBootMs`: when the unit became active, in ms since boot (-1 = unknown: refusals are not
    // raised). Returns event bodies, one per new finding.
    std::vector<Json> feed(const Json& trace, int port, const std::string& unit, int64_t readyBootMs);

private:
    std::set<std::string> reported_;
};

}  // namespace edgeagent::investigate
