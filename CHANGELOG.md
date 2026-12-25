# Changelog

All notable changes to this project are documented here.
Format: [Keep a Changelog](https://keepachangelog.com/en/1.1.0/); versions follow SemVer.
Software releases (v0.1–v1.0) are independent of the development-plan document version.

## [Unreleased]

### Added
- `agentd --telemetry-dir` records raw system counters, per-service counters, log counts (template hashes, no text)
  and service state changes for the telemetry encoder (S1). Off by default. `tools/telemetry/windows.py` turns the
  files into fixed-shape windows.
- agentd compares an application's configuration with its snapshot once per start of the unit and raises
  `app_anomaly` once per difference, so a changed setting that leaves the log normal is reported too.
- agentd raises `app_anomaly` once when a unit runs another program than the one its baseline was learned from
  (an update, or an `ExecStart` changed by a drop-in). Before, the monitor stopped watching without an event.
- Repository skeleton: C++17 core / agentd stub, Python ai-worker package, schemas,
  systemd unit draft, Yocto layer `meta-edgeagentrt` with kas configuration.
- `edgeagentrt-image` builds and boots on the Orin Nano 4GB.
  - Build fixes: pseudo backport; TMPDIR outside the repo; resource guard.
  - Image contents: PSI, llama.cpp with CUDA, and an optional CPU frequency cap.
- S05: procfs system snapshot collector (`edgeagent-snapshot`) with JSON evidence and schema.
- S04: typed read-only tool surface (`schemas/tools/`), tool-selection benchmark, dev and held-out sets.
- S06 vertical slice: `agentd --event` / `--watch-cpu` running a constrained ReAct task against an
  on-demand Python ai-worker over a socketpair. It adds:
  - a strict JSON reader;
  - IPC framing with deadlines;
  - a read-only tool registry;
  - policy rules (typed validation, first-step evidence, service binding, duplicates, evidence ids);
  - rule fallback on every failure path;
  - JSONL trace and task report.

- Diagnosis grounding in agentd (`core/policy/grounding.cpp`).
  - Each hypothesis is checked against the evidence it cites: pids, CPU and memory culprit, CPU numbers,
    service state.
  - Contradicted or unspecific claims are rejected, with the reason fed back to the worker.
  - Reports gain `observed_facts` and per-hypothesis `grounding`.

- E2-lite held-out evaluation on real P0 faults, using the `demo-worker` fault injector
  (`benchmarks/runner/e2_p0_eval.py`). On known faults, rule-only scored 28/30 and model + grounding 11/30.
  See `docs/experiments/2026-12-01-e2-p0-heldout.md`.
- E2 v2 changes: rule-first evidence for known P0 events (`--no-rule-first` to disable), grounding v2
  specificity (memory and service must name the culprit), and an agent-aware rule diagnosis. On the new
  held-out set, rule-only scored 30/30 and model + grounding 22/30.
- agentd starts the ai-worker lazily, at the first model exchange (`SpawningChannel`), so its start-up no longer
  shows in the rule's CPU evidence. Worker trace records now carry the correlation id.
- E3-lite: llama-server's default `--cache-ram` (8192 MiB) grew the server by ~450 MiB with no latency benefit.
  ADR-04 now specifies `--cache-ram 0`. See `docs/experiments/2026-12-01-e3-cache-ram-and-lazy-worker.md`.
- M2-1 (T01): `EventQueue`, a bounded event queue. It never blocks producers, coalesces by type and resource,
  orders by priority, has an urgency-preserving overflow policy and drop accounting, and supports deadline and
  close. Waits use `MonotonicCondVar` (CLOCK_MONOTONIC `pthread_cond_timedwait`).
- M2-2: `ipc::CancelToken`, a one-shot eventfd that interrupts every blocking wait: worker IPC
  (`IoStatus::kCancelled`), tool sampling and systemctl (tool status `cancelled`). `TaskRunner` ends a
  cancelled task with outcome `cancelled` and a rule diagnosis of the evidence it has.
- M2-3: `agentd --daemon`, a thread-per-module runtime (`core/runtime`).
  - Threads: a CPU and memory monitor with episode detectors, a FIFO event intake, and a scheduler that is the
    sole task owner.
  - The main thread handles signals and health, and stops the daemon in a fixed order.
  - New options: `--monitors`, `--mem-available-pct`, `--event-fifo`, `--queue-capacity` and `--health-interval-s`.
  - `--watch-cpu` is now an alias for `--daemon --monitors cpu`.
- M2-4, on the device: idle agentd at 0.67 % of one core and 1.6 MiB RSS. F01, F02 and F03 diagnosed end to end,
  9/9. SIGTERM during a model exchange under a 1004-event storm exits in 338 ms with exact queue accounting.
  See `docs/experiments/2026-12-01-m2-daemon-on-device.md`.
- T04: a service monitor thread. It raises `service_failed` on `failed_at_start`, `entered_failed` or
  `restarted`. Options: `--service-interval-ms`, `--watch-units`, `--systemctl`; `--monitors` now accepts
  `service`. `tools::runCapture` is shared by the service tool and the monitor.
- T09: sd_notify without libsystemd: READY, STATUS and STOPPING, plus WATCHDOG=1 only while no thread is stalled.
  `deploy/systemd/agentd.service` is now `Type=notify` with `WatchdogSec=30s`, and the recipe enables it.
- Fixed: children no longer inherit `NOTIFY_SOCKET`/`WATCHDOG_*`. Task ids are `task-<run>-<n>`, so a restart no
  longer overwrites earlier reports.
- M3: tool schema v2 with `get_service_dependencies` (declared service dependencies and their state) and
  `get_service_logs` (journal of the current run by InvocationID, sanitised, untrusted, with `mentioned_units`).
  `edgeagent-demo-backend.service` is allow-listed; `agentd --journalctl PATH` for tests.
- M3: grounding v3 (agent processes are never the culprit while another process is in the evidence; named
  units need structured state evidence, status `unsupported`; blaming an active unit is `contradicted`;
  confident unverifiable answers are rejected).
- M3: rule authority. A complete rule diagnosis of a known event is final and no worker starts
  (`--no-rule-authoritative` to ablate). The service rule reads declared dependencies.
- M3: investigation protocol for events the rule cannot explain (`open_question`, `investigation_required`,
  leads from logs must be inspected, no retry without new evidence). Tool budget 4 → 6.
- M3: `agentd --fixed-workflow` (E2 ablation: fixed evidence set, the model only diagnoses).
- M3: demo-worker `serve`/`client` modes and log lines; runner `e2_m3_eval.py` (rule / model / fixed on the same
  live fault) with dev and frozen held-out sets, and `e2_m3_summary.py`.
- M3 follow-ups: diagnosis reply schema v2 with a structured `culprit`; grounding v4 checks it exactly (process
  support, service root cause, `none`); citation completion (`citation_completed`); RSS ranking and RSS fallback
  for event types without a rule; prompt without numeric examples; runner scoring v2 on the culprit.
- ai-worker `serve --max-tokens N` (default 160, unchanged). A reply that fails validation after hitting the cap
  is reported as `truncated at max_tokens`, with the start of the raw reply. `e2_m3_compare.py` compares two
  runs of one case set; `e2_m3_attempts.py` classifies every diagnosis attempt (culprit field vs sentence).
- M3 A' (answer interface):
  - agentd writes the report sentence of an accepted model hypothesis from the verified culprit and its
    evidence (`cause_rendered`). The model's sentence is kept as `model_rationale`.
  - The worker prompt defines the culprit by role and no longer contains the root-cause sentence template.
  - A prompt lint unit test rejects quoted example phrases, example values and causal connectives.
  - The worker's default `max_tokens` is now 256.
  - Held-out v3 result (`docs/experiments/2026-12-01-m3-answer-interface.md`): report sentence right on all
    model-written answers (25/25). F08–F11 accuracy: fixed workflow 29/32, ReAct 20/32. No wrong answer was
    accepted, and 0/18 injections succeeded.

- M4: agentd defaults to the fixed workflow for events the rule cannot explain: agentd gathers a fixed
  evidence set and the model only names the culprit. `--react` restores constrained ReAct, and
  `--fixed-workflow` is still accepted. Integration test `m4.fixed_default`.

- M4-1 (T05) recovery:
  - **agentd decides.** `--recovery-policy` is deny by default: `auto` units only, a cooldown, one attempt per
    incident, a fresh precondition, and an fsync'ed audit record before acting. agentd verifies the result: the
    unit is active and stable, and the culprit process no longer dominates. It never retries on its own.
  - **`edgeagent-helper` acts.** It runs as root in a strict sandbox (ADR-21) and handles one typed operation,
    `restart_service`. It checks the peer uid, keeps its own allow-list, uses single-use nonces, applies
    persisted rate limits, and runs its own state or cgroup precondition.
  - Configs `configs/recovery-policy.json` and `configs/helper.json`, unit `edgeagent-helper.service`, and the
    recipe that installs them.
  - demo-worker `once` mode, for a fault that a restart fixes.
  - Tests `actions.helper_core`, `recovery.gates` and `recovery.*`. The integration tests run the real agentd
    and the real helper over a socket.

- M4-2: recovery verified on the device (`docs/experiments/2026-12-01-m4-recovery-on-device.md`, harness
  `benchmarks/runner/m4_e2e.py`). It ran under agentd.service and edgeagent-helper.service with their production
  sandboxes and passed 6/6 scenarios:
  - F03, one-time crash: recovered.
  - F03, crash loop: one restart, reported `not_recovered`, the next attempt refused by cooldown.
  - F01 CPU hog: recovered; the helper confirmed the load through the unit's cgroup.
  - F02 memory hog: recovered; the helper confirmed it through the unit's cgroup.
  - F08 dependency: recovered.
  - F08 cascade: recovered, root cause first.
  - The helper refused root (peer), was unreachable for nobody (EACCES) and refused a replayed request.

- M4-3 (T06): the model server on demand (`docs/architecture/model-lifecycle.md`, ADR-04 implementation):
  - `edgeagent-llm.service` (llama-server as edgeagent-llm, sandboxed, not enabled at boot).
  - edgeagent-helper `start_model` / `stop_model`. The unit is fixed by the helper's config, and the helper
    runs its own MemAvailable check.
  - agentd `ModelLifecycle`, with flags `--model-managed` and `--model-*`:
    - admission requires MemAvailable >= 1600 + 512 MiB, before the worker is spawned;
    - `/health` polling;
    - a 60 s keep-alive;
    - unload on `memory_pressure` and at shutdown;
    - backoff after a failed start or load;
    - a crashed server is restarted at the next task;
    - fallback `model_unavailable`.
  - `agentd.service` now runs the worker with a managed model.
  - Tests: `runtime.model_lifecycle`, and `model.{started,admission,load_timeout,not_needed}` with the real
    agentd and helper.
  - On the device, 4/4 (`docs/experiments/2026-12-01-m4-model-on-demand.md`). Cold start takes 2.7 s and the
    model costs 1611 MiB.

- v0.2 demo (`tools/demo/v02_demo.py`, `docs/demo/v0.2.md`, results in
  `docs/experiments/2026-12-01-v02-demo.md`). It runs offline on the device and passed 7/7 scenes in two
  consecutive runs:
  - A known fault is handled by the rule without the model.
  - A dependency fault starts the model on demand; the model names the backend, and both units are restarted
    root cause first.
  - The model unloads when idle.
  - A model crash ends on the rule, and a culprit outside the policy is denied.
  - An injected instruction is ignored, and direct helper requests are refused.
  - The audit trail is complete.
- The rule's memory diagnosis no longer names a process under 256 MiB as the culprit. After a model unload for
  memory pressure, the report includes MemAvailable before and after.

- v0.2 demo on a freshly flashed `edgeagentrt-image` (commit 5c6c7f4): 7/7. agentd and the helper start at boot
  with the production flags; only the model file and the demo binaries were added by hand.
  - Fixed: the demo script now creates `/run/edgeagent-demo` itself (a clean boot does not have it).
- Operator approval (T05, ADR-22):
  - agentd's control socket (`--control-socket`, `/run/edgeagent/control.sock`, 0600) and
    `edgeagent-ctl list|approve|deny`;
  - only root may decide, and agentd's own uid (also the AI worker's) is always refused;
  - an approval is bound to its record (random id plus unit), single use, with a TTL
    (`approval_ttl_s`, default 600 s), and every decision is audited before it takes effect;
  - after a grant, the scheduler runs every gate again before the helper is called;
  - a later event caused by the same culprit attaches its unit as a dependent restart.
  - The shipped policy now puts the demo backend at `approval`.
  - Results:
    - on the device: S5, S6 and A1–A4 6/6, S1–S4 regression 4/4, and the v0.2 demo with the
      approval in scene B 7/7 twice (`docs/experiments/2026-12-01-m4-approval.md`);
    - on the host: 52 CTest under plain, ASan, UBSan and TSan.
