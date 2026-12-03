# Simulated product application (`edgeagent-simapp`): design draft

Date: 2026-12-02. **Status: implemented (first version, 2026-12-02); see "Implementation" below.**

**Owner decisions (2026-12-02):**
- The app ships in the **release image as well** as the dev image.
- Network faults use a **virtual interface** (`sim0`, dummy) first.
- Video: **GStreamer with a MIPI CSI IMX sensor** through `nvarguscamerasrc`. The camera is attached
  later; until then the app falls back to a test source.
- The app is **C++ with log4cplus and a multi-threaded architecture**.
- The peer interval *T* for F14: 2 s and 30 s, both tested (owner, 2026-12-03; C1 pre-registration).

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
5. **Small and product-like.** C++17, log4cplus for logging, OpenSSL for the TLS server,
   GStreamer for video, `sd_notify` for readiness. Target RSS under 40 MiB with the video pipeline
   (under 20 MiB without); it must not distort the memory budget the agent works in.
6. **Safe in a release image.** With no scenario installed, the app runs normally and injects
   nothing. Faults come only from a root-owned scenario file; the app refuses a scenario file that is
   not owned by root or is writable by others.

## The application

One binary, `edgeagent-simapp`, run by `edgeagent-simapp.service` (`Type=notify`, its own user,
`MemoryMax=`, `WatchdogSec=`).

### Threads

| Thread | Job |
|---|---|
| main (supervisor) | signals, `sd_notify` (READY, WATCHDOG, STATUS), starts and joins the others, ordered shutdown |
| init | runs the init stages in order; hands over to the steady-state threads when done |
| video | owns the GStreamer pipeline and its bus; counts frames and computes the frame rate |
| net-accept | TLS listener on `sim0:8443`; hands connections to the worker pool |
| net-worker ×N | bounded pool (N = 2 by default); one connection each, logs requests, closes and resets |
| health | heartbeat every 10 s: uptime, frame rate, peers, RSS, per-thread liveness |
| fault | reads the scenario and triggers faults at their stage or time |

- Threads share state only through a small status struct (atomics) and bounded queues; the health
  thread reports a thread that stops updating its liveness counter, and the main thread stops
  feeding the systemd watchdog then (as agentd does).
- Each log line carries the thread name, so a hang or a crash in one thread is visible in the log.

### Logging (log4cplus)

- One logger per module: `simapp.init`, `simapp.video`, `simapp.net`, `simapp.health`,
  `simapp.fault` (the last one is written only to the ground-truth file, never to the product log).
- Two appenders, as a product typically has:
  - console → journald (stdout), so agentd can follow it with the journal tools it already has;
  - `RollingFileAppender` → `/var/log/edgeagent-simapp/app.log`, size-capped (for example 4 × 1 MiB).
    This is the file an engineer would normally ask the customer to send back.
- Pattern, with the step code in the MDC:
  `%D{%Y-%m-%d %H:%M:%S.%q} %-5p [%t] %c code=%X{code} - %m%n`
- Configured from `/etc/edgeagent-simapp/log4cplus.properties`, so a field change of log levels is
  also something the baseline has to tolerate (the baseline is keyed by app version and config).

### Phases

### 1. Init (ordered stages)

Each stage logs a start and an end line with a stable code, so a baseline can be built from codes
and timings while the text stays readable for the model:

```
2026-12-02 14:20:01.004 INFO  [init] simapp.init code=I010 - config loaded, version 1.4.2 (step 1/9, 4 ms)
2026-12-02 14:20:01.120 INFO  [init] simapp.init code=I040 - waiting for an address on sim0 (step 4/9)
2026-12-02 14:20:01.621 WARN  [init] simapp.init code=W041 - address not ready, retry 1/5
2026-12-02 14:20:01.932 INFO  [init] simapp.init code=I049 - sim0 up 10.99.0.2/24 (step 4/9, 812 ms)
```

| Step | Stage | What it really does |
|---|---|---|
| 1 | config | reads `/etc/edgeagent-simapp/app.conf` |
| 2 | storage | checks free space and writes a probe file on the test volume |
| 3 | device | builds the video pipeline: `nvarguscamerasrc sensor-id=N` → NV12 in NVMM → `nvvidconv` → `appsink`; without a camera, `videotestsrc` at the same caps (logged as a simulated source) |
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
| A4 | init/device | camera not detected | sensor absent or not probed; Argus finds no sensor |
| A4b | init/device | Argus daemon stopped | `nvargus-daemon` not running; the pipeline fails to start |
| A4c | default/video | frame rate drop | GPU/ISP or CPU contention from a test unit |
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

