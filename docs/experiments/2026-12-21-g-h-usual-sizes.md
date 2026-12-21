# G and H: what is normal for an app's memory and for a process's size

Date: 2026-12-21/22 (UTC+8; board times below are UTC). **Status: done.** A regression check of two fixes chosen by the
owner, not a pre-registered experiment: there are no predictions. Held-out v5 is a regression suite
(used up in E2 v5).

## The two problems (plan §12.1 G and H)

- **G, observer effect.** simapp's resident size (`rss_kib` in its heartbeat) fell below the range
  learned on 12/03 (49–61 MiB). In a run of two days it was 40–43 MiB, with two drops of 11 and
  5.5 MiB, each at the moment agentd loaded its model on the 4 GB board. The app monitor then raised
  `app_anomaly` for a change the agent itself caused, and loaded the model again to investigate it.
- **H, the largest is not the culprit.** In the first product run after the reflash, the culprit
  candidates offered `nvargus-daemon` at 212 MiB (the fixed rule: the largest process outside the
  agent, from 200 MiB), and the model blamed it in all three "nothing wrong" cases (29/32,
  `2026-12-21-p0-reflash-check.md`). The daemon had grown from 152 MiB because simapp had failed
  twice after opening the camera. On a product board the main workload (VisionRT, about 2.6 GB) is
  always the largest.

## What the owner chose (2026-12-21)

- **G: option A.** apps.d gets `high_only`: for the keys listed, a value (or, for a rising key, a
  rate) below the learned range is not a deviation; above it still is. simapp: `high_only = rss_kib`.
  Other keys are unchanged, so a low `fps` is still reported.
- **H: option b**, after option a was dropped. Option a (a memory suspect only with evidence of
  memory pressure) would have turned the three F11 `mem_hog` cases wrong: `demo-hog` held
  387–659 MiB, but MemAvailable was still 557–831 MiB (15–23 % of 3,603 MiB) and PSI memory was 0.
  Those cases have the same event as the "nothing wrong" ones; their expected answer assumes that
  the large process is the culprit, the assumption H removes. v5 is frozen, so its answers cannot be
  changed after the fact. The owner chose option b instead: compare each process with its own usual
  size.

## What changed

- **Usual sizes.** `edgeagent-ctl baseline learn-memory` samples every process each second for 60 s
  while the system is known to be normal and keeps the highest RSS of one process of each name
  (`/var/lib/edgeagent/baselines/usual-rss.json`). `get_process_stats` adds `usual_rss_kb` to each
  listed process (`null`: not running when the sizes were learned).
- **Memory above the usual size.** The six places that used the largest RSS now use the RSS above
  the usual size, with the same thresholds: the culprit candidates (200 MiB), grounding's support
  for a memory culprit, the memory rule and the fallback for events without a rule (256 MiB), the
  report sentence, and the re-check before a recovery action (256 MiB). A process with no usual size
  counts from zero, so a new large process is still a suspect. A process at or below its usual size
  is never a memory suspect, even the largest one.
- **Without usual sizes nothing changes.** Without the file, and in every trace recorded before it,
  the usual size is zero and the result is what it was.
- Design notes: `docs/design/anomaly-investigation.md` (apps.d, "Usual resident sizes").

## Checks

### Host

- Found during the checks: grounding still accepted a memory culprit that was the largest process
  when every process was at or below its usual size (nothing above it), and the report sentence
  then called it "the most above its usual size". Both now need some memory above the usual size
  (unit test with a 2.6 GB main workload at its usual size). The host checks below and every board
  result except the first product run are from the build with this fix.
- Unit tests for both fixes, with the numbers of the real cases: the camera daemon at 212 MiB with a
  usual 166 MiB is not offered; a new 659 MiB process is; a 2.6 GB main workload at its usual size is
  not, while a process 300 MiB above its usual size is. All 61 host tests pass.
- **G on the data that showed it.** The journal of the two-day run from before the reflash, checked
  with the 12/03 baseline by `edgeagent-logbase check`: by default `value_out_of_range` for
  `rss_kib` on 13,026 heartbeat lines (lowest 35.5 MiB against 49.4–60.7 MiB); with
  `--high-only rss_kib` that deviation is gone. The other deviation in both checks,
  `spine_stopped` at the shutdown step, is because the export ended while the run was still going.
