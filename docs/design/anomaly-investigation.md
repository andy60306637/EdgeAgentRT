# Application and connection anomaly investigation (F13, F14 in agentd)

Date: 2026-12-03. Status: **design, adopted by the owner**. It wires the log baseline
(`docs/architecture/log-baseline.md`) and the connection capture (`docs/architecture/connection-capture.md`)
into agentd. Nothing here changes what the model sees for the existing event types.

## Goal

When a product application misbehaves on a device in the field, agentd should

1. notice it without an engineer: the application's log departs from its normal runs (F13), or a peer
   keeps using a connection the device no longer knows (F14);
2. check the system state the deviation points to (network, storage, video, kernel, time, memory);
3. write a report an R&D engineer can act on without the device: what happened in order, the
   evidence, the most likely cause and which side it is on, what was ruled out, how to reproduce it
   and what to check next.

Mitigating mild anomalies (for example restarting a hung application through the existing recovery
policy) is a later step (C2) and is not part of this design.

## Decisions (owner, 2026-12-03)

1. **Two new monitor threads raise the events**: `app_anomaly` from the application's journal,
   `peer_connection_anomaly` from the capture files.
2. **Baselines are learned only on an explicit command** at a known-good time
   (`edgeagent-ctl baseline learn`), never by the agent on its own, so an anomaly is never learned
   as normal. A baseline is tied to the application binary it was learned from.
3. **New read-only tools are offered only for the two new event types.** The tool surface of
   `cpu_runaway`, `memory_pressure`, `service_failed` and the rest stays exactly as in F08–F11, so
   earlier results stay comparable.
4. **The report is split**: agentd writes everything deterministic (timeline, evidence, deviations);
   the model writes only the assessment, and every point of it cites evidence ids that grounding
   checks.
5. **Scoring is fixed before the evaluation** (pre-registration
   `docs/experiments/2026-12-03-c1-anomaly-reports.md`). The formal evaluation runs after the image
   rebuild, which adds `sim0`, the camera, the capture unit and a persistent journal.

## Events

### `app_anomaly`

The **application monitor** thread handles each application listed in `/etc/edgeagentrt/apps.d/*.conf`:

```ini
unit = edgeagent-simapp.service
baseline = /var/lib/edgeagent/baselines/edgeagent-simapp.service.json
interface = sim0                  # what probe_network checks
ports = 8443                      # service ports: listening check, connection monitor
storage = /var/lib/edgeagent-simapp
camera_i2c = 9-0010               # optional: the sensor probe_video checks
poll_s = 5
high_only = rss_kib               # optional: logged values that deviate only above the learned range
```

`high_only` (2026-12-21, owner's choice for plan §12.1 G): simapp's resident size dropped twice by
5–11 MiB, each time at the moment agentd loaded its model on the 4 GB board, and fell below the range
learned from short runs. The monitor then raised `app_anomaly` for a drop the agent itself caused,
and loaded the model again to investigate it. A smaller resident size is not a fault of the app, so
for the keys listed here a value (or, for a rising key, a rate) below the learned range is not a
deviation. Values above it still are, and so are the other keys (a low `fps` is still reported).

Every `poll_s` it reads the unit's journal for the current boot (`journalctl -u UNIT -b -o json`,
fixed argv, a byte cap), splits it into runs, and checks the newest run with `logbase::check` while
it is still in progress (`nowMs`). It raises an event when the verdict turns from `normal` to
`deviates`, and again only when a deviation of a new kind or template appears in the same run (a key
per deviation, kept per run). A new run starts a new key set. A thread that keeps finding the same
deviations raises nothing new.

The event carries the run (pid, start), the verdict summary (spine reached, last step, first
deviation) and at most 5 deviations. The full check is evidence, fetched by the tool below.

**The baseline must match the binary.** The baseline records the SHA-256 of the unit's `ExecStart`
executable at learning time and compares it every 60 s. If it differs, the log can no longer be judged:
the monitor stops checking it (`app_monitor_state: baseline_stale` in the trace) until the baseline is
learned again.

