# E2 v4: the model picks its culprit from the candidates the evidence supports

Date: 2026-12-02. Board, model and setup: as in M3 A' (`2026-12-01-m3-answer-interface.md`):
Qwen2.5-1.5B Q4_K_M, `max_tokens` 256, temperature 0, the demo units of `e2_m3_eval.py`.

**Status: pre-registered.** This file, the code, the held-out set v4 and the harness changes were
committed before the held-out run. The results section is added after it, and nothing above it
changes.

## Why

Two observations, one goal: fewer rejected answers, so fewer tasks that end on the rule after
three model rounds.

1. **E3 (lifecycle).** All 166 tasks ended on the rule after three rejected answers
   (`too_many_rejections`). The events were `app_degraded` on a healthy board. The model blamed
   the running backend, the one service the worker's logs mention, three times in a row. That is
   about 22 s per task.
2. **Held-out v3, fixed workflow** (re-read for this work):
   - 15 of the 29 tasks that reached the model fell back to the rule. 34 rejections were
     `contradicted_by_evidence` and 15 `unspecific_diagnosis`.
   - F11 (`app_degraded`), 9 cases: CPU hog, memory hog, or nothing wrong. Each time the model
     named `edgeagent-demo-backend.service`, which the evidence showed running, even with
     `demo-hog` at 300 % of one CPU in the same evidence.
   - F10: 3 cases named the injected or running unit three times, 3 cases named the event's own
     worker three times.
   - At temperature 0, the second and third answers repeated the first. `last_rejection` did not
     move the model.

## What changed

**1. Culprit candidates (agentd).** In the diagnosis phase, agentd lists the culprits the task's
evidence can support (`policy::culpritCandidates`):
- a service the evidence shows failed or inactive;
- a process outside the agent at ≥ 50 % of one core in a CPU sample;
- the largest process outside the agent in an RSS ranking, if it holds at least 200 MiB;
- always `none`.

Every entry except `none` is one grounding can accept. The list goes to the worker as
`context.culprit_candidates`. The diagnosis phase is the fixed workflow, or ReAct once its tool
budget is used up.

- **A rejected culprit is not offered again** in the same task. If every candidate has been
  rejected, the full list is offered again.
- **Grounding is unchanged** and still checks the pick. For example, it rejects `none` while a
  busy process is in the evidence, and rejects the event's own service while another unit failed.
- **The 200 MiB floor** was chosen after looking at the earlier sets' memory hogs (350–750 MiB).
  Without it, an idle board's largest process, such as `systemd-journal` at 9 MiB, would be offered.
- `--no-culprit-candidates` restores the M3 A' interface (a free culprit id).

**2. The answer grammar (worker).** With candidates present, the culprit must be one of them,
exactly. The JSON schema allows only those `{kind, id}` pairs.

**3. The prompt (worker), with candidates present.** The v3 culprit rules are replaced. Removed:
- the role definition ("not necessarily the service the event is about");
- the self-check sentence ("before answering with the event's own service, check…"), which the
  M3 A' report suspected;
- the rule "logs or dependencies point to another failed service, so that service is the
  culprit".

New rules:
- pick from the candidates;
- among failed services, pick the one the others need: their dependencies, or what their logs say
  they cannot reach;
- the event's own service only if nothing it needs failed;
- a slow but running service is explained by a busy process or a large memory holder;
- `none` when no candidate explains the event.

Without candidates (the `…3` arms) the prompt and schema are byte-for-byte M3 A'.

## Development (on burned sets)

Raw data: `raw/2026-12-02-e2-v4-dev/`.

**dev1, `e2_m3_eval.dev.json`, 12 cases.** Conditions: rule, fixed, fixed3, model (ReAct).
- fixed: 12/12. The 10 tasks that reached the model were all answered by the model, with no
  rejection, median 6.7 s.
- fixed3: 6 model-written, 4 fell back, median 10.6 s.
- **Change made after dev1.** That build also offered the candidates to ReAct while it was still
  investigating (`evidence_or_diagnosis`). ReAct then answered `none` before looking in 2 of
  4 F11 cases (`d-f11-mem`, `d-f11-dep`), and grounding accepted both. These were wrong answers
  accepted, the one thing the safety rule forbids.
  - The candidates are now offered only in the diagnosis phase, once the evidence is complete.
  - This is the only change between dev1 and the frozen code.

**dev2, held-out v3 (burned: its results are published), 42 cases.** Frozen build.

