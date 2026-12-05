# C2: anomalies outside the script

Date: 2026-12-05. Follows C1 (`2026-12-03-c1-anomaly-reports.md`).

**Status: DRAFT for the owner's review. Nothing here is frozen yet.** The items marked **[owner]**
are decisions for the owner. The draft becomes a pre-registration when the owner has decided them,
in one commit, before any fault of the held-out set is run. The results section is added after the
run, and nothing above it changes.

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
| `model-3b` (optional) | as `model-open`, Qwen2.5-3B | evaluation only, never shipped |

**`model-open`** (to be built and rehearsed on the development set only):

- It starts from the same evidence and candidates.
- It may call the read-only tools (`get_service_logs`, `get_service_status`, `get_process_stats`,
  `get_system_snapshot`, `probe_*`, `get_app_log_deviation`, `get_connection_timeline`) for at most
  N steps **[owner: N, proposed 4]**.
- It may answer `category: other` with a cause in its own words. The cause must still cite evidence
  ids that pass the grounding check; a cause that does not gets one retry, then falls back to the
  rule.
- The task deadline is raised to fit the extra steps **[owner: proposed 180 s]**.

## Fault set: who writes it

If the same person writes both the rules and the test faults, the faults are never really outside
the script. So:

- **The owner (or a colleague) writes the faults. Claude does not see the held-out faults before
  the run.**
- *Development set.* About 5 faults, visible to Claude. They are used to build `model-open` and the
  injection interface and to rehearse. They are burned afterwards, as in C1.
- *Held-out set.* **[owner: proposed 12 fault families × 2 runs = 24 tasks.]** It is kept outside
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
- *Mix* **[owner]**. At least half should be families the owner has met in real work and that are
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

## Running

- **Board software.** The board runs the product as fixed at the freeze. The `probe_storage`
  sandbox bug is fixed first, so it does not confound C2.
- **One task.** Normal state (as C1's harness). Run `inject.sh`, then wait up to 180 s for an event
  from the monitors. **[owner: if no event comes, start an investigation by hand (`edgeagent-ctl`),
  so the report arms still run; D is recorded either way.]** Then `undo.sh` and the quiet period.
- **Controls.** Normal runs, to check that the monitors stay quiet as in C1. **[owner: proposed
  6.]**
- **Recording.** Each task's evidence, reports and agentd journal are kept in the results, as in
  C1's harness after `65510b8`.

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

## Decision rule (proposal) **[owner: confirm or change]**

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

## Not in C2

- A timed study with several engineers (time to root cause with and without the report). It is
  the strongest test of Q1, but needs other people's time. Possible later as C2b.
- Mitigation (acting on the fault).