- **C2 is unaffected.** The 24 C2 records replayed rule-only (`edgeagent-c1-replay`, worker
  `/bin/false`) with the tool from before the change (e44fe47) and after it: the 24 outputs are
  identical apart from timings. C2's investigation path does not use these rules, and its recorded
  evidence has no usual sizes.

### Board

Builds: agentd `10bf87aa` (the board's image has `f9ee2d1a`), edgeagent-ctl `a7b6342e`, plus the
planner (`usual_rss_kb` to the model) and simapp's apps.d file with `high_only = rss_kib`. The
image's files are kept on the board for the comparison.

| Check | Result |
|---|---|
| Usual sizes, `learn-memory --seconds 60` (15:50 UTC) | 201 names in 60 samples; `nvargus-daemon` 169.4 MiB (up 23 h), simapp 53.3 MiB, `systemd-journald` 32.6 MiB |
| simapp baseline, `baseline learn --since "2026-12-20 16:00" --skip-unclean` | 4 clean runs (the 4 failed runs from the wrong TLS group skipped); `rss_kib` 43.7–59.3 MiB, `fps` 25.2–30.1; app monitor `watching` |
| G live: model loaded while the app monitor watches simapp | 0 `app_anomaly` in 2.5 min; simapp 53.5–59.3 MiB before, 53.2–59.4 MiB after |
| H on the board: the 3 "nothing wrong" cases, `nvargus-daemon` at 207.7 MiB | image agentd **0/3** (named `nvargus-daemon` each time); new agentd **3/3** (`none`) |
| Product, held-out v5 F08–F11, fixed condition, new agentd | **32/32** (26 from the model), `nvargus-daemon` at 207.5–208.1 MiB |
| Back to normal: agentd running, model stopped | app monitor `watching`, no `app_anomaly` |

- **G live.** The model loaded with 2,764 MiB free before it, and simapp's size did not drop this
  time (53.5–59.3 MiB in the 2 min before, 53.2–59.4 MiB after). So this check shows only that loading
  the model raised nothing. The evidence that `high_only` removes the false deviation is the
  replay of the run that showed it (Host, above).
- **H on the board.** After the reboot `nvargus-daemon` held 153.6 MiB; after a few camera sessions
  (simapp restarts) it was at 196–208 MiB and stayed there over three more restarts. For the
  comparison it was at 207.7 MiB: above the old fixed threshold (200 MiB), 38 MiB above its usual
  size. Same board, same model, same three cases, run one after the other:
  - image agentd: the model named the camera daemon each time ("holds 207.7 MiB of resident
    memory, the most outside the agent"), and grounding passed it. This is the failure of the first
    product run after the reflash, reproduced on purpose.
  - new agentd: `none` each time. The daemon was no longer offered as a candidate.
- **Product.** 32/32 with the daemon above 200 MiB. In the three `mem_hog` cases the report now
  reads, for example, "process 'demo-hog' holds 658.7 MiB of resident memory, not running when the
  usual sizes were learned, the most above its usual size outside the agent". A first run with an
  earlier build (`06835263`, before the fix found during the checks) was also 32/32, but the
  daemon was at 196.2 MiB then, below the old threshold, so it did not test H.

### Limits

- The usual sizes are a 60 s snapshot. A process whose normal size varies by more than the
  threshold (200 MiB) between learning and the fault would still be offered. Relearn after a
  software change.
- Processes are matched by name; two processes with one name share a usual size.
- The H comparison is three cases on one board, built to show the failure, not a measured rate.

## Raw data

`raw/2026-12-21-g-h-usual-sizes/`:

- `usual-rss.json` (the learned sizes) and `simapp-baseline.json` (the relearned simapp baseline);
- `g-live.sh` and `g-live.log` (G live);
- `h-compare.sh`, `h-compare.log`, and `h-old/`, `h-new/` with `results.jsonl` and `traces.tgz`
  (H on the board);
- `product-final/` (`results.jsonl`, `run.log`, `traces.tgz`) and `product-06835263/`
  (`results.jsonl`, `run.log`; the run with the earlier build).

The two-day journal used for the G replay is not included (121,003 lines); the command and the
counts are above.
