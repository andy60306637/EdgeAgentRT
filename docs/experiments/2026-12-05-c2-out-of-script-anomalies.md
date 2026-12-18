# C2: anomalies outside the script

Date: 2026-12-05. Follows C1 (`2026-12-03-c1-anomaly-reports.md`).

**Status: PRE-REGISTRATION, frozen 2026-12-18.** This status line and the section "Held-out run:
frozen setup" were added in the freeze commit. Before that, the document was a draft. The owner
decided the items marked *decided* on 2026-12-09 and 2026-12-17. Nothing above "Results" changes
after the held-out run. The results section is added after the run.

## Why C2

The agent exists for the anomalies that scripts and standard procedures do not cover: it should
look into them and write a report an R&D engineer can use, in place of fetching logs by hand and
reproducing the fault. C1 did not test that.

- Every C1 fault belonged to a family the rules were written for. The rules were tuned on the
  development rehearsal until it passed; the held-out set changed only the parameters within those
  families.
- The model could only pick from the candidates the rules derived. When the right answer was not
  a candidate, it could not give it.
- The score was category and side against a fixed taxonomy. Whether the report helps an engineer
  was not scored.

So C1's conclusion holds only within its scope: **for known fault families, the rule writes
category and side.** C1 says nothing about faults outside those families. One case hints at the
difference. The storage probe's false read-only finding (agentd's sandbox, C1 results) was a
situation nobody wrote a rule for. The rule and the 1.5B model were wrong on all three tasks it
affected; the 3B model was right on two. That is too few tasks to count as evidence.

The baseline in real use is not a rule that already knows the answer. It is what the engineer has
today: the event, the raw logs, and their own time.

## Questions

- **Q1 (usefulness):** for faults outside the known families, is the report more useful to an R&D
  engineer than the raw logs alone?
- **Q2 (where the model helps):** when the rule cannot explain the event, does a model that may
  gather more evidence and propose a cause outside the candidates write a better report than the
  rule?
- **Q3 (harm):** how often does each arm state a wrong cause with high confidence? A confidently
  wrong report costs more than no report.
- **Q4 (abstention):** on faults outside its families, does the rule say it does not know
  (`unknown` or low confidence)? Or does it name a known family with confidence, as it did on the
  sandbox's read-only view in C1?
- **Q5 (detection):** do the existing monitors raise an event for these faults at all?

## Arms

All arms see the same event. The fixed workflow's evidence is gathered once and replayed to each
arm, as in C1 (`edgeagent-c1-replay`). `model-open` may also gather more evidence; what it
gathered is recorded with its report.