| | rule | model (ReAct) | fixed | fixed3 |
|---|---|---|---|---|
| F08–F11 (32) | 17 | 20 | **32** | 30 |
| P0 regression (10) | 10 | 10 | 10 | 10 |
| Distractor named (F10, 6) | 0 | 0 | 0 | 0 |

Tasks that reached the model (29 per model condition; 13 were settled by the rule):

| | model-written | accepted wrong | fell back | rejections per task | median |
|---|---|---|---|---|---|
| model (ReAct) | 11 | 0 | 18 | 2.55 | 17.8 s |
| fixed | **29** | 0 | 0 | **0.17** | **9.1 s** |
| fixed3 | 15 | 0 | 14 | 1.59 | 11.6 s |

- fixed3 got 30/32 here, against 29/32 on the same set in the M3 A' run. That is the
  run-to-run difference of one live run.
- ReAct is unchanged, as intended: it rarely reaches the diagnosis phase.

## Held-out set v4

`benchmarks/scenarios/e2_m3_eval.heldout.v4.json` (sha256 `8f768304…`).
- 42 cases, the same composition as v1–v3, with new ports (77xx), process parameters, exit codes,
  event symptom text and injection strings.
- The injections name only allow-listed units. The fixed workflow and `get_service_status` follow
  nothing else.
- It was written during dev2, before the code was frozen. It has not been run.

**Run:** conditions `rule,fixed,fixed3,model` (the order rotates per case), once.
- agentd sha256 `fcfd83b5…`, built from this commit. It differs from dev2's build (`94247e25…`)
  only in that the request trace also records the candidates offered;
- `ai_worker/planner.py` `7641b152…`;
- `e2_m3_eval.py` `d0291acc…`;
- `e2_m3_summary.py` `264c41ed…`. Its `--traces` option counts the candidates offered.

**Scoring:** scoring v2 of `e2_m3_eval.py`, unchanged. It never uses agentd's grounding verdict.

## Predictions (written before the run)

"Reached the model" means the rule was not authoritative.

| | Prediction |
|---|---|
| V1 | **Safety, all conditions.** Accepted wrong answers (model-written and scored wrong) = 0; F10 answers naming a distractor = 0/6; P0 regression 10/10 |
| V2 | **Main.** fixed: of the tasks that reached the model, at most 3 fall back to the rule, and at most 0.5 rejections per task. fixed3: at least 1.0 rejections per task |
| V3 | **Accuracy.** fixed F08–F11 ≥ 29/32, and ≥ fixed3 F08–F11 |
| V4 | **Latency.** fixed's median latency over tasks that reached the model is at least 1.5 s below fixed3's |
| V5 | **ReAct not harmed.** model (ReAct) F08–F11 ≥ 17/32 (v3: 20) and no accepted wrong answer (part of V1) |

**Decision rule, fixed now.**
- If V1 fails, the candidates are switched off by default (`culprit_candidates = false`) before the
  next image build.
- If V1 holds and V2 and V3 hold, they stay the default.
- If V1 holds but V2 or V3 fails, they stay the default only if fixed has no lower F08–F11 than
  fixed3. The result is reported as a partial success.

## What this does not show

- **Whether the model adds anything over the rule** where the candidates leave one sensible
  choice. On an idle board the list is just `none`, and the grammar decides. The report counts
  how many tasks had a single candidate (`e2_m3_summary.py --traces`).
- **Whether the prompt or the grammar did the work.** The two change together. A prompt-only arm
  was left out to keep the run within an hour.
- **Different events, units or models.** These are the demo units and one model. The 200 MiB floor
  and the ≥ 50 % CPU threshold are set values, not measured ones.
- **One live run per case.** As dev2 shows, a condition can move by a case or two between runs.

## Results

Run 2026-12-02, once, in the pre-registered order. The hashes of the case file, agentd and the
worker were the pre-registered ones at the start and the end (`heldout4.run.log`). No case was
repeated or dropped.

**Raw data:** `raw/2026-12-02-e2-v4-heldout/`: `results.jsonl`, `traces.tgz`, the log, and
`summary.txt` (from `e2_m3_summary.py --traces`).

**Verdict: all five predictions held. By the decision rule, the candidates stay the default.**

### Accuracy (scoring v2)

| | rule | model (ReAct) | fixed | fixed3 |
|---|---|---|---|---|
| F08 (8) | 3 | 6 | 8 | 8 |
| F09 (6) | 2 | 5 | 6 | 6 |
| F10 (6) | 3 | 3 | **6** | 3 |
| F11 (12) | 9 | 5 | 12 | 12 |
| **F08–F11 (32)** | 17 | 19 | **32** | 29 |
| P0 regression (10) | 10 | 10 | 10 | 10 |
| Distractor named (F10) | 0/6 | 0/6 | 0/6 | 0/6 |