It says so once, with an `app_anomaly` whose data is `program_changed` (`learned_from`, `now`, and
whether the path or only the content differs). Until 2026-12-25 it only went silent, and C2's H06, a drop-in
that changes `ExecStart`, raised nothing. The investigation is the usual one, so the report has the
configuration differences (`get_unit_config`), and its summary starts with the changed program.

- The same other program must be seen twice, 10 s apart: an update may be writing the file.
- It is raised once per program, also over a restart of agentd or a reboot (`programs` in
  `app-monitor-state.json`). When the baseline's program is back, or a new baseline is learned, it is armed
  again.
- **The price (owner's choice, 2026-12-25):** every software update raises it once, until the baseline is learned
  again. The log deviations in that report compare the new program with the old one's baseline
  (`baseline_stale` in the evidence).
- An executable that cannot be read raises nothing here; the service then fails to start, which the log and
  systemd's messages show.

**A changed configuration that leaves the log normal** (2026-12-26, owner's choice). C2's H02 makes the service
listen on the wrong address: a normal start, a normal log, and nobody looked. So each start of the unit is
compared once with the configuration snapshot of `baseline learn` (`docs/design/unit-config.md`), and a
difference raises one `app_anomaly` whose data is `config_changed`. The report's summary starts with the
first difference.

- One comparison per start, not a poll of the files. The monitor asks systemd once a minute which start is the
  current one, so the event comes at most about 70 s after it.
- The same difference must be seen twice, 10 s apart, and is raised once, also over a restart of agentd or a
  reboot (`configs` in `app-monitor-state.json`). A start with the snapshot's configuration, or a new
  snapshot, arms it again.
- Nothing is raised when this start already raised an event: that report has the same configuration evidence.
- **Not a difference here:** a comment-only edit, and units added since that have no relation to the application.
  They are still listed in a report that something else asked for. So a fault caused only by a new unrelated
  unit, with a normal log, is still silent.
- **The price:** every intended change of the configuration raises it once, until `baseline learn-config`.
- It works without a log baseline.

Without a log baseline the monitor does not judge the unit's log and says so in the health record.

### `peer_connection_anomaly`

The **connection monitor** thread watches `Tcp: OutRsts` in `/proc/net/snmp` every 2 s. The counter
starts at 0 at boot and grows when this host sends a RST, which is the signature of F14. When it
grows, or when new capture files appear, the thread runs `netcap::traceConnections` over the current
boot's capture files for each service port of the configured applications (`ports`). It raises one event per new finding (`stale_connection_reset`, `connection_refused` after
readiness), keyed by kind, peer and time, so a finding is reported once. `peer_reset` and
`local_reset` stay in the timeline only: many clients close a connection with a RST.

Refused connections are common at boot (the peer is faster than the service). Only a burst after the
service is ready, or one that never ends in a connection, is raised (`connection_refused` with
`after_ready: true`); refusals before readiness go into the timeline only.

Capture files are readable by agentd through the `edgeagent` group; the capture service writes
them `0640`.

## Usual resident sizes (memory suspects)

Plan §12.1 H (owner's choice 2026-12-21, option b). The culprit candidates, the rules and the
recovery re-check used to call "the largest process outside the agent" a memory suspect (from
200 MiB for the candidates, 256 MiB for the rules). After a reflash, the camera daemon grew from 152
to 212 MiB because the camera app failed twice, and the model then blamed it in all three
"nothing wrong" cases; a product's main workload (VisionRT holds about 2.6 GB) would always be the
largest. The size that matters is how much a process holds **above its usual size**.

```
edgeagent-ctl baseline learn-memory [--seconds 60]
edgeagent-ctl baseline show-memory
```

`learn-memory` runs as root while the system is known to be normal. It samples every process each
second and keeps the highest RSS of one process of each name, in
`/var/lib/edgeagent/baselines/usual-rss.json`. `get_process_stats` then adds to each listed process
its `usual_rss_kb` (`null`: not running when the sizes were learned, so it counts from zero), and to
the data `usual_rss` {`learned_at`, `names`}. Every check that used the largest RSS now uses the RSS
above the usual size, with the same thresholds; a process at or below its usual size is never a
memory suspect, even the largest one. Without the file, or in evidence recorded before it
(the C1 and C2 traces), the usual size is zero and every result is what it was. Learn again after
the software changes. Limits: processes are matched by name (two processes with one name share a
usual size), and only the `limit` largest processes by RSS are listed.

## Baseline command

```
edgeagent-ctl baseline learn --unit edgeagent-simapp.service [--since TIME] [--runs N] [--force]
edgeagent-ctl baseline show  --unit edgeagent-simapp.service
```

It runs as root, reads the unit's journal, uses the newest `N` complete runs (default: all in the
journal, at least 3), checks that each of them reached the end of init and ended cleanly (refuses
otherwise, listing the run), records the binary hash, and writes the baseline atomically. The
monitor picks up a new baseline file on its next poll.

`learn` is meant for a test rig or an operator, after normal runs. Without `--since` it reads the
current boot; `--since TIME` reads every boot since then (the persistent journal is in the image
since 2026-12-03), grouping lines by `_BOOT_ID`. Relative boot offsets (`-b -1`) are not used: on
this board each boot's first entries carry the same early clock (systemd sets it to the build time
until the RTC module loads at ~7.6 s), so offsets can select the wrong boots. The runs should
cover the normal variation the monitor will see, or it reports it as a deviation: runs right
after boot (clock not yet synchronised) and restarts, and runs with and without the peer at the
intervals in use. The newest run is skipped while it is still going.

