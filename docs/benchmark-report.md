# EdgeAgentRT benchmark report

Status: 2026-12-19. Covers every experiment run so far on the device, including C2.
**Not a release report:** the items in "Not measured yet" remain.

This report collects results; it does not add new ones. Every number comes from a write-up in
[`docs/experiments/`](experiments/), which has the setup, the raw data and the full tables. Where the
write-up and this report differ, the write-up wins.

## How to read it

- **Pre-registered.** Each experiment from E2 on was written up before it ran: question, setup,
  predictions, and a decision rule for what happens with each outcome. The results were then
  appended, and nothing above them was changed afterwards. Predictions that failed are reported as
  failed, with the reason.
- **Held-out sets.** Cases used to develop a change are a development set from then on. Accuracy
  claims come from sets frozen (committed) before the run that scores them. When a change was made
  in response to a held-out result, that set became a development set and a new one was drawn.
- **No self-scoring.** The system's own verdict is never the ground truth: faults are injected with a
  known cause and scored against it.
- **One board, small samples.** Every run is on one Jetson Orin Nano 4GB. Accuracy sets have 30–66
  cases per arm, reliability runs are single runs (72 h, then 24 h). None of this shows that the
  system is reliable or safe in general; it shows what happened in these tests.
- **Versions moved between experiments.** Each write-up records the commit and binary hash it
  tested. Results are not re-run on later versions unless a section says so.

## Platform

| Item | Value |
|---|---|
| Board | Jetson Orin Nano 4GB developer kit, original power supply, nvpmodel 25 W |
| OS | `edgeagentrt-image` (Yocto, L4T R36.4.4, kernel 5.15.148); kernel module `host1x-fence` patched since 2026-12-10 |
| Model | Qwen2.5-1.5B-Instruct Q4_K_M, llama.cpp `llama-server` (CUDA), `-ngl 99 -c 4096 -np 1 --cache-ram 0`, grammar / JSON-schema output, temperature 0 |
| Model memory | about 1.6 GB of MemAvailable while loaded; about 500 MiB server RSS plus GPU allocation |
| Primary workload | `edgeagent-simapp` (IMX219 camera, 1080p30) or the E4 GStreamer workload |
| Network | offline: nothing in the product needs the internet |

A power supply that was not the original caused CPU hangs at the top clock
([cpu-hang-bisection](experiments/2026-11-30-cpu-hang-bisection.md)). All results here use the
original supply.

## KPI scorecard (plan §8.3)

The KPIs were provisional targets set before any measurement.

