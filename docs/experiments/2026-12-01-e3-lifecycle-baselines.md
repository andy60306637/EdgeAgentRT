# E3 (H3) baselines: the model server resident vs on demand with a fixed keep-alive

Date: 2026-12-01. Board: Jetson Orin Nano 4GB, `edgeagentrt-image` (flashed 2026-12-01). On top of it,
agentd and `edgeagent-ctl` from commit c69383d were installed by hand. Original PSU, nvpmodel 25W,
no CPU cap.

**Status: pre-registered.** This file, the traces and both scripts were committed before any
full run. The results section is added after the runs and nothing above it changes.

## Why baselines first

H3 asks whether an *adaptive* lifecycle lowers the time-weighted memory of the model while keeping
cold-start latency reasonable (plan §5.2, E3). The adaptive policy is T07 and does not exist yet.

This run measures the fixed policies it has to beat, on frozen traces:
- the model always resident;
- on demand with keep-alives of 0, 60 and 300 s.

T07 will be designed against these numbers and evaluated on the same traces.

## Setup (identical for every arm)

**agentd:**
- runs as the production service with a runtime drop-in: `--monitors none`, no recovery policy,
  the production worker;
- only the replayed events reach it, and nothing is restarted, so every arm does the same work.

**Model:** Qwen2.5-1.5B-Instruct Q4_K_M as `edgeagent-llm.service` (`--cache-ram 0`), sha256
`6a1a2eb6…`.

**Before each run:**
- agentd, the helper and the model server are stopped;
- the helper's history is cleared, so its 30 starts per hour cap starts at zero;
- the page cache is dropped;
- the demo worker and backend run idle (they are the events' resources).

**Events:** every event is `app_degraded`. No rule explains it, so each event needs the model.
Resources alternate between the worker and the backend, so consecutive events never coalesce in
the queue.

**Traces:** `benchmarks/scenarios/e3_traces.json` (sha256 `21b8dc75…`), 1200 s each.

| Trace | Events | Shape |
|---|---|---|
| low | 4 | one every 6 min (60, 420, 780, 1140 s) |
| high | 29 | one every 40 s |
| burst | 10 | two bursts of 5, 15 s apart, at 60 s and 660 s |

**Arms:**

| Arm | Model server |
|---|---|
| R | started by the harness before t0, always loaded; agentd does not manage it |
| D0 | `--model-managed --model-keepalive-s 0`: stopped at the first tick after each task |
| D60 | keep-alive 60 s (the current default) |
| D300 | keep-alive 300 s |

**Order:** 12 runs (3 traces × 4 arms), one after another. The arm order rotates per trace.

**Harness:** `benchmarks/runner/e3_lifecycle.py` (sha256 `8ea354f0…`). It samples at 1 Hz:
- the model unit's cgroup `memory.current` (0 when the unit is not running);
- `MemAvailable`;
- VDD_IN power (INA3221).

**Analysis:** `benchmarks/runner/e3_summary.py`.

## Metrics (per run, over the 1200 s window)

| Metric | Definition |
|---|---|
| `llm_mib_mean` | **Time-weighted model memory**: mean cgroup memory of the model unit (MiB) |
| `loaded_frac` | Fraction of samples with the model unit above 100 MiB |
| `avail_mean`, `avail_min` | MemAvailable (MiB) |
| `cold_starts` | `model_acquire` records with action `started` (R: 0 by construction) |
| `start_ms_mean` | Mean start time of those (helper start until `/health` is 200) |
| `not_acquired` | `model_acquire` outcomes other than started, reused or adopted (admission denied, backoff, …) |
| `lat_p50`, `lat_p95`, `lat_max` | Event written to the FIFO until its report file is written (s), nearest rank |
| `reports`, `model_used` | Reports written, and reports with at least one model exchange |
| `power_mw` | Mean VDD_IN |

## Known before the run (smoke test, not part of the data)

A 60 s trace with 2 events was used to check the harness, on R and D0.
- Each task took about 20–25 s, because the model's answer to these symptom-style events is
  rejected three times before the rule answers (`too_many_rejections`). This is the known weakness
  from M3 A'.
- So a task is three model exchanges. That is the same in every arm, so it does not bias the
  lifecycle comparison. It does make the tasks longer than the 9 s fixed-workflow median of M3.
- Under bursts (15 s apart) events will queue.

## Predictions (written before the runs)

| | Prediction |
|---|---|
| P1 | `llm_mib_mean` ordered R ≥ D300 ≥ D60 ≥ D0 on every trace |
| P2 | low: `loaded_frac` D0 < 0.15, D60 < 0.35, D300 > 0.75 |
| P3 | high: D60 and D300 have ≤ 2 cold starts and `loaded_frac` ≥ 0.9; D0 has ≥ 25 cold starts |
| P4 | `lat_p50` of D0 minus that of R is between 1.5 and 4 s on low and high (one cold start per event) |
| P5 | Saving of D60 against R in `llm_mib_mean`: ≥ 60 % on low, ≤ 10 % on high. No fixed keep-alive is good on both, which is the room an adaptive policy has |
| P6 | No admission denials (`not_acquired` = 0); `avail_min` stays above 1000 MiB in every run |

If P5 fails, for example if D60 is close to the best on every trace, an adaptive policy has
little to gain on these traces. That would be reported as such, and T07 rescoped.

## Not measured here

- **Memory pressure from another workload.** That needs E4's workload.
- **Thermal effects.**
- **Diagnosis quality.** The same weakness affects every arm.
- **Power attribution.** VDD_IN is the whole board.

## Results

(after the runs)
