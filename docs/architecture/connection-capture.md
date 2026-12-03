# Connection capture and timeline (F14)

Status: implemented 2026-12-02 (capture daemon, analyser, CLI). Used by agentd since 2026-12-03 (C1, `docs/design/anomaly-investigation.md`).

## Why

F14 is a peer that keeps using a connection this host no longer has, for example after this host
rebooted. The app log only shows that the peer registered late. The packets show why: the peer's
first segment arrives on the old connection, this host's kernel answers RST, and only then does the
peer open a new connection. An engineer would normally ask for a tcpdump to see this.

## Parts

| Part | What | Privileges |
|---|---|---|
| `edgeagent-capture` (`tools/capture/capture_main.cpp`) | libpcap on `any`, filter `tcp and (port P ...)`, snaplen 128 (IP and TCP headers plus the first TLS record header; no payload beyond that), ring of pcap files with a `.meta.json` each (boot id, CLOCK_REALTIME at boot, filter) | own user `edgeagent-cap`, group `edgeagent`, `CAP_NET_RAW` only, strict sandbox |
| `edgeagent::netcap` (`core/netcap/`) | classic pcap reader (Ethernet, Linux cooked v1/v2, raw IPv4) and `traceConnections` | none |
| `edgeagent-conntrace` (`tools/capture/conntrace_main.cpp`) | reads one boot's files from the ring and prints the timeline as JSON | read access to the ring (group `edgeagent`) |

The unit (`deploy/systemd/edgeagent-capture.service`) is ordered `Before=network-pre.target`, so the
capture is running before any interface is configured. The ports come from
`/etc/default/edgeagent-capture` (8443 for `edgeagent-simapp`).

The ring keeps `--files` files, oldest first, except the first file of the current boot: that is the
window in which a peer meets a freshly rebooted host. Files of the previous boot stay until the ring
needs the space, so the last traffic before a power loss is often still there.

## Timeline and findings

`traceConnections` groups packets per peer address and port. A connection is `opened_by: syn` or
`midstream` (already open when the capture saw it). Each has its events (`syn`, `syn_ack`,
`tls_client_hello`, `tls_server_hello`, `data`, `ack`, `fin`, `rst`, with direction; repeated data
or acks are merged with a count) and how it ended.

| Finding | Rule |
|---|---|
| `stale_connection_reset` | a midstream connection whose only answer from this host is RST: the peer sent on a connection this host does not know. Gives the first stale packet, the count, the RST, and the same peer's next SYN (`reconnect`) |
| `connection_refused` | SYNs answered with RST: nothing listened on the port yet |
| `late_close` | like `stale_connection_reset`, but the peer's segments before the RST carry its FIN: the host rebooted while the peer was closing, and the peer's retransmitted last data and FIN arrived afterwards. The peer gave the connection up; timeline only, never an event (found on the board 2026-12-03 with a normal peer) |
| `peer_reset` | the peer aborted an established connection |
| `local_reset` | this host aborted an established connection (not a stale one) |

A connection that was healthy when the capture started is also midstream, but this host answers it
with ACKs and data, so it is not called stale (unit test `liveConnectionIsNotStale`).

Times are seconds since boot when the metadata gives the boot time; otherwise since the first packet.

**Limits.**
- The pcap timestamps are CLOCK_REALTIME. If the clock is stepped (time sync) after the packets
  were captured, boot-relative times shift by the step.
- IPv4 only.
- The findings are evidence, not a diagnosis. Which side is at fault, and why, is for the report.

## Verified

- Unit tests (`netcap.conntrace`) on synthetic captures: stale after reboot with reconnect, a live
  connection seen midstream, refused SYNs and a peer abort, other ports, a truncated file.
- On the board, from kits (nothing installed), with `edgeagent-simapp` and `peer_sim` on the host:
  - the peer started before the app listened: 3 refused SYNs, matching `peer_sim`'s 3 refusals;
  - then a full TLS session, with every handshake step in order;
  - the close was a peer RST: Python closed with unread TLS session tickets.
- A bug found on the board and fixed: with TPACKET_V3, libpcap's blocking dispatch waits without a
  timeout while no packet arrives. The unit then ignored SIGTERM and could not feed its watchdog. The
  daemon now polls a non-blocking handle every 500 ms. Idle for 33 s under a 10 s watchdog it was not
  restarted, and it stopped in 59 ms.
- Not yet: the stale pattern on real packets, which needs a real reboot with the capture unit
  installed. That comes after the image rebuild.