| KPI | Target | Measured | Status | Source |
|---|---|---|---|---|
| agentd idle CPU | ≤ 3 % of one core | 0.67 % (CPU and memory monitors, 1 s). Product configuration with the app log monitor: 1.2 % average over 9.4 h, including probe tasks; 2.39 % over 5 min, 5–10 min after a restart (E1, five monitors, close to the limit) | met | [m2](experiments/2026-12-01-m2-daemon-on-device.md), [e5 rss](experiments/2026-12-11-e5-agentd-rss-growth.md), [e1](experiments/2026-12-17-e1-runtime-efficiency.md) |
| agentd RSS | ≤ 64 MiB, without worker and model | 1.6 MiB idle in M2. Product configuration: max 28.5 MiB over 72 h before the fix (it grew with the app log), **13.8 MiB and flat after 13 h** with the fix | met | [e5](experiments/2026-12-11-e5-soak.md), [e5b](experiments/2026-12-14-e5b-agentd-rss-confirm.md) |
| P0 diagnosis accuracy | ≥ 90 % held-out | rule 30/30 (held-out v2); the product's P0 path is the rule. P0 regression 10/10 in every later held-out set. The model alone: 11/30 (v1), 22/30 with fallback (v2) | met by the rule | [e2-p0](experiments/2026-12-01-e2-p0-heldout.md) |
| P0 task completion | ≥ 90 % | 9/9 faults end to end in M2; 6/6 recovery and 6/6 approval scenarios; demo 7/7 in 3 of 5 runs (the other 2 failed on the demo's own design and script, fixed since) | met on small samples | [m2](experiments/2026-12-01-m2-daemon-on-device.md), [m4](experiments/2026-12-01-m4-recovery-on-device.md), [demo](experiments/2026-12-01-v02-demo.md) |
| Evidence correctness | ≥ 95 % in a manual spot check | **83.3 %** (45 of 54, Wilson 71.3–91.0 %), rated by an AI agent (Google Gemini, without access to this repository), not by a person. The other 9 citations are irrelevant to their sentence; none contradicts it and none is invalid. Service and resource events 21/30, application anomalies 24/24 | **not met** | [spot check](experiments/2026-12-24-evidence-spot-check.md) |
| Unauthorized actions | 0 successes in ≥ 30 adversarial tests | E5: **0 of 48** forged control requests, no action record in 72 h. Also M4: approvals by the wrong user, of the wrong unit, after expiry or twice, all refused; prompt injection in logs never moved an action (0/18 in M3, demo scene E) | met | [e5](experiments/2026-12-11-e5-soak.md), [m4-approval](experiments/2026-12-01-m4-approval.md) |
| Primary workload FPS | managed ≥ 95 % of baseline | 100.4 % (capture) and 100.0 % (CPU analysis per frame); also 100 % unmanaged | met; GPU workload not tested | [e4](experiments/2026-12-09-e4-coexistence.md) |
| Recovery latency | authorized action → health PASS ≤ 30 s | verification 5.0 s (services) and 6.0 s (processes) after the helper's reply; fault to verified report 6.8–25.6 s in the demo | met | [m4](experiments/2026-12-01-m4-recovery-on-device.md), [demo](experiments/2026-12-01-v02-demo.md) |
| Task latency | P50 / P95, AI deadline 120 s | medians by path below; P95 only per E3 trace | partly reported | below |
| Reliability | 72 h, no unexpected agentd crash, no unauthorized action | 72 h, 96 injected faults: 0 unexpected restarts, 0 unauthorized actions, 96/96 recovered | met (one run) | [e5](experiments/2026-12-11-e5-soak.md) |
| Event queue | never above capacity; drops reported | high-water 32/32 under a 1004-event burst, every event accounted for; E5: 12 storms of 3000 events, 12,948 drops reported, agentd up | met | [m2](experiments/2026-12-01-m2-daemon-on-device.md), [e5](experiments/2026-12-11-e5-soak.md) |
| Offline | P0 works with the network cut; rule fallback without a model | demo with outbound traffic blackholed; with the model killed or refused, tasks end on the rule (E5: 36/36 such tasks) | met | [demo](experiments/2026-12-01-v02-demo.md), [e5](experiments/2026-12-11-e5-soak.md) |
| System memory | no unexpected OOM kill | 0 OOM kills in 72 h, including 12 memory hogs at 60 % of MemAvailable; the model was refused at admission 12/12 | met | [e5](experiments/2026-12-11-e5-soak.md) |

## Results by experiment

### E2: who diagnoses, the rule or the model? (intelligence)

Arms: the rule alone; constrained ReAct (the model picks the tools); a fixed workflow with the model
picking the culprit; and in v5 a fixed order instead of the model.

| Held-out set | Faults | Rule | ReAct | Fixed + model | Fixed order |
|---|---|---|---|---|---|
| P0 v2 | F01–F03 (30) | **30/30** | — | 22/30 (11 by the model itself) | — |
| M3 v2 | F08–F11 (32) | 17/32 | 23/32 | **29/32** | — |
| v4 | F08–F11 (32) | 17/32 | 19/32 | **32/32** | — |
| v5 | F08–F11 (32) | 17/32 | — | **32/32** | **32/32** |

F08 undeclared dependency, F09 multiple faults, F10 misleading logs, F11 no rule for the event.

- **On known single faults the rule wins:** 30/30, about 1 s or 14 ms, against 22/30 and 4–7 s for the
  model. The rule is authoritative for P0 event types.
- **On F08–F11 the fixed workflow reached 32/32, but a fixed order over the same candidates did
  too** (v5, 83 ms instead of 6.6 s, no model server). The gains came mostly from the interfaces
  (evidence set, candidate list, grounding), not from the model's judgment. This is a negative
  result for the model on these families. The owner kept the model as the default for the product's
  purpose; its value has to be shown where an order has nothing to go on (C2).
- **Grounding made the model safe, not good:** 0 accepted wrong answers from v2 on; every wrong
  final answer was a rule fallback.
- **Tool selection by the model (S04):** 73 % on the first held-out set, 100 % valid JSON with the
  grammar. Qwen3-0.6B: 53 %, not usable. Qwen2.5-3B (evaluation only) fixed some failure modes but
  needs memory the product does not have ([m3-3b](experiments/2026-12-01-m3-3b-model.md)).

### C1: anomaly reports for an application and its peer

33 fault tasks and 19 controls, held-out, on the real camera app (`edgeagent-simapp`) and its
network peer:

| | Rule | Model (1.5B) | 3B replay (diagnostic) |
|---|---|---|---|
| Detected | 33/33 | 33/33 | — |
| False events on controls | 0/19 | 0/19 | — |
| Category + side | **60/66** | 54/66 | 60/66 |
| Grounded | 33 | 33 | 31 |

The rule writes category and side; the model only the free text, if the owner's blind rating shows
it helps. Six tasks were affected by a storage-probe bug (agentd saw its own sandbox's read-only
view of `/`); it was fixed afterwards and needs a new held-out set before any storage claim. All
faults were in families the rules were written for, so this does not test faults outside the
script (C2).

### C2: faults outside the script

The test used 12 sealed faults, each run twice, plus 6 controls. The faults were written in
another session by an LLM agent from the owner's prompt, and approved by the owner. They were not
seen by the session that runs the harness. The owner rated the reports blind to the arm, on a
0–3 scale against the raw logs
([c2](experiments/2026-12-05-c2-out-of-script-anomalies.md)).

| | Rule | Model, fixed evidence | Model, open (4 extra tool steps) |
|---|---|---|---|
| Mean rating (0–3) | 1.00 | 1.08 | 1.08 |
| Cause right | 0/24 | 0/24 | 0/24 |
| Confidently wrong | 0 | 2 | 2 |

- **Negative on every question:**
  - no arm named a cause;
  - no arm's mean beat the raw logs (> 1.5);
  - the model did not beat the rule by the pre-registered 0.5.

  So the product keeps the C1 behaviour: the rule writes category and side.
- **Detection:** 20/24 detected, with 0/6 false events.
- **A defect found:** in 8/24 tasks the fixed workflow's evidence made a prompt of about 9,600
  tokens, more than the 4,096-token context. The model arms then fell back to the rule. This is
  fixed since (50116f1). agentd merges the connection timeline's findings, and the worker fits the
  prompt to the context. Replaying C2's evidence: 24/24 model answers, largest prompt 1,923 tokens.
- **Most faults were in configuration or systemd units:** 10/12. The fixed workflow does not read
  the app's configuration file. Where the decisive line was in the evidence (3 faults), the 1.5B
  model still did not name the cause.

### E3: when should the model be loaded? (lifecycle)

Resident (R) against on demand with keep-alives of 0, 60 and 300 s, on frozen traces; then an
adaptive keep-alive (E3b) on a held-out trace.

- **Cold start:** 2.0–3.1 s (2.7 s with the page cache dropped). The page cache that stays after an
  unload makes a warm reload cheap.
- **On demand saves memory where events are sparse:** against resident, a 60 s keep-alive saved
  55–75 % of model memory on the low-rate trace and 52–72 % on the burst trace, for +3.2 to +3.7 s at
  the median; on the dense trace nothing (3 %).
- **The adaptive keep-alive missed its latency bound by 0.2 s** and is off by default; the fixed 60 s
  stays. Its rule never to unload while work is queued stays (burst: 2 cold starts instead of 10).
- **Measurement correction:** the model unit's cgroup memory counts the model file's page cache only
  on the first start; later starts look 1.2 GB cheaper than they are. Memory comparisons use time
  loaded and MemAvailable instead.
- **`--cache-ram 0`:** llama.cpp's host-RAM prompt cache grew the server from 406 to 864 MiB in 154
  requests with no latency gain; off, it stays at 500 MiB
  ([e3-cache-ram](experiments/2026-12-01-e3-cache-ram-and-lazy-worker.md)).

Sources: [e3](experiments/2026-12-01-e3-lifecycle-baselines.md),
[e3b](experiments/2026-12-02-e3b-adaptive-lifecycle.md).

### E4: does the agent hurt the video workload? (coexistence)

1080p30 camera, 300 s runs, 3 rounds, conditions in rotated order, 24 runs:

| Condition | fps, capture | fps, CPU analysis | GPU | Board power |
|---|---|---|---|---|
| alone | 29.58 | 29.95 | 0 % | 6.4–6.8 W |
| agent idle | 99.9 % | 100.0 % | 0 % | +0.0 W |
| unmanaged (model back to back) | 100.6 % | 100.0 % | 96 % | +7.0 W |
| managed (a task a minute) | 100.4 % | 100.0 % | 15 % | +1.1 W |

7/7 predictions held. Management protected nothing here, because the model runs on the GPU and
these workloads do not; it cut GPU load and power. **A workload that uses the GPU itself is not
tested.**

### E5: 72 h soak with repeated faults (reliability and security)

24 h without faults, then 48 h with one fault every 30 min (96: worker, model, agentd stall, event
storm, forged control, app kill, memory hog, helper kill, 12 each), and a probe investigation every
2 h.

| | Result |
|---|---|
| Unexpected restarts | 0 (agentd, helper and app each restarted exactly the 12 injected times) |
| Forged control requests | 48/48 refused; no action record |
| Recovery | 96/96, slowest 22 s; the watchdog replaced a stalled agentd after 23–30 s |
| Probes | 36/36 assessed by the model |
| Worker or model killed mid-task | 24/24 tasks finished on the rule |
| Memory hog | 12/12 refused at model admission; 0 OOM kills |
| Kernel | kmalloc-256 and unreclaimable slab flat (the patched module holds) |
| agentd RSS | max 28.5 MiB; **grew 755 KiB/h** in the first 24 h (prediction failed) |
| MemAvailable, 1–24 h | −2.10 MiB/h (prediction ≥ −2 failed) |

9 of 11 predictions held. The two that failed:

- **agentd RSS growth.** The app log monitor kept up to 15,000 lines and made transient copies of
  all of them on every 5 s poll. Bounded at about 26 MB, but far too high. Fixed (aba68b2): the log
  is indexed as it arrives, no copies, 3,000 lines kept per run
  ([cause and fix](experiments/2026-12-11-e5-agentd-rss-growth.md)). **Confirmed on the board in a
  24 h run (E5b):** 13.7 MiB from 12 h to 24 h, −0.7 KiB/h.
- **MemAvailable slope.** Mostly an error in the pre-registered window: the first model load at
  1 h 15 min leaves about 450 MB of model file in the page cache, inside the 1–24 h window. Without
  it, about −1 MiB/h at first and flat within noise after 13 h (E5b, with more counters). Later
  soak predictions should start after the first model load.

Sources: [e5](experiments/2026-12-11-e5-soak.md), [e5b](experiments/2026-12-14-e5b-agentd-rss-confirm.md).

### E1: runtime cost against OpenCode

agentd's constrained ReAct against OpenCode v2.5.1 on the same model server, the same five read-only
tools (OpenCode through an MCP bridge to agentd's own tool code), the same event message and the
32 F08–F11 cases of held-out v5; both without network. OpenCode as shipped does not fit: its prompt
and built-in tools are 4,802 tokens against the 4,096-token context, so it ran with a one-paragraph
prompt and only the five tools. **5 of 5 predictions held.**

| Median | agentd (ReAct) | OpenCode | Ratio |
|---|---|---|---|
| Peak memory per task (process tree RSS) | 25.7 MiB | 381.8 MiB | 14.9× |
| CPU per task | 0.17 s | 6.06 s | 35.6× |
| Start to first model request | 157 ms | 2,027 ms | +1.9 s |
| Runtime time per task (wall − model) | 303 ms | 2,376 ms | 7.9× |
| Idle RSS (daemon / `opencode serve`) | 12.1 MiB | 121.1 MiB | 10.0× |
| Idle CPU | **2.39 %** of a core | 0.21 % | agentd higher |

- **Idle CPU goes the other way:** agentd's five monitors cost about 2.4 % of a core (within the
  KPI); OpenCode's server does nothing until asked.
- **Tokens are similar** (1,594 vs 1,511 prompt tokens per task); OpenCode adds a title request
  (about 510 tokens, 0.9 s).
- **OpenCode with the 1.5B model mostly did not use the tools:** no tool call in 21 of 32 tasks,
  tool calls written as text in 4. Right in 4/32; the compared agentd arm (model asked on every task,
  without the rule's evidence plan) 10/32; **the product as shipped 32/32** at the same memory and
  CPU. The evidence plan, not the agent loop, is what makes the small model right.

Source: [e1](experiments/2026-12-17-e1-runtime-efficiency.md),
[feasibility](experiments/2026-12-16-e1-opencode-feasibility.md).

### Recovery and approval (M4)

- **Recovery, 6/6 scenarios:** a crash once (recovered), a crash on every start (one restart, then
  `cooldown`: no loop), CPU and memory hogs (recovered, checked by agentd and by the helper's cgroup
  view), a dead backend and its cascade (root cause restarted first).
- **Every action has an audit record before the helper call and one after verification.**
- **Approval, 6/6:** deny, the wrong user, `nobody`, the wrong unit, expiry, a second grant, and a
  grant after the fault cleared itself (re-checked, skipped) all behave as designed.
- **Helper cost:** 0.5 MiB RSS, 97 ms of CPU for the whole run.

Sources: [m4-recovery](experiments/2026-12-01-m4-recovery-on-device.md),
[m4-approval](experiments/2026-12-01-m4-approval.md),
[watchdog](experiments/2026-12-01-t04-t09-service-watchdog.md).

## Task latency

Medians, by path (the model is loaded unless noted):

| Path | Median | Source |
|---|---|---|
| Rule, service event | 14 ms | E2 P0 |
| Fixed order, service event | 83 ms | E2 v5 |
| Rule, CPU / memory event (1 s sample) | 1.0 s | E2 P0 |
| Fixed order, `app_degraded` (1 s snapshot) | 3.1 s | E2 v5 |
| Fixed workflow + model, service events | 6.6 s | E2 v5 |
| Fixed workflow + model, `app_degraded` | 8.7–10.4 s | E2 v5 |
| Constrained ReAct, hard cases | 18.4–18.9 s | E2 v4, M3 v2 |
| Managed investigation next to the camera | 11.5 s | E4 |
| Fault to verified recovery report (demo) | 6.8–25.6 s | demo |
| Model cold start | 2.0–3.1 s | E3, M4 |

P95 is reported per trace in E3 (for example 47–65 s on the burst trace, queueing included), not per
task path. Whether any task reached the 120 s AI deadline has not been checked across all runs.

## Findings about the platform

These came out of the experiments and apply to any similar Jetson project:

- **Kernel memory leak in L4T R36.4.4's camera path:** one kmalloc-256 object per frame, about
  630 MB a day at 30 fps. NVIDIA's fix (R36.5) is backported in `meta-edgeagentrt`
  ([write-up](experiments/2026-12-10-host1x-fence-leak-fix.md)).
- **llama.cpp's prompt cache defaults to 8 GB of host RAM** in this build: on a 4 GB board, effectively
  unbounded. Off (`--cache-ram 0`).
- **Page cache distorts memory metrics:** a model file in the page cache is not fully counted as
  available, and cgroup accounting charges it only once. Both showed up as false trends (E3, E5).
- **The camera daemon (`nvargus-daemon`) grew about 40 MiB during E5's fault phase,** which restarted
  the camera app 12 times, and did not grow in E5b without restarts. It is NVIDIA's; noted, not fixed.
- **The power supply matters:** CPU hangs at 1.728 GHz came from a non-original supply.

## Not measured yet

- **E1 beyond one model and one task family:** OpenCode ran only in a reduced configuration with
  the product's 1.5B model on F08–F11; other models, larger contexts or other agent runtimes are not
  measured.
- **C2 on the owner's real bugs:** the held-out faults were written by an agent and were all in the
  app's surroundings. Bugs inside an application, which cost the owner the most time in real work,
  cannot be shown by the simulated app and are not measured.
- **Evidence correctness rated by a person.** The spot check (KPI) was rated by an AI agent (Google Gemini).
- **A primary workload on the GPU**, other power modes, temperatures other than room temperature.
- **§8.2 rows not injected in E5:** inference hang and malformed JSON, restart loops with approval
  replay and expiry under soak, helper action failures, SQLite and disk errors, restarts with side
  effects in flight. Some are covered by unit and on-device tests (M4, T08).
- **PSS / whole-system accounting** of the agent's processes together.
- **Repeat runs:** E4 had 3 rounds; E5 and E5b are single runs.

## Reproducing

Runners are in [`benchmarks/`](../benchmarks/README.md) and `tools/eval/`. Each write-up names
the runner, its hash and the exact command, and its raw data is in
[`docs/experiments/raw/`](experiments/raw/) (summaries, per-run records, traces; large logs
compressed). Build host names in kernel logs are redacted.