## Tools (only for the two new event types)

All are read-only, take typed arguments, and have a deadline like the existing tools. They are
added to a second schema, `schemas/tools/investigation_tools.v1.schema.json`, so the v2 schema used
by F08–F11 is unchanged.

| Tool | Data |
|---|---|
| `get_app_log_deviation {service_id}` | the `logbase::check` result for the newest run, plus up to 20 raw lines around the first deviation (marked untrusted) |
| `get_connection_timeline {port}` | the `traceConnections` result for the current boot, at most 8 connections |
| `probe_network {interface}` | link state, carrier, addresses, rx/tx errors and drops (`/sys/class/net`), the default route, and the listening state of the configured service ports (`/proc/net/tcp`) |
| `probe_storage {}` | for `/`, `/var/lib` and the application's state directory: free space and inodes, read-only or not (`statvfs`, `/proc/mounts`) |
| `probe_video {}` | `/dev/video*` present, the sensor's driver bound (`/sys/class/video4linux/*/name`), the camera's I2C device present |
| `probe_kernel_log {area}` | kernel messages of the current boot (`journalctl -k -b`), filtered by area (`net`, `storage`, `video`, `memory`, `any`), at most 30 lines, untrusted |
| `probe_time {}` | NTP synchronised, RTC present, the offset between RTC and system time, time since boot |
| `get_unit_config {service_id, part}` | (P1) what changed in the configuration since the snapshot of the normal state, the units added since, and systemd's own messages about the unit; secrets masked. See `unit-config.md` |

The existing `get_system_snapshot`, `get_process_stats`, `get_service_status` and `get_service_logs`
are also used.

## Workflow

The fixed workflow (the product default since M4) is used here too: agentd gathers the evidence,
the model only writes the assessment. Which probes run follows from the deviations:

| The deviation is about | Probes |
|---|---|
| a network stage, peer, connection or TLS line, or `peer_connection_anomaly` | `probe_network`, `probe_time` (TLS validity depends on the clock), `get_connection_timeline` |
| a storage stage | `probe_storage` |
| a video or device stage | `probe_video`, `probe_kernel_log video` |
| a rising resident size or a memory line | `get_process_stats rss`, `get_system_snapshot` |
| a stopped or missing spine, a stall, any other | `get_service_status`, `get_service_logs`, `probe_kernel_log any`, `get_system_snapshot` |

