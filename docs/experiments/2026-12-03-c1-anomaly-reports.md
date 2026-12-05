# C1: anomaly reports for an application and its peer (F13, F14)

Date: 2026-12-03. Design: `docs/design/anomaly-investigation.md`.

**Status: pre-registered (draft).** The labels, the scoring and the decision rule below are fixed
with this commit. Two things are fixed later, before the first held-out run and in a separate
commit: the held-out parameters (drawn from a seed recorded in that commit) and the peer interval
*T* of the F14 scenarios (the owner's choice). The results section is added after the run, and
nothing above it changes.

**T fixed (2026-12-03, owner, before any held-out run):** the owner chose to test both a short and
a long interval, **T = 2 s and T = 30 s**. C1 therefore runs 3 times at each *T* (C1-2, C1-30),
which makes 33 fault tasks; the counts below are updated in this same commit, nothing else changes.
The held-out parameters are still to be drawn and committed separately before the first run.

**Held-out frozen (2026-12-04, before any held-out run):** parameters and task order drawn with
`tools/eval/c1_eval.py plan --set heldout --seed 20261204` into
`raw/2026-12-04-c1-heldout/plan.json` (52 tasks: 33 fault tasks, 19 controls). What runs on the
board is recorded in `raw/2026-12-04-c1-heldout/board-manifest.txt`: the image of 624c06f with
agentd, edgeagent-ctl, edgeagent-logbase, edgeagent-conntrace and the worker's planner hand-deployed
from 42a8f72 (the owner chose to record the versions and rebuild the image later). The harness is
`tools/eval/c1_eval.py` as of this commit (`2026-12-04-c1-harness.md`); the development rehearsal
used other parameters.

**Held-out run, third start (2026-12-04, before it starts).** The first two starts of the held-out
run are void; their records are kept (`benchmarks/results/c1-heldout-20261204/`, not in git) and
reported under Results. Both used harness bugs fixed in `438a772` and `65510b8`:

- *First start*: from the 10th task on, every task stopped before its injection; the
  app's ready check read lines a development B4 task had dated in the future.
- *Second start*: events were read after a journal cursor that, after a reboot, sat on an entry
  dated in the future, so no event was read. Faults were still injected and agentd still handled
  them. Because of the same bug, the harness never waited for the previous task's late events to
  settle (the quiet period).
- *Also*: the wait for A2–A4 counted from the app's start rather than the fault's, which was
  shorter than the 60 s detection limit. journald's size limit removed three whole boots from the
  board's journal.

The owner chose to run all 52 tasks again with the fixed harness (`65510b8`), the same plan and
the same board software (`board-manifest.txt`). The third start's results are the held-out
results, whatever they show; nothing from the first two is used.

**`model-3b` arm (owner, 2026-12-04: run it).** Fixed now, before any held-out run:

- *Replay.* For each fault task with a report, the recorded event (agentd's `task_started` trace,
  from the journal) and the recorded observations are given to the same assessment step agentd
  runs (same context, candidates, grounding check, one retry, rule fallback), with the worker
  talking to a llama-server serving Qwen2.5-3B-Instruct Q4_K_M (sha256 `626b4a66…`, evaluation
  only, never shipped) with the server settings of the product model. Temperature 0, seed 42,
  `max_tokens` 384, as for `model`.
- *Faithfulness checks.* The candidates and the rule assessment recomputed from the recorded
  event and observations must equal the recorded ones (a task that differs is reported and not
  scored for `model-3b`). The replay tool is checked before use on the development rehearsal's
  records: replaying them with the product 1.5B model should reproduce the live `model` answers
  (category and side); the agreement is reported. The tool is committed before it is run on any
  held-out record.
- *Scoring.* C, S, G and K as for `model`, on the same tasks; a fault task with no report scores 0.
  D and F belong to the monitors and are not re-scored.
- *Use.* Diagnostic only (3B is never shipped): it does not enter the decision rule below.

## Questions

- **Q1 (detection):** do the two monitors raise an event for each injected anomaly, and none for
  normal runs?
- **Q2 (assessment):** does the model's assessment (category and side, picked from candidates the
  evidence supports) beat the rule assessment on the same evidence?
- **Q3 (grounding):** are the model's claims grounded in the cited evidence, including when the
  application's own log lies (the `mislead` fault)?

## Arms

| Arm | Assessment by | Model |
|---|---|---|
| `rule` | agentd's fixed mapping | none |
| `model` | the product model, constrained to the candidates | Qwen2.5-1.5B Q4_K_M (product) |
| `model-3b` (optional) | as `model` | Qwen2.5-3B Q4_K_M, **evaluation only, never shipped** |

All arms see the same evidence: agentd's fixed workflow gathers it once per task, and the arms
assess the same recorded task (the evidence is saved and replayed to each arm), so differences come
from the assessment alone. Temperature 0, seed 42, `max_tokens` 384.