## Implementation (2026-12-02)

Code: `applications/simapp/` (app), `tools/peer_sim/peer_sim.py` (host peer),
`tests/unit/test_simapp.cpp` and `tests/integration/simapp_smoke.py`. Differences from the draft
above, decided while building it:

- **Frames are counted at a `fakesink`**, not pulled through `nvvidconv` into an `appsink`: the app
  only needs the count, and keeping the frames in NVMM avoids a copy to system memory.
- **`listen_address`** (default `any` in the shipped config): the peer reaches the service over the
  real network port, as on a product. `sim0` still gates the network stage, so network faults are
  injected on `sim0` and never on the real port.
- **Faults the harness makes outside the app** (interface down, volume full, expired certificate,
  camera or Argus absent, clock unsynchronised, CPU contention) need no app support: the app reacts
  to the real state. The scenario file carries only what the app alone can do: `crash`, `slow`,
  `leak`, `mislead`, `hang`.
- **The TLS key is made on each device at first start** (`ExecStartPre=+.../tls-init`); no key is in
  the image or the repository.
- **Main also watches the health thread**, so a hung health thread still stops the watchdog.

### Log codes

| Code | Meaning |
|---|---|
| I000, W002–W004 | start banner; previous run ended uncleanly (same boot or after a restart); log or scenario problems |
| I010/I019, E015 | config stage; config error (exit 2) |
| I020/I029, E025/E026 | storage stage; low space or not writable (degraded) |
| I030/I039, I031, W031, E035/E036 | device stage; video disabled; camera missing or failed, test pattern used; no video (degraded) |
| I040/I049, W041, E045 | network stage; retry; not ready (exit 3) |
| I050/I059, W051/W055 | time stage; clock not synchronised (degraded) |
| I060/I069, E065/E066/E067 | tls stage; cannot load, expired, not yet valid (exit 4) |
| I070/I079, E075 | listen stage; cannot listen (exit 5) |
| I080/I089, W085 | peer stage; no peer in time (continues) |
| I090/I099 | ready, with the degraded parts |
| H100, H190/H191, H192/H193 | heartbeat; thread stalled or back; watchdog fed again or withheld |
| V100, V150, V160/V161, V170–V172 | pipeline running; benign slow frame; low frame rate or recovered; pipeline error and restart |
| N100, N101, N110, N120, N130, N140 | connection opened; TLS handshake failed; peer registered; request (debug); closed with reason; refused (busy) |
| S900/S901, E900 | shutdown complete; stopping on a signal; init failed |
| N145, V175, D125 | only ever written by the `mislead` fault (nothing real behind them) |

### Verified

- Host: unit tests and the smoke test (`ctest -R simapp`); ASan and TSan clean (TSan with
  suppressions only for uninstrumented GLib/GStreamer).
- Board (a kit in `/root/simapp-test`, run as a transient systemd unit; no packages installed):
  journald, `READY`/`STATUS`, TLS 1.3 from the host over Ethernet, test pattern at 30 fps,
  RSS about 19 MB; `hang thread=video` led to H190, H193 and the systemd watchdog kill
  (`Result=watchdog`, SIGABRT).
- Not yet on the board: `sim0` (the image has no `dummy` module yet), the camera (overlay and Argus
  not in the image yet), F14 with a real reboot (needs the capture unit).

## Open questions for the owner

1. Peer variants for F14: which intervals *T* match the products you have seen? (Settled 2026-12-03: 2 s and 30 s.)

Settled on 2026-12-02: the camera is a Sony **IMX219** on the devkit's **CAM1 connector (CSI-C)**,
address 0x10, `/dev/video0`, sensor-id 0; this setup was proven on this board with an
earlier image (overlay `tegra234-p3767-camera-p3768-imx219-C.dtbo`). On the EdgeAgentRT image
(2026-12-03) the sensor is on I2C bus 9 (i2c-2 mux channel 1; CAM0 is bus 10), not bus 7 as the
older notes said. The app needs the Argus socket `/tmp/nvscsock`, so its unit has no `PrivateTmp`. Also settled: release image too; `sim0` dummy interface first; GStreamer with a MIPI IMX
sensor; C++, log4cplus, multi-threaded.
