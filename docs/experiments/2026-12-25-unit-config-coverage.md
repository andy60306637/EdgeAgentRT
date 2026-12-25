# Evidence coverage with `get_unit_config` (P1)

Date: 2026-12-25. Design: `docs/design/unit-config.md`. **Status: done.** The checklist was
frozen before the code was written (38d3317).

**This is a development number, not a conclusion.** The 12 faults are C2's. Whoever wrote the checklist
and the design had read their labels.

## Method, fixed before the code

- **Checklist:** the key facts of each fault, taken from its label. *Required* facts identify the cause;
  *supporting* facts only exclude a wrong answer. There are 28 required facts over 12 faults. The file
  stays outside the repository with the labels.
  SHA-256 `a13e252bdebf4fb56c1ec0454debc5471935b80a0ffa10779ff309b424bbfd92`.
- **What is searched:** the observations the fixed workflow makes (origin `rule`), which is what the
  product gathers. Evidence the model asked for in C2's open mode does not count, and neither does what
  the assessment says.
- **Levels:** *covered* = all required facts found, *partly* = some, *missing* = none.
- **Scorer:** `tools/eval/evidence_coverage.py`. The checklist does not change after this commit. If a
  pattern turns out to be wrong, the result is reported as scored, and the correction next to it.
- **New run:** each fault injected once on the board, with `c2_eval.py`, the fixed workflow and the rule.

## Starting point: the C2 reports

24 tasks (12 faults, 2 runs each):

| Covered | Partly | Missing | Required facts found |
|---|---|---|---|
| 0/24 | 20/24 | 4/24 (H02, H10) | 22/56 |

- The symptom is nearly always in the evidence. The cause is in none.
- This is stricter than C2's own table (3 faults "yes"), which looked for one decisive string per
  fault. In H01, for example, the parse error at line 1 is there, but not the byte order mark that causes
  it.
- It replaces the "2/12" in the TODO, which was never measured.

One pattern was corrected before the freeze: H11's first fact asked for at least 9 missing init
steps, and one run has 5. The missing lines are in the evidence of both runs.

## Result: the same faults with `get_unit_config`

2026-12-25, agentd `ca2b234c…` (cf2fa86), the fixed workflow, one injection per fault. All 12 injections
and undos succeeded. As scored with the frozen checklist:

| | Covered | Partly | Missing | Required facts found |
|---|---|---|---|---|
| Before (C2, 24 tasks) | 0/24 | 20/24 | 4/24 | 22/56 (39 %) |
| **After (12 tasks)** | **7/12** | 4/12 | 1/12 (H10) | **22/28 (79 %)** |

Covered: H01, H04, H05, H06, H07, H08, H11. In 11 of the 12 faults the evidence now names the thing that
was changed: the setting, the drop-in, the added unit, the dangling link, the new file. H10 is the
exception, as expected: the peer's behaviour is not configuration.

What was not found:

| Fact | Why |
|---|---|
| H02 a, the service listens on 10.99.0.2 only | `listen_address` missing from the file is found (b). The address the service then used is not in the evidence |
| H03 a, H09 a, the effect in the application's log | C2 had both in 2/2 runs. Not found here because of the test setup (below) |
| H10 a, b | outside this tool |
| H12 b, systemd stopped retrying | the investigation started seconds after the first failure, before the start limit was reached |

### A flaw in the setup: the log baseline had no peer in it

simapp's log baseline was learned again on 2026-12-21 from 4 runs **without a peer**. An ordinary peer
connection is therefore a "novel" line, which was not so in C2. In H02, H03 and H09, which run with a
peer, the investigated run had started about 112 s before the injection mark, and peer connection lines
were among its deviations. For these three:

- "detected" does not show that the fault was detected;
- the configuration facts are valid, because the comparison looks at the files as they are now;
- the evidence from the log is about the wrong run. It explains H03 a. H09 a is likely the same, but in
  C2 too the run had started before the injection, so that is not certain.

The three were not injected again in this run: the owner approved one injection per fault. The score stays
as it is. They were injected once more later the same day, with a new baseline (last section).

### A blind spot in detection, found in H06

The drop-in in H06 changes `ExecStart`. The application monitor compares the unit's executable with the
one the baseline was learned from, once every 60 s. When it differs, the monitor reports
`baseline_stale` in agentd's trace and stops watching. No event is raised, and the report here came from
the harness's operator request. In C2 the monitor happened to see the deviation before its next check.
The check has been there since C1 (d994572). It is meant for software updates, but it also silences the
monitor when someone changes what the unit runs. Fixed later the same day (3e513e3, last section).

### Does the model use it?

Not rated, only read by the author of the tool, who knows the faults. The cause names the decisive change
in 0 of 12 reports (H01 and H12 quote the parse error, which is the symptom); only H08 cites the configuration
evidence, and it answers "unknown". Two reports name it in `next_checks` (the byte order
mark in H01, `log4cplus.properties` in H11). The facts reach the engineer through the report's `config`
section, not through the model's sentence. That fits the plan for P2 (the model orders and summarises).

