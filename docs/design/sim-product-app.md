# Simulated product application (`edgeagent-simapp`): design draft

Date: 2026-12-02. **Status: draft for the owner's review. Nothing is implemented yet.**

## Why

The demo units used so far (`demo_worker`, `edgeagent-demo-backend`) model one service with a CPU,
memory or crash fault. They write a few log lines and have no start-up sequence, no network peer
and no steady state worth learning. That is enough for F01–F12, but not for two kinds of fault the
agent is meant to handle on a real product:

- **F13: an init sequence that goes wrong.** The agent learns what a normal start-up and steady
  state look like in the application's log. When a run deviates, it uses the abnormal lines to decide
  which parts of the system to check (network, storage, video, memory, kernel) and reports what it
  found.
- **F14: a peer that keeps a stale connection.** An external device holds an HTTPS connection to
  the product. After the product reboots, the peer does not know and keeps sending on the old
  connection. The product's kernel answers with RST, and only then does the peer reconnect. The
  agent should explain this from packet headers, with a timeline, and say which side misbehaved.

A real product cannot be used for this: its code and logs are not ours to publish, and its faults
cannot be injected on demand. `edgeagent-simapp` is a stand-in that behaves like a small embedded
product, writes a realistic log, and lets the harness inject faults with a known ground truth.

## Principles

1. **A symptom in the log is backed by real system state** wherever that is safe. If the app logs
   "no IP address on sim0", the interface really has no address, so the agent's probes can confirm
   it. Cases where the log and the system disagree are deliberate (F10-style) and labelled as such.
2. **The agent never sees the ground truth.** The scenario file and the injector's log stay on the
   host or in a root-only path that agentd cannot read.
3. **Normal runs vary.** Stage timings jitter, optional stages and benign warnings appear with a
   known probability (seeded). A baseline that only accepts one exact sequence would flag every run.
4. **Only test resources are touched.** A dummy network interface, a small test volume, the app's own
   files and its own cgroup. No real interface, rootfs fill, kernel fault or firewall change.
5. **Small.** C++17 like `demo_worker`, OpenSSL for the TLS server, `sd_notify` for readiness. Target
   RSS under 20 MiB; it must not distort the memory budget the agent works in.

## The application

One binary, `edgeagent-simapp`, run by `edgeagent-simapp.service` (`Type=notify`, its own user,
`MemoryMax=`). Its phases:

### 1. Init (ordered stages)

Each stage logs a start and an end line with a stable code, so a baseline can be built from codes
and timings while the text stays readable for the model:

```
<6>simapp[init] code=I010 stage=config step=1/9 msg="config loaded" version=1.4.2 elapsed_ms=4
<6>simapp[init] code=I040 stage=network step=4/9 msg="waiting for address on sim0"
<4>simapp[init] code=W041 stage=network step=4/9 msg="address not ready, retry 1/5"
<6>simapp[init] code=I049 stage=network step=4/9 msg="sim0 up 10.99.0.2/24" elapsed_ms=812
```

| Step | Stage | What it really does |
|---|---|---|
| 1 | config | reads `/etc/edgeagent-simapp/app.conf` |
| 2 | storage | checks free space and writes a probe file on the test volume |
| 3 | device | opens the video device if one exists (`/dev/video*`), else a simulated source |
| 4 | network | waits for link and an address on `sim0` (a dummy interface) |
| 5 | time | waits for the system clock to be synchronised (or a timeout) |
| 6 | tls | loads its certificate and key; checks validity dates |
| 7 | listen | opens the HTTPS server on `sim0`, port 8443 |
| 8 | peer | waits for the peer to register (first request), or times out |
| 9 | ready | `sd_notify READY=1`; logs a summary of the start-up |

### 2. Default (steady state)

- Heartbeat every 10 s: uptime, simulated frame rate, connected peers, RSS.
- Frame processing loop (simulated work on a fixed CPU budget), so CPU or GPU contention shows as a
  lower frame rate in the log.
- Peer requests are logged per connection (peer address, connection id, request count). New
  connections, closes and resets are logged with the reason the TLS/TCP layer reports.
- Benign noise at known rates (for example an occasional slow frame warning).

### 3. Shutdown

Ordered stop on SIGTERM, with a final summary line. An unclean stop (crash, kill, power loss) leaves
no summary, which is itself a clue in the next boot's log.

The log goes to stdout (journald). Persistent journal storage on the image is required (see the
image list), so the previous boot's log survives a reboot.

## Fault injection

A scenario is a JSON file the harness installs before starting the app (root-only, not readable by
agentd). Each fault names a stage or a time and an effect. Proposed first set:

| Id | Phase | Injected | Real state behind it |
|---|---|---|---|
| A1 | init/network | `sim0` brought down before start | interface down, no address |
| A2 | init/storage | test volume filled to the limit | volume full (test volume only) |
| A3 | init/tls | expired certificate installed | real expired cert file |
| A4 | init/device | video device missing | no `/dev/video*` (or simulated source fails) |
| A5 | init/time | clock never synchronised | timesyncd stopped for the run |
| A6 | init | crash (SIGABRT) at a given stage | core/exit status in systemd |
| A7 | init | one stage much slower than baseline | real delay inside the app |
| A8 | default | memory leak in the app | RSS grows in its cgroup |
| A9 | default | CPU contention from another test unit | frame rate drops, a busy process |
| A10 | default | log claims a network error, network is fine | none (misleading log, F10-style) |
| N | any | nothing injected | normal run with normal noise |

## Peer simulator (host side, for F14)

`tools/peer_sim/peer_sim.py` runs on the host. It is not shipped on the board.

- Connects to the app over TLS, keeps one persistent connection, sends a request every *T* seconds.
- **normal:** detects a dead connection quickly (application-level timeout or TCP keepalive) and
  reconnects as soon as the board is back.
- **stale:** after the board reboots it keeps the old connection and sends its next request only at
  the next interval. The board's kernel answers with RST; the peer then reconnects.
- **variants:** *T* (for example 5, 30 and 120 s), and whether the peer retries before or after the
  RST.
- It logs its own view (send times, RST received, reconnect) as ground truth.

One F14 case is: start app and peer, let the connection run, reboot the board, wait until the peer
has reconnected or a deadline passes.

## What the agent needs for these cases (not part of this app)

Listed in the plan §7.1; repeated here so the design is complete:

- a log-based detector: follows the app's journal and compares each run with the learned baseline
  (codes, order, timing range), keyed by app version;
- storage for the baseline and for evidence across reboots (T08);
- read-only probes: network (link, address, route, socket table), storage, video device, kernel log,
  time sync state;
- a capture unit with only `CAP_NET_RAW`, started before the network, keeping headers only for the
  app's port in a bounded ring buffer; and a deterministic connection analyser that turns the
  capture into a per-connection timeline;
- the model reads the deviation summary or the timeline, chooses probes and writes the report.

## Scoring (to be fixed in a pre-registration)

- Detection: was the deviation flagged, and was a normal run (N) left alone?
- Diagnosis: the right subsystem and the right cause, grounded in probes.
- F14: the right side blamed (the peer), the timeline's order and gaps within tolerance.
- Report depth for R&D: a rubric written before any run, scored without agentd's own verdict.

## Open questions for the owner

1. Should the app be in the dev image only, or also in the release image as a demo?
2. Is a dummy interface (`sim0`) enough for F13 network faults, or should the app use the real
   Ethernet port with a second host (closer to the product, harder to isolate)?
3. Video: a simulated source now, or wait for the E4 workload decision and use a real camera or
   decoder?
4. Peer variants: which intervals *T* match the products you have seen?