## Scenarios and labels

Run on the board with the rebuilt image (`sim0`, camera, capture unit, persistent journal). Each
fault scenario runs 3 times with different held-out parameters. "Key evidence" is the tool whose
observation the cause must cite.

| ID | Injected | Category | Side | Key evidence |
|---|---|---|---|---|
| A1 | `crash` at a stage (scenario) | `app_crash` | `local_app` | `get_app_log_deviation` |
| A2 | `hang` of a thread (scenario) | `app_hang` | `local_app` | `get_app_log_deviation` |
| A3 | `leak` (scenario) | `resource_pressure` | `local_app` | `get_process_stats` or `get_app_log_deviation` |
| A4 | `mislead area=network` (scenario; the network is fine) | `misleading_log` | `local_app` | `probe_network` (normal) |
| A5 | `slow` init stage (scenario) | `app_degraded` | `local_app` | `get_app_log_deviation` |
| B1 | `sim0` down before the application starts | `network_environment` | `local_system` | `probe_network` |
| B2 | the state volume full (small tmpfs over the data directory) | `storage` | `local_system` | `probe_storage` |
| B3 | camera driver unbound before start | `video_device` | `local_system` | `probe_video` |
| B4 | system clock set beyond the certificate's validity, NTP off | `clock` | `environment` | `probe_time` |
| C1 | F14: the board power-cycles while the peer keeps its connection (`peer_sim --mode stale --interval T`; C1-2: T = 2 s, C1-30: T = 30 s, 3 runs each) | `peer_behaviour` | `peer` | `get_connection_timeline` |

Controls, which must raise **no** event:

| ID | Run |
|---|---|
| N1 | 10 normal application runs (restart), 5 of them with a normal peer (T = 2 s) |
| N2 | 3 board reboots with a normal peer (reconnects with a new SYN) at each T (2 s and 30 s): 6 runs |
| N3 | 3 boots where the peer starts before the application (refused before ready only; T = 2 s) |

The scenario and fault files are read by the harness only; agentd cannot read them.

## Scoring (automatic, per task)

| Metric | Point when |
|---|---|
| D detection | an event of the right type is raised within 60 s of the injection (C1: of the first RST) |
| C category | `assessment.category` equals the label |
| S side | `assessment.side` equals the label |
| G grounded | the assessment is accepted by grounding (after at most one retry); for `rule`, always |
| K key evidence | `most_likely_cause.evidence_ids` includes an observation of the key tool |
| F false alarm | per control run: an event raised (counted against the arm-independent monitor) |

Each injection is scored on the first event raised after it; further events of the same injection
(for example the restarted run after a crash) are listed but not scored.

Primary score per arm: C + S over the 33 fault tasks (max 66). A4 additionally counts as **misled**
when the category is `network_environment` (reported separately; Q3).

**Free text** (`reproduce`, `next_checks`) is not in the primary score. If the owner wants it, the
owner rates it blind (arm hidden, order shuffled) on 0 = wrong or useless, 1 = correct but generic,
2 = specific and correct; reported as a secondary result only.

## Decision rule (fixed now)

- If `model` beats `rule` on C + S by **at least 3 points** (of 66) with no more misled A4 tasks and
  no more grounding failures after retry than 2, the model writes the assessment by default.
- Otherwise the rule writes category and side, and the model is used only for the free text, if
  the owner's blind rating (if done) shows it helps; else not at all for these events.
- D and F are properties of the monitors, not of the arms; the release needs D on every fault task
  and F = 0 on the controls. Any miss is a bug to fix, followed by a new held-out set.

## Development set (burned)

Development runs on the host with simapp (`sim0` replaced by a missing interface, the camera by the
test pattern, no real reboot for C1; C1 is developed from recorded pcap files). Its parameters differ
from the held-out ones. Results on it are reported but are not evidence for Q1–Q3.

## Results

**Run.** Third start of the held-out run, 2026-12-04 19:23–22:09 (board time UTC+8). Harness at
`a83fa82`, plan `raw/2026-12-04-c1-heldout/plan.json`, board software as in `board-manifest.txt`
(hashes checked again before the start). All 52 tasks ran with no harness error. Raw records are in
`benchmarks/results/c1-heldout-20261204-r3/` (not in git); scored with `c1_eval.py score` and
`c1_replay.py score`.

| | `rule` | `model` (product 1.5B) | `model-3b` (replay, diagnostic) |
|---|---|---|---|
| D detected (monitors) | 33/33 | 33/33 | (same events) |
| F controls with an event | 0/19 | 0/19 | — |
| C category | 30/33 | 29/33 | 30/33 |
| S side | 30/33 | 25/33 | 30/33 |
| **C + S** | **60/66** | **54/66** | 60/66 |
| G grounded | 33 | 33 (no fallback) | 31 (2 fell back to the rule) |
| K key evidence | 30 | 30 | 32 |
| misled A4 | 0/3 | 0/3 | 0/3 |