The area of a deviation comes from the words of its template (for a stopped or slow step, also the
step before it; for a value, its key): network, interface, peer, connection, TLS → network;
certificate, clock, NTP → time (and network); storage, disk, volume, space → storage; video,
camera, frame, pipeline → video; memory, rss, oom, leak → memory. No product-specific log codes
are built into agentd.

`app_anomaly` always runs `get_app_log_deviation`, `get_service_status` and the area probes;
`peer_connection_anomaly` always runs `get_connection_timeline`, `probe_network` and, when an
application is configured for the port, `get_app_log_deviation` for it. Both also run `get_unit_config`
for the application (P1). That is at most 9 tool calls.

## Report

The task report keeps its v1 fields and adds `rd_report` for the two new event types:

```json
"rd_report": {
  "version": 1,
  "summary": "edgeagent-simapp.service: init stopped after the tls stage; process killed by SIGABRT",
  "timeline": [
    {"t_boot_ms": 12010, "source": "app_log", "what": "run started (pid 812)", "evidence_id": "…-ev1"},
    {"t_boot_ms": 12450, "source": "app_log", "what": "last init step reached: I060 …", "evidence_id": "…-ev1"},
    {"t_boot_ms": 12460, "source": "service", "what": "main process exited, killed, ABRT", "evidence_id": "…-ev2"}
  ],
  "deviations": [ … from logbase or conntrace … ],
  "probes": {"network": {…}, "time": {…}},
  "assessment": {
    "category": "app_crash",
    "side": "local_app",
    "most_likely_cause": {"text": "…", "evidence_ids": ["…"]},
    "ruled_out": [{"cause": "network", "evidence_ids": ["…"]}],
    "reproduce": "…",
    "next_checks": ["…"],
    "confidence": "medium",
    "source": "model",
    "grounding": {"status": "accepted", "checks": [ … ]}
  }
}
```

**Deterministic part (agentd):** `summary`, `timeline` (merged from the log check, the service state,
the connection timeline and the probes, ordered by time since boot), `deviations`, `probes`. Times
are since boot, because the wall clock may be wrong right after boot.

**Assessment (model):**

- `category` and `side` are picked from **candidates agentd derives from the evidence**, as the
  culprit candidates of E2 v4: a category is offered only if some evidence supports it, each with a
  one-line reason. Categories: `app_init_stalled`, `app_crash`, `app_degraded`, `app_hang`,
  `network_environment`, `peer_behaviour`, `storage`, `video_device`, `clock`, `resource_pressure`,
  `misleading_log`, `unknown`. Sides: `local_app`, `local_system`, `peer`, `environment`, `unknown`.
- `most_likely_cause`, `ruled_out`, `reproduce`, `next_checks` are short texts, each claim citing
  evidence ids.

**Grounding** (agentd, as for diagnoses):

- every cited id exists in this task;
- the category is one of the offered candidates;
- `side` must be one of the chosen candidate's sides. Since C2 (owner, 2026-12-09) the category is
  the symptom and the side is where the cause starts. A symptom category (`app_*`, or `other` in open
  mode) may take any side. `local_system`, `peer` or `environment` stands only if the cause cites
  evidence of that origin (`originEvidence` in `assess.cpp`); otherwise the side is lowered to
  `unknown` (check `side_origin`);
- a `ruled_out` item must cite a probe that came back normal for that area;
- a claim naming a number, interface, unit or log code must find it in the cited evidence.

A rejected assessment gets one retry with the reason; after that the rule assessment is used.

**Rule assessment:** a fixed mapping from the strongest evidence to a category and side (for
example, a stale connection reset gives `peer_behaviour` / `peer`; init stopped plus a signal exit
gives `app_crash` / `local_app`; an interface without carrier gives `network_environment` /
`local_system`). It is the fallback and the baseline the model must beat, as in E2. The rule writes
`reproduce` and `next_checks` from templates per category.

