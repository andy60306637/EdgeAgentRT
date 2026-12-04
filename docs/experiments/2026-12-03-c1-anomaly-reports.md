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

(After the held-out run.)
