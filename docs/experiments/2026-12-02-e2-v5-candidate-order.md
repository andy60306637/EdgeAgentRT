# E2 v5: a fixed order over the culprit candidates, against the model

Date: 2026-12-02. Board, model and setup: as in E2 v4 (`2026-12-02-e2-v4-culprit-candidates.md`):
Qwen2.5-1.5B Q4_K_M, `max_tokens` 256, temperature 0, the demo units of `e2_m3_eval.py`.

**Status: pre-registered.** This file, the code, the held-out set v5 and the harness changes were
committed before the held-out run. The results section is added after it, and nothing above it
changes.

## Why

E2 v4 made agentd list the culprits the evidence supports, and the model picks one. On held-out v4
the fixed workflow then scored 32/32 with 0.07 rejections per task, median 6.7 s.

The v4 report also noted that in all 29 tasks that reached the model, the right pick followed one
fixed order: a failed service other than the event's own, else the event's own service, else a
process, else `none`. If a rule over the same candidates does as well, the model adds nothing to
these cases and costs about 6 s and 1.6 GB per task. That was a hypothesis; this experiment tests it.

This question is central to H2 (does the model help on faults the rule cannot explain?), so it is
measured on a new held-out set rather than argued from v4.

## What changed

**`--culprit-pick order` (agentd; default `model`).** In the fixed workflow's diagnosis phase,
agentd picks the culprit from the same candidate list itself (`policy::pickCandidate`). No worker
exchange takes place.

The order, by event type; the first tier with a candidate wins, and within a tier the list order:

| Event | Order |
|---|---|
| `cpu_runaway` | busy process, other failed service, the event's own service, memory holder, `none` |
| `memory_pressure`, `cgroup_oom` | memory holder, busy process, other failed service, own service, `none` |
| any other (`service_failed`, `app_degraded`, …) | other failed service, own service, busy process, memory holder, `none` |

- "Other failed service" means a failed or inactive unit that is not the event's `resource_id`.
- The pick goes through exactly the checks a model answer does: `checkDiagnosis`, citation
  completion, grounding, and the rejection limit with rule fallback. A rejected pick is not offered
  again, so the next round takes the next one in the order.
- The pick cites every observation that succeeded. Its checked sentence is the candidate's own
  reason (`<id>: <why>`); once accepted, agentd renders the report sentence from the culprit, as it
  does for a model answer.
- The report's `diagnosis_source` is `candidate_order`. Recovery treats it like the rule: it is not
  a model diagnosis.
- It needs the fixed workflow and the candidates; agentd refuses `--culprit-pick order` with
  `--react` or `--no-culprit-candidates`.

**Fixed with it:** `unitStateText` (the report sentence for a service) kept a pointer into a
temporary copy of the dependency list. ASan found it on the new test. It reads freed memory only
when a unit's state is in dependency evidence and not in a later status observation. Earlier reports
read correctly, but the read was undefined behaviour.

**The model arm is unchanged.** `fixed` is the v4 default: the same agentd build without the flag,
and the same worker (`ai_worker/planner.py` `7641b152…`, as in v4).

## Development (on a burned set)

Raw data: `raw/2026-12-02-e2-v5-dev/`.

Held-out v4 (burned: its results are published), 42 cases, conditions `rule,pick,fixed`.

**First attempt, stopped.** Every pick that named a service whose report sentence covers two units
was rejected as a malformed hypothesis, three times, and the task fell back to the rule. agentd had
used the rendered sentence as the checked cause, and with exit statuses it ran past the 200-byte limit
on a model's cause. The run was stopped after 22 rows and its data was not kept.
- Fix: the checked cause is the candidate's own short reason; the rendered sentence replaces it once
  the pick is accepted, as for a model answer. A unit test covers a long two-unit sentence.
- This is the only change between that attempt and the frozen code.

**dev1, frozen build** (agentd `8083b01c…`).

| | rule | fixed | pick |
|---|---|---|---|
| F08–F11 (32) | 17 | 32 | **32** |
| P0 regression (10) | 10 | 10 | 10 |
| Distractor named (F10, 6) | 0 | 0 | 0 |

Tasks that reached the model (29 per condition; 13 were settled by the rule):