### Cost

49 calls in the 12 task windows: median 116 ms, highest 170 ms (target 300 ms). The largest assessment
request was 6,477 bytes. agentd's highest RSS was 19.4 MiB, with no restart and no OOM kill.

### What this does not show

The checklist, the tool and the design were written by someone who knew these 12 faults, and each was
injected once. The number shows that the plumbing works on the faults it was built for. Whether it helps
on unknown faults is C3's question.

Raw data: `raw/2026-12-25-unit-config/` (`coverage-before.txt`, `coverage-after.txt`, `faults/`).

## Addendum: H02, H03 and H09 again, with a baseline that knows the peer

Approved by the owner on 2026-12-25, once each. **This does not change the result above**, and the two are not
merged: the three were chosen because of their first result.

**Baseline.** Learned from 6 runs of 4–5 min, planned before they ran: one right after boot without a peer; peer
every 2 s present from the start; peer every 2 s that joins and leaves; peer every 10 s present from the start;
peer every 10 s that leaves and returns; one restart without a peer. agentd was stopped meanwhile. 25 init
steps, 56 line templates. Two control runs afterwards, 3 min each with a peer every 2 s and every 10 s:
**0 events** (with the old baseline an ordinary peer connection raised one).

Same agentd as above (`ca2b234c…`), so only the baseline differs:

| | First run | Again | What raised it |
|---|---|---|---|
| H03 | partly (1/2 facts) | **covered** (2/2) | the fault: connections closed for being idle |
| H09 | partly (1/2) | **covered** (2/2) | the fault: a failed TLS handshake |
| H02 | partly (1/2), "detected" | partly (1/2), **not detected** | nothing in 180 s; the report came from the operator request |

- **H02's first detection was false,** as suspected: the peer raised it, not the fault. The fault makes the
  service listen on the wrong address. The application logs a normal start, and the only trace is the
  address in one line, which the baseline treats as a variable. A peer that never arrives is no deviation
  either.
- The configuration evidence names the changed setting in all three reports, H02 included. So for a silent fault
  like H02 the evidence is good enough once someone asks; what is missing is a reason to look.
- The model's cause still does not name the changed thing in any of the three (read by the author, not rated).

**The blind spot of H06** is closed in 3e513e3 (`docs/design/anomaly-investigation.md`): a unit that runs
another program than its baseline's raises one event. Checked on the board with agentd `4f22c61b…` and a harmless
drop-in of our own, not with H06: one event 30 s after the restart, whose report names the drop-in; none
after agentd restarted; none after the drop-in was removed, and the monitor was watching again. The rule and the
model both answer "unknown" there, which is right: nothing was broken. Product regression with this build: 32/32.

Raw data: `raw/2026-12-25-unit-config-peer-baseline/`.

## Addendum: a silent fault like H02 is now noticed

Owner's choice on 2026-12-26: compare the configuration with the snapshot at each start of the unit and raise an event
on a difference (76935e5, `docs/design/anomaly-investigation.md`). **H02 itself was not injected again**, so the numbers
above stay as they are. Checked on the board with a harmless drop-in of our own (`cw-test.conf`, one environment
variable), which leaves the application and its log normal:

| | agentd `36d24223…` | final build `a6485567…` |
|---|---|---|
| The snapshot's configuration | 0 events | 0 events |
| Started with the changed unit | 1 event after 28 s; the summary names `cw-test.conf` | 1 event after 53 s |
| agentd restarted | no new event | not repeated |
| Board rebooted, difference still there | no new event | not repeated |
| Set back | 0 events, armed again | 0 events, armed again |
| Product regression (F08–F11 of held-out v5) | not run | 32/32 |

The model answers "unknown", which is right: nothing was broken.

**A false alarm found on the way.** Stopping the application normally after about 3 h raised an event. systemd wrote
"Consumed 23min 33.938s CPU time", and the baseline, learned from runs of a few minutes, only knows the
form "21.5s". Any application that uses more than a minute of CPU would have hit it. With the final build a normal
stop after 2 min 47 s of CPU time raised nothing.

Raw data: `raw/2026-12-26-config-watch/`.

### H02 itself, once more (2026-12-26)

Approved by the owner, once, with the same harness and the build above (`a6485567…`). Reported apart: the 7/12 does not change.

| | 2026-12-25, second injection | 2026-12-26 |
|---|---|---|
| Noticed by agentd | no, nothing in 180 s | **yes, one event 29 s after the injection**, and no other |
| What raised it | the operator's request | the configuration comparison |
| Required facts in the evidence | 1/2, "partly" | 1/2, "partly" |
| The model's cause | "unknown" | "unknown" |

- The blind spot is closed: the fault now gets a report without anyone asking.
- The report is not better than before. The evidence shows the changed setting, but the second fact (what the
  change does to the service) is still missing, and neither the rule nor the model says it.
- The summary said only "app.conf: 1 setting differs from the snapshot". Since this run it names the setting.
- After the undo script the application's configuration and unit files have the same checksums as before.

Raw data: `raw/2026-12-26-h02-config-watch/`.
