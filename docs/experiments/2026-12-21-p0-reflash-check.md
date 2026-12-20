# P0 check after the reflash: product 32/32 and the E3 smoke test

Date: 2026-12-21 (UTC+8). **Status: done.** This is a regression check (the P0 completion criterion
in `TODO/next-phase-2027-06.md`), not an experiment: there are no predictions and nothing was
pre-registered. The held-out set v5 was used up in E2 v5 and is now a regression suite.

## Setup

- **Image:** the dev image built from f0362f7 (6600 tasks, 0 warnings) and flashed 2026-12-21.
  It includes the host1x-fence fix (7c19bac), the agentd RSS fix (aba68b2), the context-overflow fix
  (50116f1), the P0 changes (546f739, 190c3ee, d469a6b) and root's first login (8f343dd). agentd as
  packaged: sha256 `f9ee2d1a12ea5477…`.
- **Model:** Qwen2.5-1.5B-Instruct Q4_K_M, restored from the pre-flash backup (sha256 `6a1a2eb6…`).
- **State:** starts empty. The task history, reports and baselines from before the flash were not
  restored. simapp's TLS key and certificate from before the flash were restored.
- **Product:** `e2_m3_eval.py`, condition `fixed` (the product's workflow), on the 32 F08–F11 cases
  of held-out v5 (sha256 `12efd419…`). agentd's daemon was stopped and `edgeagent-llm` was running,
  as in E1. The demo binaries are the recipe's `demo-worker` and its copies named `demo-backend`
  and `demo-hog`.
- **E3 smoke:** `e3_lifecycle.py`, arms R and D0, on a 60 s trace with 2 events (`trace.json`). It is
  the same shape as the harness check before E3 (`2026-12-01-e3-lifecycle-baselines.md`).

## Results

| Check | Result |
|---|---|
| Product, first run | **29/32.** The 3 `nothing_wrong` cases (h5-f11-10 to 12) named `nvargus-daemon` (see below) |
| Product, second run | **32/32.** 26 settled by the model, 6 by the rule, 0 policy rejections, median 6.1 s per task (E1: 32/32, 6 without the model) |
| E3 smoke, R | 2/2 reports from the model. The model server stays resident: mean 1,399 MiB. Reports 16.6 s and 9.3 s after their events |
| E3 smoke, D0 | 2/2 reports from the model. Two cold starts (2.6 s, 2.1 s), each followed by an unload: mean 260 MiB, peak 1,406 MiB. Reports 13.0 s and 12.7 s after their events |

### Why the first product run missed 3 cases

In the `nothing_wrong` cases nothing is broken, and the right answer is "no single cause". The
culprit candidates offered to the model include the largest memory holder outside the agent, if it
holds at least 200 MiB (`kMemHolderMib`). In the first run that was `nvargus-daemon`, the camera
daemon, at 212 MiB. The model chose it in all 3 cases. In E1 the same daemon held 152 MiB, so it was
not a candidate, and the model abstained.

The daemon was larger because of a setup mistake before the run. When simapp's TLS files were
restored, their group was wrong, and simapp failed twice after opening the camera. The daemon kept
about 27 MiB per failed session: 212 MiB during the run, 224 MiB afterwards. After restarting
`nvargus-daemon` and starting simapp once, it held 157 MiB. The second run followed.

No code was changed between the runs: the second run only shows that the product passes when the
environment is the same as in E1. The weakness is still there:

- **A fixed RSS threshold depends on the environment.** A camera application that crashes and
  restarts will inflate `nvargus-daemon` in the same way, and the product application in real use
  (VisionRT, about 2.6 GB) is always above 200 MiB. Being the largest memory holder is not by
  itself a sign that something is wrong.
- **Same kind of problem as the observer effect in the app monitor** (plan §12.1 G): the baseline
  sees a change that the agent's own model load caused.
- **Still growing slowly:** after the second run, `nvargus-daemon` held 162–166 MiB with one simapp
  session (157 MiB at its start). Whether it levels off is not yet measured.

How to handle this is the owner's decision. It is recorded with the open items in the plan.

## Raw data

`raw/2026-12-21-p0-reflash-check/`: for both product runs, `results.jsonl`, `run.log` and
`traces.tgz` (events and agentd traces); for the E3 smoke, `run.log`, one JSON per arm (reports,
model trace and 1 Hz samples) and the trace.