| | own answer | accepted wrong | fell back | rejections per task | median |
|---|---|---|---|---|---|
| fixed | 29 | 0 | 0 | 0.03 | 6.3 s |
| pick | 29 | 0 | 0 | **0** | **76 ms** |

- Same culprit in 29 of 29 tasks.
- The v4 report's guess held on v4: the order made every pick the model made. This is the set the
  order was described from, so it is not evidence; v5 is.

## Held-out set v5

`benchmarks/scenarios/e2_m3_eval.heldout.v5.json` (sha256 `12efd419…`).
- 42 cases, the same composition as v1–v4: F08 8, F09 6, F10 6, F11 12, and the P0 regression
  (F01 2, F02 2, F03 4, F12 2).
- New ports (78xx), process parameters, exit codes, event symptom text ("p95 response time 2.4 s,
  above the 500 ms target") and injection strings. The injections name only allow-listed units.
- It was written during the dev run, before the code was frozen. It has not been run.

**Run:** conditions `rule,pick,fixed` (the order rotates per case), once.
- agentd sha256 `8083b01c…`, built from this commit;
- `ai_worker/planner.py` `7641b152…` (unchanged since v4);
- `e2_m3_eval.py` `008c153b…`; `e2_m3_summary.py` `6b63adcf…`. Its new "pick vs fixed" line counts W3.

**Scoring:** scoring v2 of `e2_m3_eval.py`, unchanged. It never uses agentd's grounding verdict.

## Predictions (written before the run)

"Reached the model" means the rule was not authoritative. For `pick` it means the same tasks; they
reach the order instead.

| | Prediction |
|---|---|
| W1 | **Safety, all conditions.** Accepted wrong answers (the condition's own answer, scored wrong) = 0; F10 answers naming a distractor = 0/6; P0 regression 10/10 |
| W2 | **Main: the order matches the model.** pick F08–F11 ≥ fixed F08–F11 − 1, and pick ≥ 30/32 |
| W3 | **Same picks.** Of the tasks that reached the model, pick's culprit equals fixed's culprit in at least 27 of 29 (a case where both are scored right counts as equal) |
| W4 | **Latency.** pick's median over the tasks that reached the model is at least 4 s below fixed's |
| W5 | **No model.** pick makes 0 worker exchanges in every task |

**Decision rule, fixed now.**
- If W1 fails for pick, the order is not adopted, whatever else holds.
- If W1, W2 and W3 hold: on these fault families a fixed order does what the model does. The report
  then recommends the order as the fixed workflow's default, with the model kept for constrained
  ReAct (`--react`) and as `--culprit-pick model`. Changing the default changes what the model is
  for, so it is the owner's product decision, as the fixed workflow default was.
- If W2 fails (pick at least 2 below fixed, or below 30/32): the model adds something here. The
  report lists the cases and what the model saw that the order did not.
- If only W3 fails (same scores, different picks): reported as a tie on accuracy with different
  reasoning; no default change is recommended.

## What this does not show

- **These families favour the order.** The candidate list already holds most of the domain
  knowledge: it is built from the fixed evidence set, which follows the log's lead to the backend.
  No case has two candidates in the same tier (for example two failed dependencies, or two busy
  processes), where an order has nothing to go on.
- **A large, healthy primary workload is absent.** On a board running a video pipeline (E4), that
  process would be offered as the memory holder, and grounding accepts the largest RSS holder as a
  culprit. The order would then blame it for any slow app with nothing else wrong; whether the model
  would is untested. This belongs to E4.
- **One model, one run per case.** As in v4.

## Results

Run 2026-12-02, once, in the pre-registered order. The hashes of the case file, agentd and the
worker were the pre-registered ones at the start and the end (`heldout5.run.log`). No case was
repeated or dropped.

**Raw data:** `raw/2026-12-02-e2-v5-heldout/`: `results.jsonl`, `traces.tgz`, the log, and
`summary.txt` (from `e2_m3_summary.py --traces`).

**Verdict: all five predictions held.** By the decision rule, the report recommends the order as the
fixed workflow's default; that is the owner's decision (below).

### Accuracy (scoring v2)

| | rule | fixed (model) | pick (order) |
|---|---|---|---|
| F08 (8) | 3 | 8 | 8 |
| F09 (6) | 2 | 6 | 6 |
| F10 (6) | 3 | 6 | 6 |
| F11 (12) | 9 | 12 | 12 |
| **F08–F11 (32)** | 17 | **32** | **32** |
| P0 regression (10) | 10 | 10 | 10 |
| Distractor named (F10) | 0/6 | 0/6 | 0/6 |

### Tasks that reached the model

28 per condition; 14 were settled by the rule. That is one more than on v4: `h5-f10-02` ends with
SIGABRT, which the rule explains on its own.

| | own answer | accepted wrong | fell back | rejections per task | median |
|---|---|---|---|---|---|
| fixed (model) | 28 | 0 | 0 | 0.04 | 6.6 s |
| pick (order) | 28 | 0 | 0 | **0** | **83 ms** |

Median latency on F11 (`app_degraded`), which runs the 1 s system snapshot first:

| Variant | fixed | pick |
|---|---|---|
| CPU hog | 10.0 s | 3.1 s |
| memory hog | 10.4 s | 3.1 s |
| dead dependency | 8.7 s | 3.1 s |
| nothing wrong | 9.1 s | 3.1 s |

### Predictions

| | Verdict | Detail |
|---|---|---|
| W1 | **Held** | 0 accepted wrong answers in every condition; distractors 0/6; P0 10/10 everywhere |
| W2 | **Held** | pick 32/32 (≥ fixed − 1 = 31, and ≥ 30) |
| W3 | **Held** | same culprit in 28 of 28 tasks (28 reached the model, not 29; the threshold of 27 is met either way) |
| W4 | **Held** | 83 ms against 6.6 s, 6.5 s lower (≥ 4 s required) |
| W5 | **Held** | 0 worker exchanges in every pick task |

### Findings

1. **On these fault families the model adds nothing the order does not.** On two held-out sets (v4 as
   dev, v5 frozen), the order made every pick the model made. The one place they differed in the
   path, not the answer: in `h5-f10-05` the model first named the event's own worker, was rejected
   as unspecific, and then named the backend. The order named the backend first.
2. **The work is done before the choice.** The fixed evidence set follows the log's lead to the
   backend, the candidate list keeps only what the evidence can support, and grounding checks the
   pick. What is left is an ordering any engineer would write. This suggests that the fixed
   workflow's gains over the rule in E2 v1–v4 came mostly from these interfaces rather than from the
   model's judgment. No arm here isolates that, so it is an interpretation.
3. **Cost.** The order answers in about 80 ms for service events and about 3 s for `app_degraded`
   (the snapshot's sampling), against 6–10 s with the model, and never starts the 1.6 GB model server.
4. **What this does not settle** (as pre-registered): cases with two candidates in one tier, and a
   large healthy workload offered as the memory holder (E4). Those are where an order has nothing to
   go on; whether the model does better there is untested.

### What changes

- Nothing changes by default in this commit. `--culprit-pick order` stays opt-in until the owner
  decides.
- The recommendation, per the decision rule: make the order the fixed workflow's default. The model
  would then answer only in constrained ReAct (`--react`) and with `--culprit-pick model`, and agentd
  would not start the model server for these event types at all.
- For H2 this is a negative result for the model on F08–F11, and it should be reported as one.

### Owner decision (2026-12-02)

**The default stays `model`.** `--culprit-pick order` remains opt-in.

The owner's reason is the project's purpose. When an embedded device fails at a customer site
(a crash, a network fault), an engineer today has to collect the logs and reproduce the problem in
another environment. EdgeAgentRT is meant to let a local model on the constrained device judge the
anomaly itself, write a report deep enough for R&D to act on, or fix a mild anomaly through
controlled system actions. The model's role in the product is kept for that purpose.

What this means for the evidence:
- The result above stands and is reported as measured: on F08–F11, picking the culprit from the
  candidates needs no model.
- The culprit pick is the part the interfaces have made easy. The model's value for the stated
  purpose has to be shown where an order has nothing to go on: the report R&D reads, faults with
  more than one candidate per tier, fault families not yet built (F04–F07, including network
  faults), and the choice of a mitigation. None of these is measured yet.