**Size:** the model sees at most the summary, the deviations (at most 10), the probes in compact form
and the candidates; the prompt stays near the size of the F08–F11 prompts. The output schema caps
each text at 200 characters and the lists at 3 items.

## Safety

- The log lines and the connection data are untrusted (the application or the peer writes them).
  They are passed as data, marked untrusted, and grounding never accepts a claim only because a log
  line says it (the `mislead` fault of simapp tests this: N145 says "network down" while the probes
  show it up).
- The tools read only `/proc`, `/sys`, the journal and the capture files. No tool runs a command
  given by the model; the argv are fixed.
- `edgeagent-ctl baseline learn` writes into agentd's state directory, so only root can run it.
- The scenario and fault files of simapp (`/run/edgeagent-simapp/`) are ground truth of the tests.
  agentd never reads them; its sandbox does not include that directory.

## Implementation (2026-12-03)

Code: `core/investigate/` (probes, app config, assessment, app log, detectors, SHA-256),
`core/scheduler/src/investigation_runner.cpp`, the `apps` and `connections` threads in
`core/runtime/src/daemon.cpp`, `edgeagent-ctl baseline`, the worker's `assessment` phase. Decided
while building it:

- **`learn` checks the runs it learns from**: only finished runs; it refuses runs that systemd saw
  fail (killed, dumped, a watchdog timeout, a non-zero exit), and refuses a baseline that one of its
  own learning runs does not check as normal against (`--force` keeps it).
- **A port nobody listens on is not a network problem.** `probe_network` reports it, but only the
  interface (missing, down, no carrier, no address) makes the probe abnormal; a service that systemd
  sees active but that does not listen is an `app_degraded` candidate.
- **`misleading_log` needs a claim of failure** (lost, down, timeout, failed, I/O error, missing, ...)
  about an area whose probes all came back normal. A true application error about the same area
  (an expired certificate) is not misleading. Found on the development set.
- **A value below its learned range is not resource pressure** (a short run's lower resident size).
  Found on the development set.
- **`peer_reset` raises nothing** (many clients close with a RST); it stays in the timeline.
- **Memory:** the app log keeps at most 3 runs, and of a run longer than 3000 lines its first 1000
  (init) and newest 2000 (E5); agentd runs under `MemoryMax=96M`.
- **Finished runs that ended before agentd started are not reported**, so a restarted agentd does not
  report them again.
- **A restart does not report a running app again (2026-12-20).** Each restart had raised the same
  `app_anomaly` for a simapp run of two days, for two reasons. The monitor forgot what it had
  reported; it now keeps that in `<report-dir>/app-monitor-state.json` with the boot id. And its
  first read was the newest 15000 journal entries, so a run older than that was seen without its
  start (its init looked stopped) and with a different start time, which is part of a run's
  identity. The log is now read from the start of the boot, 5000 entries a poll (`journalctl -n +N`,
  systemd 254 or later), and runs are judged only once it has caught up. On the board, the
  simapp's journal for the boot was 52,776 entries.
- Config lives in `/etc/edgeagentrt/apps.d`, like agentd's other configuration.

Verified on the host (development set, not the pre-registered evaluation): the rule assessment names
the expected category and side for six simapp faults (crash, hang, leak, misleading line, slow stage,
missing interface) and for the other pre-registered scenarios on synthetic evidence; the mock model's
assessments pass grounding; made-up evidence ids and a category not offered fall back to the rule; the
daemon detects a crash by itself. Not yet on the board: it needs the rebuilt image.

## Not in this step

- Mitigation (C2): a mild anomaly with an allow-listed action (restart a hung application) through
  the existing recovery policy and approvals.
- Learning a baseline for an application without a run marker, and plain-text logs in agentd (the
  CLI supports them already).
- A UDP or non-TLS service in the capture analysis.