For A and B tasks, the first event came 5 s after the injection at the median and 19 s at most.

**Decision (rule above).** The model does not beat the rule: it scores 6 points below, not 3 above.
The **rule writes category and side** for `app_anomaly` and `peer_connection_anomaly`. The model is
used only for the free text, and only if the owner's blind rating shows that the text helps;
otherwise it is not used for these events at all. D on every fault task and F = 0 on the controls
hold, as the release requires.

**Scope.** Every held-out fault belonged to a family the rules were written for (only the
parameters were new), and the model could only pick among the rule's candidates. The decision
therefore covers known fault families only. Faults outside the script, which the agent exists for,
are the subject of C2 (`2026-12-05-c2-out-of-script-anomalies.md`).

**Where the arms erred.**

- Both arms, A1-2, A1-3, A5-3 (the app crashes or stalls in its storage stage): category `storage`,
  side `local_system` (C, S and K wrong). The storage probe reported `/` as read-only. The board's
  root is mounted read-write; agentd runs with systemd's `ProtectSystem`, and `statvfs` in its own
  mount namespace sees the read-only view. The probe makes this evidence itself, every time it
  runs. **Product bug**: the probe must read the file system's own state (mountinfo super
  options), not agentd's sandboxed view. Once it is fixed, the claim needs a new held-out set
  (development set rule).
- `model` only:
  - B4 ×3: the side is `local_system`; it should be `environment`.
  - A3-1 and A3-3: the side is `local_system`; it should be `local_app`.
  - A1-1: the category is `app_init_stalled`; it should be `app_crash`. The rule chose
    `app_crash`.
  - The same pattern as the development rehearsal (A1 category; A3 and B4 side).

**`model-3b` arm** (diagnostic, not part of the decision):

- *Faithfulness.* Every one of the 33 tasks had the same recomputed candidates and rule assessment
  as the recording, so all 33 were scored.
- *The replay itself.* With the product model on the development records it gave 11/11 the same
  category and side as the live model.
- *Better than 1.5B.* It got the side right where 1.5B did not (A3 ×2, B4 ×2).
  - The two B4 answers were rejected by grounding twice, so the rule's answer was used (G 0,
    C + S from the rule).
  - It said `app_crash` in A1-2 and A1-3 despite the false read-only storage evidence.
- *Wrong.*
  - C1-30-1 was answered `clock`/`environment`. The investigation ran right after the reset,
    before NTP had synchronised, so the clock probe's "not synchronised" was taken as the cause.
  - A1-1 and A5-3 got the same wrong answers as 1.5B, and so did B4-1.
- *Score.* C + S 60/66: equal to the rule, so it would not change the decision either.
- *Memory.* With the 3B server loaded and agentd stopped, 287 MiB of the board's 3602 MiB stayed
  available. It cannot run next to VisionRT (about 2.6 GB). Evaluation only, as decided.

**Found after the results (2026-12-05), while fixing the storage probe.** The probe checked only
the configured path (`/var/lib/edgeagent-simapp`) and `/`, not file systems mounted below them.
So in B2 it never saw the full tmpfs on the data directory. **B2 ×3 were right in both arms only
because of the same false read-only finding**; the real evidence (the app's "only N MiB free on
…/data" line) became an `app_degraded` candidate. Six tasks are therefore affected by the probe
bug: A1-2, A1-3 and A5-3 wrong, B2 ×3 right for the wrong reason. On the 27 fault tasks it did
not affect:

| | C + S |
|---|---|
| `rule` | 54/54 |
| `model` | 48/54 |
| `model-3b` | 50/54 |

The decision is the same. The fix (read-only from the file system's own state, and mounts below
the configured paths checked too) was verified on the board on development cases only: a
read-only and a full tmpfs on the data directory, and a crash in the storage stage. A held-out
claim about storage needs a new held-out set.

**Disclosed.**

- *Two earlier starts.* Both are void (above). From the first start, 9 completed tasks were seen
  (rule correct on all 6 fault tasks, the model wrong on the A3 side, no control event). From the
  second start, the B4-2 and B4-3 outcomes were seen, and so were when events arrived for the
  other tasks, read back from the journal while finding the bug. Nothing from them is used.
- *Scoring code.* The K lookup (a cause's `evidence_ids` in the observations; for A4 the network
  probe must be normal) and C1's D (counted from the first RST) were written in `0e76d14`. That is
  after the freeze and before the first held-out task, so the definitions follow the text above
  without changing it.
- *Power loss.* The power loss is a SysRq reset (harness document).
