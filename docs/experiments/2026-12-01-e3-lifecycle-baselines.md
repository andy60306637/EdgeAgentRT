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

Run 2026-12-01, 13:39–17:41 UTC, 12 runs in the pre-registered order:
- low: R, D0, D60, D300
- high: D0, D60, D300, R
- burst: D60, D300, R, D0

The harness and traces on the board had the pre-registered hashes (`8ea354f0…`, `21b8dc75…`). No
run was repeated or dropped. There were no deviations.

**Raw data:** `raw/2026-12-01-e3-lifecycle-baselines/`. It holds one JSON per run, `full.log` and
`summary.json`, which is the output of `e3_summary.py`.

### Per run

| Trace | Arm | `llm_mib_mean` | `loaded_frac` | `avail_mean` | `avail_min` | Cold starts | `start_ms_mean` | `lat_p50` | `lat_p95` | `lat_max` | `power_mw` |
|---|---|---|---|---|---|---|---|---|---|---|---|
| low | R | 1451.3 | 1.000 | 1636 | 1621 | 0 | | 21.4 | 22.8 | 22.8 | 5016 |
| low | D0 | 38.4 | 0.076 | 2727 | 1600 | 4 | 2317 | 24.6 | 25.9 | 25.9 | 5053 |
| low | D60 | 137.7 | 0.252 | 2524 | 1603 | 4 | 2315 | 24.6 | 25.9 | 25.9 | 5054 |
| low | D300 | 530.6 | 0.849 | 1824 | 1583 | 4 | 2317 | 24.4 | 25.3 | 25.3 | 5040 |
| high | R | 1457.2 | 1.000 | 1620 | 1604 | 0 | | 22.1 | 22.7 | 23.3 | 8098 |
| high | D0 | 139.3 | 0.554 | 2108 | 1361 | 29 | 2102 | 25.3 | 25.8 | 26.4 | 8440 |
| high | D60 | 1416.3 | 0.972 | 1665 | 1599 | 1 | 3069 | 21.8 | 23.6 | 25.3 | 8052 |
| high | D300 | 1414.7 | 0.972 | 1668 | 1604 | 1 | 3067 | 21.8 | 22.8 | 25.9 | 8082 |
| burst | R | 1453.3 | 1.000 | 1627 | 1609 | 0 | | 34.5 | 49.3 | 49.3 | 5733 |
| burst | D0 | 59.8 | 0.182 | 2591 | 1508 | 10 | 2163 | 44.6 | 65.5 | 65.5 | 5832 |
| burst | D60 | 237.5 | 0.282 | 2477 | 1590 | 2 | 2565 | 38.2 | 53.1 | 53.1 | 5783 |
| burst | D300 | 572.4 | 0.672 | 2027 | 1594 | 2 | 2564 | 35.3 | 47.2 | 47.2 | 5684 |

Notes on the table:
- Memory is in MiB, latency in seconds and power in mW.
- In every run, events = reports = `model_used`, and `not_acquired` = 0.

**Every task ended the same way.** All 166 tasks asked the model, had its answer rejected three
times and ended on a rule diagnosis (`too_many_rejections`). This is the known weakness. The arms
differ only in when the model is loaded, not in what it contributes.

### Model memory saved and latency added, against R

| Trace | D0 saved | D0 Δp50 | D60 saved | D60 Δp50 | D300 saved | D300 Δp50 |
|---|---|---|---|---|---|---|
| low | 97.4 % | +3.2 s | 90.5 % | +3.2 s | 63.4 % | +3.0 s |
| high | 90.4 % | +3.2 s | 2.8 % | −0.3 s | 2.9 % | −0.3 s |
| burst | 95.9 % | +10.1 s | 83.7 % | +3.7 s | 60.6 % | +0.8 s |

"Saved" is the saving in `llm_mib_mean`. Δp50 is `lat_p50` minus that of R.

**Corrected 2026-12-02:** the "saved" columns for D0, and for D60 and D300 on low and burst,
are overstated. See "Correction (2026-12-02)" at the end.

### Predictions

| | Verdict | Detail |
|---|---|---|
| P1 | **Not held, strictly** | Held on low and burst. On high, D300 (1414.7) is 1.6 MiB below D60 (1416.3). Both arms had one cold start and the same `loaded_frac`, so this is a tie (0.1 %), not a reversal. But the prediction said ≥ |
| P2 | **Held** | D0 0.076, D60 0.252, D300 0.849 |
| P3 | **Held** | D60 and D300: 1 cold start each, `loaded_frac` 0.972. D0: 29 cold starts |
| P4 | **Held** | low +3.2 s, high +3.2 s |
| P5 | **Held as written** | D60 saves 90.5 % on low and 2.8 % on high. But see finding 1: D0 is a stronger baseline than this prediction assumed |
| P6 | **Held** | `not_acquired` 0 in every run. The lowest `avail_min` was 1361 MiB (high-D0) |

### Findings