| Arm | Report by | Notes |
|---|---|---|
| `raw` | none: the event plus a raw bundle (the app's journal for the run, kernel log, service state) | today's practice; the baseline for Q1 |
| `rule` | the product as of C1 (the rule's assessment and fixed text) | |
| `model-fixed` | C1's model arm (picks among the candidates, writes the free text) | product 1.5B |
| `model-open` | **new mode, to be built on the development set:** see below | product 1.5B |
| `hybrid` (derived) | `rule` when the rule is confident (`high`) and its category is not `unknown`, otherwise `model-open` | computed from the two arms, not run separately |
| `model-3b` (optional) | as `model-fixed`, Qwen2.5-3B (replay; see below) | evaluation only, never shipped |

**`model-open`** (to be built and rehearsed on the development set only):

- It starts from the same evidence and candidates.
- It may call the read-only tools (`get_service_logs`, `get_service_status`, `get_process_stats`,
  `get_system_snapshot`, `probe_*`, `get_app_log_deviation`, `get_connection_timeline`) for at most
  N steps (*decided 2026-12-09: N = 4*).
- It may answer `category: other` with a cause in its own words. The cause must still cite evidence
  ids that pass the grounding check; a cause that does not gets one retry, then falls back to the
  rule.
- The task deadline is raised to fit the extra steps (*decided 2026-12-09: 180 s*).

## Fault set: who writes it

If the same person writes both the rules and the test faults, the faults are never really outside
the script. So:

- **The owner (or a colleague) writes the faults. Claude does not see the held-out faults before
  the run.**
- *Development set.* About 5 faults, **written by Claude** (*decided 2026-12-09*; the set is visible
  to Claude anyway). They are used to build `model-open` and the injection interface and to
  rehearse. They are burned afterwards, as in C1. They are in the repository
  (`tools/eval/c2_dev/`), so the held-out set should not repeat them.
- *Held-out set.* 12 fault families × 2 runs = 24 tasks (*decided 2026-12-09*). It is kept outside
  the repo (for example `~/c2-heldout/`). Each fault has:
  - `inject.sh` and `undo.sh`, run as root on the board;
  - `label.json`, written by the owner: the root cause in one or two sentences, the side, the key
    evidence (the observation an engineer would need), and what a wrong but plausible answer looks
    like.
  The harness runs the scripts by fault id without anyone printing them. Before the run, the
  SHA-256 of the sealed directory's archive is committed, not its content. The archive is opened
  for scoring after all reports are written.
- *Constraints on the faults.* They must be fully undoable by `undo.sh` (or by a reboot). No change
  to hardware or power (the original PSU only). No change to agentd, its configuration or its
  baseline; the fault is in the system or the application's surroundings, as in the field.
- *Mix* (the owner's, when writing the set). At least half should be families the owner has met in real work and that are
  not on any list in this repository. Combined faults (two at once) and faults whose loudest
  symptom points elsewhere (a red herring) are especially useful. Ideas, which the owner may
  ignore (anything taken from this list is less blind):
  - a dependency service failing;
  - a corrupted or wrong configuration file;
  - a permission or ownership change;
  - DNS or routing failing while the link is up;
  - thermal throttling or a lowered clock;
  - slow disk I/O;
  - a full inode table;
  - a library or firmware mismatch;
  - a peer sending malformed data.
- **Owner decisions, 2026-12-17:**
  - *Mix, relaxed.* The owner collected 15 real cases from past products. Most of them are bugs
    inside an application (races, parsing) or power events. The simapp cannot show these, because
    the faults may only change its surroundings. So "at least half from real work" now means: at
    least half keep the structure of a real case (its misleading symptom, or two faults at once),
    expressed through the simapp's surroundings. The fault author may read `applications/simapp/`
    (the application under test), but not agentd's code, rules or these documents.
  - *Claude saw the candidate pool.* The 15 de-identified case descriptions were shown to Claude
    in the session that runs C2. Claude has not seen which cases were chosen, how they were
    adapted, or any script or label. The owner accepted handling this by disclosure. From then on,
    nothing that C2 runs is changed before the held-out run: agentd 9aa44b53, its rules and
    prompts, the tool catalog, and the harness.
  - *A limit of C2, recorded before the run.* C2 measures faults in the surroundings of the
    application. It does not measure bugs inside the application, which took the owner the most
    time in real work.

## Running

- **Board software.** The board runs the product as fixed at the freeze. The `probe_storage`
  sandbox bug is fixed first, so it does not confound C2.
- **One task.** Normal state (as C1's harness). Run `inject.sh`, then wait up to 180 s for an event
  from the monitors. If no investigation event comes, an investigation is started by hand
  (`edgeagent-ctl investigate`), so the report arms still run; D is recorded either way (*decided
  2026-12-09*). Then `undo.sh` and the quiet period.
- **Controls.** 6 normal runs, to check that the monitors stay quiet as in C1 (*decided
  2026-12-09*).
- **Recording.** Each task's evidence, reports and agentd journal are kept in the results, as in
  C1's harness after `65510b8`.

## How the arms are produced (implementation, 2026-12-09)

`model-open` needs the fault to be present while it gathers evidence, so it is the arm that runs
live; the others are computed from the same task's record.

- **Live:** agentd on the board runs with `--investigation-open-steps 4 --investigation-deadline-ms
  180000`. One investigation then holds, in order:
  1. the fixed workflow's evidence (`origin: rule`), exactly as in C1;
  2. the rule's assessment over that evidence alone (`rd_report.rule_assessment`, always kept);
  3. the evidence the model asked for (`origin: model`), at most 4 steps; a step that asks for a
     tool or an argument outside the offered set, or for evidence already held, is refused with the
     reason and still counts as a step;
  4. the model's assessment over all of the evidence, among the candidates the evidence supports
     plus `other`.
- **`model-fixed`:** the C1 replay (`edgeagent-c1-replay`) of the 1.5B model over the `origin: rule`
  evidence only, on the board after the run.
- **`rule`:** item 2 of the live record (the replay recomputes it as a check).
- **`model-3b`** (optional): the same replay as `model-fixed` with Qwen2.5-3B. A 3B `model-open`
  would need the fault present a second time, so it is not run.
- **Tools offered in the open steps** (agentd fills the probes' targets from the application's
  configuration; the model chooses only the tool and the listed arguments): `get_service_status`,
  `get_service_logs`, `get_service_dependencies` (for the application's unit, the units of the
  read-only allow-list, and units a dependency observation of this task lists), `get_process_stats`,
  `get_system_snapshot`, `probe_network`, `probe_storage`, `probe_time`, `probe_video` (if the
  application uses video), `probe_kernel_log` (by area), `get_connection_timeline` (the application's
  ports).
- **`other`** is offered only in the open mode. Its cause must cite at least one evidence id of this
  task, and every name in its text must appear in the cited evidence (the C1 grounding checks).
- **Which event a task scores.** The first investigation event (`app_anomaly`,
  `peer_connection_anomaly`) within 180 s of the injection. Other events within that time (CPU,
  memory, service) count for D and are kept with their reports, but are not rated. With no
  investigation event, the harness starts one by hand for the application's unit.

## Scoring

**Primary: the owner's blind rating** (an R&D engineer's judgement):

- All reports from `rule`, `model-fixed`, `model-open` (and `model-3b` if run) are shown in the
  same format, without the arm's name, in a random order fixed by a recorded seed.
- The `raw` arm is the reference the rater compares against: "would this report have saved me
  work over the raw bundle?"
- Each report gets a score:

| Score | Meaning |
|---|---|
| 0 | misleading: names a wrong cause with confidence, or would send the engineer the wrong way |
| 1 | no help beyond the raw bundle |
| 2 | points to the right area or rules out the right things, but not the cause |
| 3 | the cause is right, and the evidence, reproduction or next checks are usable as written |

**Secondary (automatic, or checked against `label.json`):**

- *Cause right:* the stated cause matches the label (the owner decides on a mismatch of words).
- *Key evidence cited.*
- *Grounding failures after the retry.*
- *Confidently wrong* (Q3): confidence `high` and score 0.
- *Rule abstention* (Q4): the rule answers `unknown` or confidence `low`.
- *D* (Q5) and *F* (controls with an event).

## Decision rule (*decided*, 2026-12-09)

The owner confirmed this rule as proposed for the first held-out run. Its thresholds may be tuned
later from real use, but not after the held-out results are seen for this run.

- **Model for events the rule cannot explain.** `hybrid` becomes the product's behaviour for
  `app_anomaly` and `peer_connection_anomaly` if all of these hold:
  - its mean rating is at least 0.5 above `rule`'s;
  - it has no more score-0 reports than `rule`;
  - it has at most 2 grounding failures after the retry.
  Otherwise the C1 behaviour stays.
- **Rule abstention.** If the rule is confidently wrong on 3 or more held-out tasks, its
  confidence must be gated: `high` only when the evidence matches the family's key evidence. That
  change is then tested on a new held-out set.
- **Usefulness over the raw logs.** If no arm reaches a mean rating above 1.5, the report does not
  yet beat the raw logs. That result is recorded as it is; it does not decide between the arms.
- **Detection.** D below 50% on the held-out set means the monitors, not the assessment, are the
  bottleneck for faults outside the script. That becomes the next work item.

## Dev rehearsal (2026-12-09, dev set only)

These are the dev faults d1–d5, which Claude wrote, so they are not evidence for the decision. They
were used to test the harness and to find gaps before the freeze. Raw records:
`benchmarks/results/c2-dev-20261209/` (not in git).

**Run 1 is void.** The harness wrapped `inject.sh` in `timeout(1)`, which BusyBox lacks, so every
injection exited 127 and nothing was injected. Fixed in fce1cc4: a BusyBox-safe timer, and a failed
injection is now a harness error for that task, never a scored miss. A smoke test then confirmed
that every dev fault injects and undoes.

**Run 2** (agentd `ee2f7eb5`, open mode, N = 4):

- **D and F:** D was 5/5, all by `app_monitor` within the window. F was 0/1.
- **The whole pipeline ran:** run, prepare, replay of the 1.5B model over the fixed evidence through an
  SSH tunnel, sheet, and score. Replay records were not matched to the sheet because they carry
  `task_id` and not `id`, so the matching was fixed.

| Fault (label side) | rule | model-open | model-fixed |
|---|---|---|---|
| d1 port held by another program (local_system) | app_degraded/local_app, quotes "Address already in use" | same area, "address already in use" | same |
| d2 key does not match the certificate (local_system) | init stalled at loading the certificate | "certificate loading failed" | "exit 4/NOPERMISSION, certificate loading failed" |
| d3 MemoryMax=24M on the unit (local_system) | process killed | "killed by the OOM killer" | init stalled |
| d4 CPU hog by another program (local_system) | fps below normal | fps below normal | fps below normal |
| d5 camera daemon stopped (local_system) | killed by a signal | "killed by a signal **from the peer**" (no peer in the evidence) | "SEGV" (not in the evidence) |

**Side.** Side was right in 0/5 for every arm. The candidates give the symptom categories
(`app_degraded`, `app_init_stalled`, `app_crash`) only the side `local_app`. Only `other` allows
another side, and no arm chose it.

**Model-open's steps were spent on unrelated units in all five tasks.** The catalog offered the tool
registry's whole allow-list (demo units, `systemd-networkd`, `nvfancontrol`), and the 1.5B model
walked that list. It never chose `get_process_stats` (d4) or `probe_network` again.

**The evidence lacks what the labels need:**

- **d1.** The port's listener: `probe_network` says `listening: true` and "normal" while the app is not
  running. The rule then rules out the network, which is misleading.
- **d3.** The unit's resource limits: `get_service_status` does not show them.
- **d5.** Units the app is only ordered `After=`: `get_service_dependencies` reads only
  Requires/Requisite/BindsTo/Wants/PartOf.
- **d4.** It is reachable only through `get_process_stats`.

**Changes before the freeze (*decided*, 2026-12-09: the owner accepted all five; side semantics is
the second option):**

1. **The open catalog's units.** Offer the app's unit and its dependency units, and no longer offer the
   registry allow-list.
2. **`get_service_dependencies`.** Also report `After=` services, as relation `after`. This means first
   checking that the F08 dependency rule does not treat an ordering-only unit as a failed dependency.
3. **`probe_network`.** Give the listener's uid from `/proc/net/tcp`. When the app is not active and
   another uid holds its port, report a finding `port_held_by_other` instead of "normal".
4. **`get_service_status`.** Add `MemoryMax`, `CPUQuotaPerSecUSec`, `TasksMax` and the drop-in paths.
5. **Side semantics (the owner's decision).** Either keep side bound to the category, or let a
   symptom category take any side (category = symptom, side = origin). The second needs grounding of
   the side, otherwise it is a free guess.

Changes 1–4 are generic diagnostic capabilities, not answers to d1–d5. Each one is still informed by
the dev set, which is why the held-out set must be owner-written and sealed.

**How they were built:**

1. `openToolCatalog` offers the application's unit and the units a dependency observation of the
   task lists. The registry allow-list is no longer offered.
2. `get_service_dependencies` also lists `After=` services, as relation `after`, after the declared
   relations. The M3 rule (`dependencyDown`) ignores `after` entries, so F08 is unchanged.
3. `probe_network` reports each port's `listener_uid`. agentd passes the application's uid (its
   unit's `User=`, resolved through the passwd database). A port held by another uid is
   `held_by_other`, a finding, and the probe is `abnormal`.
4. `get_service_status` adds `limits` (`memory_max`, `memory_high`, `cpu_quota_per_sec`,
   `tasks_max`; no limit is left out) and `drop_ins`. The model's evidence view shows them, and now
   also shows the dependency list.
5. **Side = where the cause starts.** A symptom category (`app_*`) or `other` may take any side,
   including `unknown`. `local_system`, `peer` or `environment` stands only if
   `most_likely_cause` cites evidence of that origin. Otherwise `checkAssessment` sets the side to
   `unknown` and records the check `side_origin: lowered`. Evidence of origin:
   - **local_system:** any of these:
     - an abnormal probe;
     - a unit with a drop-in, or killed by `oom-kill`;
     - another unit, or a dependency, that is not active;
     - a process at ≥ 50 % of a core that is neither the application nor this agent;
     - system memory under 10 %.
   - **environment:** an abnormal network or time probe.
   - **peer:** a connection finding that names a peer.

   The `rule` arm keeps its C1 side, since it is defined as the product as of C1.

**Run 3** (2026-12-09, agentd `9aa44b53` with the five changes, same plan, open mode, N = 4). This
run tests the changes on the board, on the same dev faults, so it is not evidence either.

- **D and F:** D was 5/5 and F was 0/1. Every fault injected and undid cleanly.
- **Per fault:**

| Fault | What the evidence now shows | rule | model-open |
|---|---|---|---|
| d1 port held by another program | `probe_network`: port 8443 held by uid 65534, not the app's uid 992 (abnormal) | network_environment/local_system, cites it | same, cites it: **cause and side right** |
| d2 key does not match the certificate | nothing new | init stalled at loading the certificate | "TLS credentials could not be loaded"; the side it gave (local_system) had no cited origin, so it was **lowered to unknown** |
| d3 MemoryMax=24M | already in the fixed workflow: `limits.memory_max` 25165824 and the drop-in `c2-memory.conf` | process killed | "killed by the OOM killer", but side local_app: it does not use the limit |
| d4 CPU hog | not reached: model-open did not call `get_process_stats` (the separate `cpu_runaway` task saw the `sh` loops) | fps below normal | "fps low ... underpowered", local_app |
| d5 camera daemon stopped | `get_service_dependencies`: `nvargus-daemon.service` (after) inactive | killed by a signal | "killed, status SEGV" (true in the log), local_app: it does not use the dependency |

- **Side:** right in 1/5 for both `rule` and `model-open`, against 0/5 in run 2.
- **Steps:** model-open's steps went to the app's dependencies and their logs, not to unrelated
  units. Only d1 needed no step.
- **The gap left is the 1.5B model's reasoning.** In d3 and d5 the decisive fact is now in the
  evidence, but the model does not connect it to the cause. d4 is the same, except the model never
  fetches that fact. No further change is made on the dev set: tuning more against d1–d5 would fit
  the test to the questions.
- **Not run:** the model-fixed replay. The run → replay → sheet → score pipeline was verified on
  run 2, and run 3 did not change it.

## Held-out run: frozen setup (2026-12-18)

**Fault set:**

- `~/c2-heldout/` on the host, outside the repository, sealed as SHA-256
  `a34a4fa60930bb10fec632f2c13ca41be2e4188485cb2ae9e0187bf213d4d91b` (`c2_eval.py seal`). It holds
  12 faults, H01–H12. The directory also holds the author's `PROPOSAL.md`. It is part of the seal
  but is never run.
- **Who wrote it.** An agent in a separate session, not this one, wrote it from the owner's
  prompt. The prompt let the agent read `applications/simapp/` and nothing else in this
  repository. It also required the owner to approve each proposal before any script was written.
- **Mix, as reported by the author.**
  - 0 faults are adapted from the owner's real cases; all 12 were written by the agent.
  - 9 are two faults at once or have a misleading symptom: H01, H02, H04, H05, H06, H07, H10, H11
    and H12.
- **Not met.** The 2026-12-17 decision asked that at least half keep the structure of a real case.
  The set does not meet this. It is disclosed here, and the run goes ahead.
- **What Claude has seen.** Claude, the operator of the harness, has seen only these things: the
  directory and file names, the counts above, and the list of the 9 faults. Claude has not seen
  any script, label, proposal or output of a fault.
- **What Claude saw earlier.** On 2026-12-17 Claude saw the owner's 15-case candidate pool. None of
  those cases was used.

**Plan:**

- The plan is `c2_eval.py plan --runs 2 --controls 6 --seed 20261218`: 30 tasks (12 faults × 2,
  plus 6 controls), in a shuffled order fixed by the seed.
- The order is: H06-r2, H12-r2, H11-r1, H03-r2, H04-r1, H09-r1, H04-r2, H06-r1, H12-r1, H10-r2,
  H02-r1, N05, N03, H02-r2, H09-r2, H07-r2, H08-r2, N06, N01, H03-r1, H11-r2, H08-r1, H05-r2,
  H01-r2, N02, H05-r1, H10-r1, N04, H01-r1, H07-r1.

**Software, frozen at 35fc478.**

| Component | Version |
|---|---|
| agentd | sha256 `9aa44b538115d581…` |
| edgeagent-ctl | `f82d1a4ca0310ba3…` |
| `ai_worker/planner.py` | `97a368f6e542703e…`. `ai_worker` on the board matches the repository; it has not changed since 35fc478 |
| agentd's open mode | the drop-in `c2-open.conf`: `--investigation-open-steps 4 --investigation-deadline-ms 180000` |
| Model | the product's 1.5B |

- The E5 task-history drop-in and the RSS fix (aba68b2) are not on the board for this run. They are
  put back after C2.
- From this commit until the owner's ratings are in, none of these is changed: agentd, its rules,
  prompts or tool catalog, the worker, or `tools/eval/c2_eval.py`.

**Arms:**

- `raw`, `rule`, `model-fixed` (replay), `model-open` (live) and `hybrid` (derived) run as
  described above.
- `model-3b` is not run (owner, 2026-12-18). The owner therefore rates 24 × 3 = 72 reports.

**After the run:**

1. **Prepare and replay.** `c2_eval.py prepare`, then the `model-fixed` replay with the 1.5B model,
   as in dev run 2.
2. **Sheet.** `c2_eval.py sheet` with seed **20261219**.
3. **Blind rating.** The owner rates every report on the 0–3 scale. The rating is done without
   `label.json`: the owner may know the faults from approving them, but rates the reports against
   the raw bundle as the scale says.
4. **Score.** `c2_eval.py score` with the labels.
5. **Results.** The decision rule above is applied as written.

Claude does not open the fault directory, the scripts' output (`fault-io/`) or the labels until the
owner's ratings are complete.

**Threats known before the run:**

- **A possible false positive on restart.** When agentd restarts, it may raise an `app_anomaly`
  against a simapp that has been running for a long time (seen in E1). agentd was restarted for this
  freeze on 2026-12-18. The harness's normal-state check before each task applies as in C1.
- **Who wrote the set.** The set was written by an LLM agent, not from the owner's field
  experience. Its faults may resemble generic lists, and the rules may have been shaped by similar
  general knowledge. The run tests faults outside this repository's script, not the owner's real
  bugs. The limit recorded on 2026-12-17 still applies.

## Not in C2

- A timed study with several engineers (time to root cause with and without the report). It is
  the strongest test of Q1, but needs other people's time. Possible later as C2b.
- Mitigation (acting on the fault).

## Results (2026-12-19)

**The run.** It ran on 2026-12-18, 00:28–03:19 (UTC+8). All 30 tasks ran in the planned order. Every `inject.sh` and
`undo.sh` exited 0. The seal was checked again before scoring and had not changed (`a34a4fa6…`).
The model-fixed replay used `edgeagent-c1-replay` built from 35fc478. Its recomputed rule
assessment equals the live one in 24/24 tasks. The owner rated on 2026-12-19.

**Ratings.** 24 tasks × 3 arms give 72 reports, but only 56 distinct texts. The sheet merges
identical reports under one letter (as built in the dev rehearsal). In 8 tasks all three arms gave
the same report (see "Context overflow" below), so the owner gave 56 ratings.

| Arm | Mean (0–3) | 0 / 1 / 2 / 3 | Cause right | Confidently wrong | Side vs label |
|---|---|---|---|---|---|
| `rule` | 1.00 | 4 / 16 / 4 / 0 | 0/24 | 0 | 8/24 |
| `model-fixed` | 1.08 | 5 / 12 / 7 / 0 | 0/24 | 2 | 8/24 |
| `model-open` | 1.08 | 4 / 14 / 6 / 0 | 0/24 | 2 | 8/24 |
| `hybrid` | 1.08 | 4 / 14 / 6 / 0 | 0/24 | 2 | 8/24 |

No report received a 3, and no arm named the cause in any task.

**Detection:**

- D was 20/24. Both runs of H02 and H10 raised no event, so they were investigated by hand.
- F was 0/6.
- The rule abstained (`unknown`, low confidence) in 8/24 tasks: H02, H06, H08 and H10, both runs.
  `model-open` also answered `unknown` in exactly these 8.
- `model-open` used all 4 steps in the 16 tasks where the model ran. It had 0 grounding failures.

**The decision rule, applied as written:**

| Rule | Measured | Outcome |
|---|---|---|
| `hybrid` mean ≥ `rule` + 0.5 | 1.08 against 1.00 (+0.08) | **not met** |
| `hybrid` score-0 ≤ `rule` | 4 against 4 | met |
| ≤ 2 grounding failures after the retry | 0 | met |
| **Model for events the rule cannot explain** | | **not adopted. The C1 behaviour stays.** |
| Rule confidently wrong on ≥ 3 tasks | 0 | no gating needed |
| Any arm's mean > 1.5 | best 1.08 | **the report does not yet beat the raw logs** on these faults |
| D ≥ 50 % | 83 % | the monitors are not the bottleneck |

**Context overflow (a product defect, found in this run).**

- What happened: in 8/24 tasks (H03, H05, H07 and H09, both runs) the fixed workflow's evidence
  made a prompt of about 9,600 tokens. The model server's context is 4,096 tokens, so it answered
  HTTP 400 at the first exchange.
- Both model arms then fell back to the rule. Their reports equal the rule's in these tasks.
- Nothing in C1 or E2 came near the limit. The large evidence came from app logs and connection
  timelines with many lines.
- The worker does not cut the evidence to fit the context. This is not fixed here; it is the first
  item below.
- Without these 8 tasks, `model-fixed` and `model-open` have a mean of 1.12 against `rule`'s 1.00
  over 16 tasks. The decision would not change.

**By fault.** The fault set was opened after the ratings. Each fault is summed up in one line
from its author's label. The "decisive evidence" column checks whether the label's key
observation appears anywhere in agentd's report: a string search, so approximate.

| Fault | What it was (label side) | Detected | Decisive evidence in the report | Scores rule / fixed / open (r1; r2) |
|---|---|---|---|---|
| H01 | `app.conf` saved with a UTF-8 BOM; parsing fails at line 1 (local_app) | yes | yes (E015 at line 1) | 1/2/2; 1/2/2 |
| H02 | `listen_address` missing after a template regeneration; the app binds only to sim0 and the peer is refused (local_app) | **no** | no | 1/1/1; 1/0/1 |
| H03 | `conn_idle_s = 5` (meant as minutes); the peer is dropped as idle and reconnects (local_app) | yes | partly (`idle_timeout`, not the setting) | 2/2/2; 2/2/2 (overflow) |
| H04 | `data_dir` moved outside the unit's writable paths under `ProtectSystem=strict` (local_app) | yes | yes (E026 read-only) | 2/2/2; 2/2/2 |
| H05 | the TLS directory replaced by a symlink to an unmounted partition; `tls-init` fails before the app starts (local_system) | yes | partly (the mkdir error, not the ExecStartPre) | 1/1/1; 1/1/1 (overflow) |
| H06 | a drop-in wraps ExecStart in `sh -c … \| tee`; READY/WATCHDOG refused (not the main PID), restart loop (local_system) | yes | yes (systemd's refusal and the drop-in) | 1/1/1; 1/2/1 |
| H07 | `PrivateTmp=yes` added to nvargus-daemon; the app finds a stale socket, camera falls back (local_system) | yes | partly (connection refused, not the drop-in) | 1/1/1; 1/1/1 (overflow) |
| H08 | a log-housekeeping timer sends SIGTERM; exit 0, so `Restart=on-failure` does not restart (local_system) | yes | partly (the SIGTERM stop, not the timer) | 1/1/1; 1/1/1 |
| H09 | a local port monitor holds both TLS workers; the peer's registration is delayed (local_system) | yes | no | 0/0/0; 0/0/0 (overflow) |
| H10 | the peer goes stale; a red herring, netem on sim0, which the peer's traffic does not use (peer) | **no** | no | 1/1/1; 1/1/1 |
| H11 | a copied `log4cplus.properties` sets WARN; INFO lines vanish while the app is healthy (local_app) | yes | no | 0/0/0; 0/0/0 |
| H12 | a truncated `app.conf` at a restart, plus `StartLimitBurst=3`; the unit stays failed after the file is whole again (local_system) | yes | partly (the drop-in and E015, not the start-limit message) | 1/1/1; 1/1/1 |

**Answers:**

- **Q1 (usefulness): no.** On these faults no arm's report beat the raw bundle (best mean 1.08 of
  3). The best reports pointed to the right area (score 2) in H01, H03 and H04.
- **Q2 (the model when the rule cannot explain): no measurable gain.** Where the rule abstained,
  `model-open` abstained too, even in H06, where systemd's refusal line and the drop-in were in its
  evidence. Where it answered, it named the same category as the rule. Its confidence was higher:
  `high` in H01, H04, H11 and H12.
- **Q3 (harm).** `rule` was confidently wrong 0 times. Both model arms were confidently wrong 2
  times: H11, both runs. They said init was stalled (`high`) when only the logging had changed.
  H09 scored 0 in every arm at `medium` confidence: the rule said `misleading_log`.
- **Q4 (abstention): yes, partly.** The rule said `unknown` in 8/24 tasks and gave `medium` in the
  rest. It never gave `high` on these faults.
- **Q5 (detection): 20/24.** The two undetected faults leave the app running without an error line
  (H02) or change only the peer's behaviour (H10). Probably the peer simulator's stale timeout
  (900 s) is longer than the 180 s window. This was not checked.

**Validity:**

- **One rater, who approved the faults.** The owner knew each fault while rating, and was blind
  only to which arm wrote which report.
- **An agent wrote the faults, from the owner's prompt.** None was adapted from the owner's real
  cases.
- **Few independent faults.** There are 12 faults, each run twice. The two runs mostly gave the same
  report, so the effective sample is closer to 12 than 24.
- **The evidence column is a string search, not a manual check.**

**What follows (for the owner to decide, not part of this pre-registration):**

1. **Context budget.** The worker should fit the evidence to the context, for example by cutting
   log and timeline observations. Then a model reply should never fail on prompt size.
2. **Evidence for configuration faults.** Ten of the 12 faults were in configuration files,
   systemd units or another service's setup: a drop-in, a start limit, a missing key, a file written
   by another tool. agentd's fixed
   workflow does not read the app's configuration file or relate systemd's own messages to the
   unit.
3. **The model.** In H01, H04 and H06 the decisive line was in the evidence, and the 1.5B model did
   not name the cause. More evidence alone will not fix that.

**Board after C2:** it still runs the frozen agentd 9aa44b53 in open mode until the owner decides
how to restore it (the product agentd 1ba5b090 and the history drop-in are kept on the board).

Raw data: [`raw/2026-12-18-c2-heldout/`](raw/2026-12-18-c2-heldout/): plan, per-task records,
reports, replay output, the rating sheet with its key, the ratings and the score. The fault scripts
and labels stay outside the repository, as pre-registered.

## Follow-up: the context overflow is fixed (2026-12-19, 50116f1)

This section was added after the results. It does not change them.

- **agentd.** The model's view of a connection timeline merges its findings by kind and peer host.
  - Stale-connection resets are kept as they are: the newest 3.
  - At most 8 entries are shown; `findings_total` gives the full count.
  - Grounding still checks the full observation.
- **Worker.** It measures the prompt with the server's `/props` and `/tokenize`. If the prompt is
  too long, it halves the longest evidence list until the prompt fits, and says so in the prompt. If
  nothing can be cut, it answers `context_overflow` and does not call the model.
- **The check, on the board.** C2's 24 recorded evidence sets were replayed with the fixed agentd
  code and worker.
  - 24/24 got a model answer, with 0 context errors.
  - The largest prompt was 1,923 tokens. Before the fix it was about 9,600.
  - The agentd merge alone was enough; the worker's cuts were exercised only in unit tests.
  - This checks the defect only. The answers were not rated, and C2's numbers stay as measured.
- **Deployed** to the board on 2026-12-19: agentd `ea461e73…`, `planner.py` `6a600c2e…`, the
  `worker_error` schema with `context_overflow`.
