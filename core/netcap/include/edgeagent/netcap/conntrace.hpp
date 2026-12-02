#pragma once

// Connection timeline for one local TCP service port (F14), from captured headers.
//
// The output is deterministic evidence for agentd and the report, not a diagnosis. Per peer
// connection it lists what happened (SYN, SYN-ACK, TLS ClientHello, data, FIN, RST, in which
// direction) and how it began: with a SYN, or midstream (already open when the capture saw it).
//
// Findings it names:
//   stale_connection_reset  the peer sent on a connection this host no longer knows (its first
//                           packets arrive midstream and this host's only answer is RST), e.g.
//                           after this host rebooted and the peer did not notice. Reports when the
//                           peer's first stale packet arrived, how many it sent, when this host
//                           reset it, and when the same peer opened a new connection.
//   connection_refused      SYNs answered with RST: nothing was listening on the port yet.
//   peer_reset              the peer aborted an established connection (RST in).
//   local_reset             this host aborted an established connection (RST out, not stale).
//
// Times are seconds relative to boot when the boot time is known (from the capture daemon's
// metadata), else relative to the first packet in the capture.

#include "edgeagent/json.hpp"
#include "edgeagent/netcap/pcap.hpp"

#include <cstdint>
#include <vector>

namespace edgeagent::netcap {

struct TraceOptions {
    uint16_t servicePort = 0;
    int64_t bootRealtimeUs = 0;    // CLOCK_REALTIME at boot; 0 = unknown
    int64_t captureStartUs = 0;    // when the capture began; 0 = first packet
    size_t maxConnections = 32;    // newest connections kept in the output
    size_t maxEventsPerConnection = 24;
};

Json traceConnections(const std::vector<Packet>& packets, const TraceOptions& options);

}  // namespace edgeagent::netcap