1. **A cold start is cheap on this board, so D0 is a strong baseline.**
   - The first start after the page cache is dropped takes about 3.07 s. Every later start takes
     about 2.06 s, because the GGUF is still in the page cache.
   - A task takes about 22 s, because of the three rejected answers. So a cold start per event adds
     about 3.2 s to p50, roughly 15 %.
   - For that, D0 saves 90–97 % of the model memory on every trace. On high it also costs 4.2 %
     more board power (8440 against 8098 mW), from 29 loads.
   - P5's wording holds: D60 is good on low and useless on high. But a policy that is always D0
     is never far from the best memory. What an adaptive policy can still win is latency: about
     3 s per event on dense traces, and the queueing loss in bursts (finding 3). It cannot win much
     memory.
2. **Fixed keep-alive is worst when the gap is just over it.**
   - On low, events are 360 s apart. D300 kept the model loaded 85 % of the time and still
     cold-started on every event (4 of 4).
   - So it paid both costs: 531 MiB mean and the same latency as D0.
   - D60 on low has the same problem at a smaller scale: 4 cold starts and 138 MiB for nothing.
3. **D0 unloads between queued tasks.**
   - In the bursts, events arrive every 15 s and tasks take about 22 s, so tasks queue.
   - D0 stopped the model after each task even when the next task was already waiting. It then
     started it again for that task: 10 starts for 10 events.
   - That is why its burst latency is the worst (p95 65.5 s against R's 49.3 s).
   - The fix is cheap and needs no prediction: do not unload while the queue is not empty.
4. **A resident model costs memory, not power.**
   - On low, R used the least power of the four arms (5016 mW, against 5040–5054 for the others).
     The resident server is idle between tasks.
   - The real cost of residency is about 1.1 GB of MemAvailable (`avail_mean` 1636 against 2727 on
     low).
   - That cost matters only when something else needs the memory. A VisionRT-class workload
     (about 2.6 GB) does.
5. **MemAvailable dips during a model load, but not dangerously.**
   - The lowest point of each D run is during a load. While the server reads the GGUF, page cache
     and the new process are both counted.
   - The lowest of all was 1361 MiB. With the R arm, the lowest point is during inference.
   - The dip goes below the 2112 MiB admission threshold, but it comes after the admission check,
     during the load. No start was refused.

### What this means for T07

- On these traces with no other workload, an adaptive lifecycle has little memory to gain over D0.
  It has about 3 s per event of latency to gain on dense traces.
- Two cheap rules capture most of what is left, and neither needs a forecast:
  - **No unload while the queue is not empty.** This fixes finding 3.
  - **A short keep-alive, or 0, by default.** This avoids the trap in finding 2.
- The case for something more adaptive depends on memory pressure from another workload (E4). The
  policy should then key on MemAvailable as well as on the event rate. Residency costs nothing
  when memory is free, and a lot when it is not.
- If cold starts stop being cheap under pressure (no page cache for the GGUF), that also has to
  be measured in E4. Here even the uncached start was 3.07 s.

### Not settled by this run

- Each arm and trace pair was run once. The differences that matter here are large (cold-start
  counts, memory factors of 10). The ±0.3 s latency differences on high are within noise.
- Latency is dominated by the three model rejections. If the prompt fix lands and tasks get
  shorter, a cold start becomes a larger share of the latency. Finding 1 would then have to be
  measured again.

## Correction (2026-12-02, found in E3b)

The text above is left as it was. This section corrects it.

**What was wrong.** `llm_mib_mean` is the model unit's cgroup `memory.current`. Only the first
start in a run is charged the GGUF's page cache (about 1410 MiB). Every later start reads about
230 MiB, because those pages stay charged to the parent cgroup after the unit stops. MemAvailable
shows each later start costs the same ~1.6 GB. So the column understates the memory of every arm
that restarts the model: D0 everywhere, and D60 and D300 on low and burst. Details:
`2026-12-02-e3b-adaptive-lifecycle.md`.

**Corrected savings against R.** Two estimates, from `benchmarks/runner/e3_memcost.py`:
- *time loaded*: `loaded_frac` × 1611 MiB. `loaded_frac` is not affected. This leaves out the page
  cache that stays after an unload, so it is the most a policy could save;
- *MemAvailable*: the drop from the idle board (3262 MiB). This counts that cache (about 480 MiB)
  as a cost, so it is the least.

| Trace | D0 saved | D60 saved | D300 saved |
|---|---|---|---|
| low | 67–92 % (was 97.4) | 55–75 % (was 90.5) | 12–15 % (was 63.4) |
| high | 30–45 % (was 90.4) | 3 % (was 2.8) | 3 % (was 2.9) |
| burst | 59–82 % (was 95.9) | 52–72 % (was 83.7) | 24–33 % (was 60.6) |

Each range is MemAvailable first, then time loaded.

**What changes in the findings.**
- **Finding 1 is wrong on high.** D0 restarted for each event and was loaded 55 % of the time, so
  it saved 30–45 %, not 90 %. "D0 is never far from the best memory" holds on sparse traces only.
  On a dense trace, D0 pays a cold start per event and still holds the model about half the time.
- **P5** ("D60 saves ≥ 60 % on low") holds on time loaded (75 %) and fails on MemAvailable (55 %).
- **P1** is unchanged: the order R ≥ D300 ≥ D60 ≥ D0 holds on both estimates on low and burst, and
  on high D60 and D300 are still tied.
- Findings 2–5 do not depend on the column and stand. Finding 2's "531 MiB" for low-D300 is
  1368–1438 MiB on the corrected estimates, which makes the point stronger.