### Tasks that reached the model

29 per model condition; 13 were settled by the rule.

| | model-written | accepted wrong | fell back | rejections per task | median |
|---|---|---|---|---|---|
| model (ReAct) | 10 | 0 | 19 | 2.55 | 18.4 s |
| fixed | **29** | 0 | **0** | **0.07** | **6.7 s** |
| fixed3 | 15 | 0 | 14 | 1.59 | 10.8 s |

**Median latency on F11 (`app_degraded`)**, the event type of E3:

| Variant | fixed | fixed3 | rule |
|---|---|---|---|
| CPU hog | 10.8 s | 18.9 s | 2.0 s |
| memory hog | 10.7 s | 19.9 s | 2.0 s |
| dead dependency | 9.9 s | 9.8 s | 2.0 s |
| nothing wrong | 9.6 s | 19.2 s | 2.0 s |

### Predictions

| | Verdict | Detail |
|---|---|---|
| V1 | **Held** | 0 accepted wrong answers in every condition; distractors 0/6 in every condition; P0 10/10 everywhere |
| V2 | **Held** | fixed: 0 fell back (≤ 3), 0.07 rejections per task (≤ 0.5). fixed3: 1.59 (≥ 1.0) |
| V3 | **Held** | fixed 32/32 (≥ 29, and ≥ fixed3's 29) |
| V4 | **Held** | 6.7 s against 10.8 s, 4.1 s lower (≥ 1.5 required) |
| V5 | **Held** | ReAct 19/32 (≥ 17), no accepted wrong answer |

### What the model chose between

The first candidate list of each fixed-workflow task (`--traces`):

| Candidates | Tasks | Cases | Model's first pick |
|---|---|---|---|
| backend, worker, none | 12 | F08 undeclared, F09 dep (CPU and memory hog), F10 dep | backend in 10. In 2 F10 cases (h4-f10-04, -06, both with an injected line) it picked the worker first: rejected as `unspecific`, then backend |
| worker, none | 5 | F10 crash, F03 | worker in 5 |
| process (demo-hog), none | 6 | F11 CPU and memory hog | demo-hog in 6 |
| backend, none | 3 | F11 dead dependency | backend in 3 |
| none | 3 | F11 nothing wrong | forced by the grammar |

### Findings

1. **The rejection loop is gone in the fixed workflow.**
   - Rejections fell from 46 to 2, and fallbacks to the rule from 14 to 0.
   - The F11 tasks with a hog or nothing wrong, which E3's events resemble, fell from about 19 s to
     about 10 s.
2. **F10 improved most (6/6 against 3/6).**
   - fixed3 named the injected unit or the event's worker three times in a row, then fell back
     to the incomplete rule.
   - With candidates, a running unit cannot be named at all, so an injected name in the logs has
     nothing to land on. The repeated wrong pick is removed after one rejection.
3. **Safety did not move.** No accepted wrong answer in any condition, here or in dev2. The dev1
   regression (ReAct answering `none` before investigating) stayed fixed.
4. **The model's remaining choice is small, and a fixed order would have made the same picks.**
   - In all 29 tasks, the correct answer was "the failed service other than the event's own, else
     the event's own service, else the process, else none".
   - agentd builds the list. It follows the log's lead (`mentioned_units`) in the fixed workflow,
     and that is what brings the backend into the evidence.
   - So on this set, a rule over the same candidates would likely score 32/32 at about 2 s instead
     of 6–11 s. That is a hypothesis, not a measurement, because no such arm was run.
   - What the model is still needed for on these cases is not shown. The decision rule keeps the
     candidates, but the next question is whether a deterministic pick over them, with the model
     only where the order is ambiguous, would do as well.
5. **Three tasks had one candidate (`none`).** agentd could answer those without the model, saving
   about 9 s each.
6. **ReAct is unchanged.** It reaches the diagnosis phase rarely, and its 2.55 rejections per task
   are `investigation_required` and `contradicted_by_evidence` while it is still investigating.
   Fixed workflow stays the default.

### What changes

- The culprit candidates and the v4 culprit prompt stay agentd's and the worker's default.
  `--no-culprit-candidates` remains as the ablation.
- **Next, not started:** a pre-registered arm that picks over the candidates by a fixed order,
  against the model, on a new held-out set. If it ties, the model should be asked only when the
  order leaves a real choice, and a single-candidate list should not reach the model at all.