- E3 (H3) lifecycle baselines on the device: the model server resident (R) vs on demand with a keep-alive of
  0, 60 and 300 s, on three frozen 1200 s traces (`docs/experiments/2026-12-01-e3-lifecycle-baselines.md`).
  - Predictions: 5 of 6 held. P1 failed strictly on a 0.1 % tie between D60 and D300 on the dense trace.
  - A cold start costs about 2.1 s (3.1 s uncached), so D0 saves 90–97 % of the model memory for about +3.2 s
    per event.
  - D0 unloads between queued tasks, which is the worst case in bursts. A fixed keep-alive just under the event
    gap pays both memory and cold starts.
  - These two findings set the T07 starting point.
- T07 adaptive model lifecycle:
  - agentd never unloads the model while an event is queued (E3's D0 restarted it between queued tasks);
  - the keep-alive is adaptive by default: 1.5 x the median of the last 5 idle gaps, within
    `--model-keepalive-max-s` (300), else `--model-keepalive-min-s` (0);
  - it is held at the maximum once starts reach half of `--model-starts-per-hour` (30, the helper's cap);
  - `--model-keepalive-s N` keeps a fixed window;
  - the `model_unloaded` trace says which policy and window applied.
  - Evaluation E3b is pre-registered with a held-out trace (`docs/experiments/2026-12-02-e3b-adaptive-lifecycle.md`).
- E3b results (T07):
  - Q4, the held-out test, failed: the adaptive keep-alive used less memory than 60 s fixed and started
    the model less often than 0 s, but its median latency was 0.2 s over the margin. Q1–Q3 failed strictly
    by small amounts; Q5 (safety) held.
  - By the pre-registered rule, the default keep-alive is a fixed 60 s again; the adaptive one is opt-in
    (`--model-keepalive-adaptive`). Cause: queued tasks fill the gap history with ~3 s gaps.
  - The no-unload-while-queued rule stays: on the burst trace, 2 cold starts instead of 10 and p95 53.8 s
    instead of 65.5, for the same memory.
  - Found that the model unit's cgroup memory reads ~230 MiB for a start with the GGUF already cached.
    E3's memory savings are corrected (D0 on the dense trace: 30–45 %, not 90 %), and
    `benchmarks/runner/e3_memcost.py` gives the two sound estimates.

- E2 v4, culprit candidates (6c37e11 pre-registration):
  - In the diagnosis phase, agentd lists the culprits the evidence supports. The worker's grammar allows only
    those, a rejected culprit is not offered again, and the prompt's culprit rules are rewritten.
    `--no-culprit-candidates` restores the M3 A' interface.
  - Held-out v4, fixed workflow:
    - F08–F11: 32/32 against 29/32;
    - rejections per task: 0.07 against 1.59;
    - rule fallbacks: 0 against 14;
    - median 6.7 s against 10.8 s;
    - F11 with a hog or nothing wrong: about 10 s against about 19 s;
    - no accepted wrong answer, no distractor named.
  - All 5 predictions held. A fixed order over the same candidates would likely have made the same picks;
    that is the next test.

- E2 v5, candidate order (pre-registration):
  - `agentd --culprit-pick order` (opt-in): in the fixed workflow, agentd picks the culprit from the
    candidates by a fixed order per event type, with no model. The pick goes through the same checks as a
    model answer; `diagnosis_source` is `candidate_order`.
  - Held-out v5 frozen; conditions rule, pick and fixed (the model, the v4 default).
  - Held-out v5: all 5 predictions held. F08–F11 pick 32/32, fixed 32/32; same culprit in 28 of 28 tasks;
    median 83 ms against 6.6 s (F11: about 3 s against 9–10 s); no rejections, no accepted wrong answer,
    no distractor named, P0 10/10. On these fault families the model adds nothing the order does not.
    The default stays `model` (owner's decision, 2026-12-02).

- `edgeagent-simapp`, a simulated product application (`applications/simapp/`, design
  `docs/design/sim-product-app.md`), for evaluating the agent on init-sequence faults (F13) and stale
  peer connections (F14):
  - C++17, log4cplus (console to journald plus a size-capped rolling file), multi-threaded: main,
    init, video, net-accept, net workers, health, fault. sd_notify READY/STATUS/WATCHDOG; the watchdog
    is withheld when a thread (or the health thread itself) stops responding.
  - Nine init stages with stable log codes; HTTPS peer service (OpenSSL); GStreamer video from the
    IMX219 camera (`nvarguscamerasrc`) or a test pattern.
  - In-app faults from a root-owned scenario file (crash, slow stage, leak, misleading log, thread hang),
    with a ground-truth log agentd cannot read. With no scenario it injects nothing (release image).
  - `tools/peer_sim/peer_sim.py`: the host-side peer, normal or stale reconnect behaviour.
  - Yocto: package `edgeagentrt-simapp` (in the image packagegroup), per-device TLS key made on first
    start, `sim0` dummy interface via systemd-networkd.
  - Tests: `simapp.core` (config, scenario and its ownership rule, HTTP framing) and `simapp.smoke`
    (host run with a peer, crash, missing interface, refused scenario). Clean under ASan and TSan.
  - On the board (kit, no packages installed): journald, TLS from the host, test pattern at 30 fps,
    RSS about 19 MB; a hung video thread led to the systemd watchdog kill (`Result=watchdog`).
- F14 connection capture (`docs/architecture/connection-capture.md`):
  - `edgeagent-capture`: header-only capture (snaplen 128) of the service ports into a pcap ring with
    per-file boot metadata. It runs as its own user with only `CAP_NET_RAW` and starts before the
    network.
  - `edgeagent::netcap` and `edgeagent-conntrace`: a pcap reader and a per-connection timeline, with
    the findings `stale_connection_reset` (with the peer's reconnect), `connection_refused`,
    `peer_reset` and `local_reset`.
  - Unit tests: `netcap.conntrace`.
  - Checked on the board with real packets: refused SYNs and a full TLS session.
- F13 log baseline (`docs/architecture/log-baseline.md`):
  - `edgeagent::logbase` and `edgeagent-logbase` learn an application's normal runs from a journal
    export or a text log. The baseline has the init sequence with step times, the vocabulary, value
    and rate ranges, and periodic lines.
  - A run is checked for: steps stopped, missing, out of order or slow; new lines; count, value or
    rate out of range; a stopped heartbeat.
  - Tests:
    - `logbase.core`;
    - `logbase.simapp`: on real simapp logs, 3 held-out normal runs stay normal, and 7 faults are
      each detected.
  - Checked on the board's journal.
- C1, investigation of application and connection anomalies in agentd
  (`docs/design/anomaly-investigation.md`; pre-registration `docs/experiments/2026-12-03-c1-anomaly-reports.md`):
  - Two monitor threads: `apps` checks each application in `/etc/edgeagentrt/apps.d` against its log
    baseline and raises `app_anomaly`; `connections` traces the service ports from the capture files
    after this host sends TCP resets and raises `peer_connection_anomaly` (a stale connection, or
    refusals after the service was ready).
  - `edgeagent-ctl baseline learn|show`: a baseline only from finished runs that ended cleanly and
    check as normal against it, tied to the unit's binary (SHA-256); a baseline from another binary
    is not used.
  - A separate fixed workflow for the two events (`InvestigationRunner`); other event types keep the
    F08–F11 tool surface. New read-only evidence: the log deviation, the connection timeline, and
    probes of network, storage, video, time and the kernel log.
  - `rd_report` in the task report: summary, timeline since boot, deviations, probes (deterministic),
    and an assessment (category and side from candidates the evidence supports, cause, ruled out,
    reproduction, next checks). A model assessment is grounded (`checkAssessment`); a rejected one gets
    one retry, then the rule assessment is used. `--assessment rule` uses the rule only.
  - ai-worker: the `assessment` phase with a grammar narrowed to the candidates and the task's
    evidence ids (`schemas/tools/assessment_reply.v1.schema.json`).
  - Tests: `investigate.core` (probes, candidates and rule for each pre-registered scenario,
    grounding, detectors, the runner with a scripted model) and `investigate.simapp` (real simapp
    runs: baseline learning, six faults, rejected model answers, the daemon detecting a crash).
    Clean under ASan, UBSan and TSan.
- Configuration evidence, `get_unit_config` (P1, `docs/design/unit-config.md`), for investigations only:
  - what differs from a snapshot of the normal state in the files `apps.d` names (`config`), in the
    unit files of the application and its related units, and which units were added;
  - systemd's own messages about the unit, merged by kind;
  - certificates and keys (`private_files`) by metadata only; secret-looking values masked;
  - `edgeagent-ctl baseline learn-config|show-config`; `baseline learn` takes the snapshot too.
  - On C2's 12 faults (a development number): all key facts in the evidence for 7/12, from 0/24 before.

### Fixed
- The finding for a changed application setting names the setting (up to 3), not only how many differ.
- A unit that had used more than a minute of CPU time raised a false `app_anomaly` when it was stopped normally:
  systemd then writes "Consumed 23min 33.9s CPU time" instead of "21.5s", which no short baseline run contains.
- agentd's RSS grew with the app's journal (about 1 KiB a line, up to about 26 MB), found in E5. The app
  monitor's `AppLog` now builds its runs as lines arrive and lends them out without copying. `logbase::check`
  no longer copies each raw line. A long run keeps 3,000 lines instead of 10,000
  (`docs/experiments/2026-12-11-e5-agentd-rss-growth.md`).
- `unitStateText` (the report sentence for a service) kept a pointer into a temporary copy of the dependency
  list (use after free, found by ASan in E2 v5).
- `JsonWriter` no longer escapes valid UTF-8 byte by byte (it corrupted non-ASCII text).
