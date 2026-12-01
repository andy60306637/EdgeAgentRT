# E3b (H3, T07): no unload while work is queued, and an adaptive keep-alive

Date: 2026-12-02. Board and setup: as in E3 (`2026-12-01-e3-lifecycle-baselines.md`). The only
difference is agentd, built from the commit that adds this file and installed by hand.

**Status: pre-registered.** This file, the new trace, the generator and the harness changes were
committed before any E3b run. The results section is added after the runs, and nothing above it
changes.

## What changed in agentd (T07)

Two changes came from E3.

**1. No idle unload while an event is queued.**
- E3 found that D0 stopped the model between queued tasks, then started it again for the next one:
  10 starts for 10 burst events.
- The scheduler now tells the lifecycle whether it holds an event (`tick(workPending)`).
- This applies to every keep-alive mode. Memory-pressure unloads are not affected.

**2. An adaptive keep-alive, now the default.**
- The window follows the recent *idle gaps*: the time from a task's release of the model to the
  next task's acquire, over the last 5 tasks. Queued work gives a short gap: the next task
  gathers its evidence before its first model exchange, about 3 s. (The first version of this file
  said "about 0". The smoke test showed 3.1 s, and this was corrected before any E3b run.)
- The window is 1.5 × the median gap, if that is at most `--model-keepalive-max-s` (300).
  Beyond that, the next task is too far away to be worth the memory, so the window is
  `--model-keepalive-min-s` (0). With no gap known yet, it is also the minimum.
- **Start budget.** Once the starts in the last hour reach half of `--model-starts-per-hour`
  (30, the helper's cap), the window is the maximum. It stays there until those starts age out.
  - Why: E3's D0 made 29 starts in 20 minutes. As a default, D0 would hit the helper's cap under
    sustained traffic, and every task after that would fall back to the rule.
- `--model-keepalive-s N` still fixes the window, as in the E3 baselines.

**Designed against E3.** The policy was designed with E3's results in view, so E3's three traces
cannot test it fairly. A held-out trace was made for that: `mixed`, generated once with a fixed
seed and frozen before any run.

## Trace: `mixed` (held out)

`benchmarks/scenarios/e3b_traces.json` (sha256 `22f35799…`), from `gen_e3b_trace.py` (sha256
`c91a9daa…`, seed 20261202).

**Shape.** Poisson arrivals over 1200 s, with a minimum gap of 10 s. The mean gap changes by phase:

| Phase | Mean gap |
|---|---|
| 0–360 s | 150 s (sparse) |
| 360–780 s | 45 s (dense) |
| 780–1200 s | 100 s |

That gives 28 events, at 28, 83, 280, 301, 407, 443, 453, 482, 492, 510, 520, 530, 540, 558, 607,
628, 652, 678, 712, 737, 759, 809, 894, 908, 973, 1015, 1048 and 1112 s.

**The first draft was changed before it was frozen.** It used a mean gap of 30 s and a minimum of
5 s in the dense phase. With tasks of about 22 s, that would have kept a long queue, so the run
would have measured overload rather than the lifecycle. Those parameters were changed before any
run. No other draft was generated, and no seed was tried other than 20261202.

**The queue still builds between 482 and 558 s** (7 events in 76 s). Events of the same type and
resource then merge in the queue. The analysis covers this (see Metrics).

## Arms and runs

The arms are the same agentd build, with different flags.

| Arm | Flags | Meaning |
|---|---|---|
| R | unmanaged, the model started by the harness | resident |
| Q0 | `--model-keepalive-s 0` | E3's D0 plus the no-unload-while-queued rule |
| D60, D300 | `--model-keepalive-s 60 / 300` | as in E3 |
| A | none (the default) | adaptive |

**Runs (9), in this order:**
1. On E3's frozen traces (`e3_traces.json`): low:A, high:A, burst:A, burst:Q0.
2. On `mixed`: Q0, D60, A, D300, R.

**Comparing with E3's runs.** On E3's traces, A is compared with the E3 runs of R, D60 and D300.
Those were made with the earlier build, one day before.
- The no-unload rule cannot change R, D60 or D300 there. It only stops an unload when an event is
  waiting, and with a keep-alive of 60 s or more, a waiting event always finds the model loaded.
- So the earlier runs stand for these arms. D0 is the exception, which is why burst:Q0 is run
  again.

**Harness:** `benchmarks/runner/e3_lifecycle.py`. It now also records `event_dequeued` from
agentd's trace, and adds arms A and Q0 (sha256 `018a7715…`). **Summary:** `e3_summary.py` (sha256
`554c3201…`).

## Metrics

The metrics are those of E3, with two additions for events that merged in the queue:
- **`absorbed`:** events with no report of their own. Each one is counted at the latency of the
  report that covered it: the earliest report on the same resource, written after the event
  arrived, whose event was dequeued with `coalesced` > 0.
- **`lost`:** events with neither their own report nor a covering one.

Rerunning the changed summary on E3's data gives the same numbers, with `absorbed` = `lost` = 0
everywhere.

## Predictions (written before the runs)

A host simulation was used to set these. It used a fixed 22 s task, a cold start of 2.1 s and
FIFO order, and its memory numbers are only relative.

| | Prediction |
|---|---|
| Q1 | **The no-unload rule, burst:Q0.** ≤ 3 cold starts (E3's D0 made 10); `lat_p95` ≤ 55.3 s (R + 6 s; D0 had 65.5); `llm_mib_mean` ≤ 150 MiB |
| Q2 | **Memory on E3's traces.** low:A `llm_mib_mean` ≤ 60 MiB with 4 cold starts (D0: 38.4). burst:A ≤ 150 MiB with ≤ 3 cold starts. high:A ≥ 1300 MiB with ≤ 3 cold starts: it should behave like D60 there |
| Q3 | **Latency on E3's traces.** A's `lat_p50`: on high and burst, at most D60's + 1.0 s (22.8 s and 39.2 s); on low, at most D0's + 1.0 s (25.6 s) |
| Q4 | **The held-out test, on `mixed`.** All three: A's `llm_mib_mean` < D60's; A's cold starts < Q0's; A's `lat_p50` ≤ D60's + 1.5 s |
| Q5 | **Safety, every run.** `not_acquired` = 0, `lost` = 0, `avail_min` > 1000 MiB |

**Decision rule, fixed now.**
- If Q4 holds, the adaptive keep-alive stays agentd's default.
- If it does not, the default goes back to a fixed 60 s before the next image build, and the
  result is reported as such.
- Q2 and Q3 are on traces the policy was designed against. Passing them is expected, and is not
  evidence on its own.

## Not measured here

- **Memory pressure from another workload.** That is E4. The adaptive window does not look at
  MemAvailable yet, only at the gaps; memory-pressure events still unload.
- **Several runs per arm.** Each arm and trace pair runs once, as in E3.
- **Whether 1.5 × median and 5 gaps are the best constants.** They were chosen, not tuned. A
  sweep on the E3 traces would fit them to those traces.

## Results

Run 2026-12-01, 18:22–21:33 UTC (board clock), 9 runs in the pre-registered order, from
`run_e3b.sh`. The harness and both trace files on the board had the pre-registered hashes
(`018a7715…`, `21b8dc75…`, `22f35799…`). No run was repeated or dropped.

**Raw data:** `raw/2026-12-02-e3b-adaptive-lifecycle/`: one JSON per run, `e3b.log`, `run_e3b.sh`,
and `summary.json` (the `e3_summary.py` rows of both trace files).

**Verdict: Q4 failed, so by the decision rule agentd's default keep-alive is a fixed 60 s again.**
The adaptive keep-alive stays in agentd behind `--model-keepalive-adaptive`. The no-unload rule
stays: it is independent of the window and did what it was meant to (Q1).

### Per run

| Trace | Arm | `llm_mib_mean` | `loaded_frac` | `avail_mean` | `avail_min` | Cold starts | `lat_p50` | `lat_p95` | `lat_max` | `power_mw` |
|---|---|---|---|---|---|---|---|---|---|---|
| low | A | 38.5 | 0.077 | 2710 | 1598 | 4 | 24.9 | 25.9 | 25.9 | 5035 |
| high | A | 277.9 | 0.958 | 1662 | 1577 | 2 | 22.2 | 24.8 | 25.8 | 8124 |
| burst | Q0 | 150.3 | 0.184 | 2591 | 1592 | 2 | 38.6 | 53.8 | 53.8 | 5750 |
| burst | A | 156.2 | 0.192 | 2582 | 1589 | 2 | 39.6 | 53.6 | 53.6 | 5773 |
| mixed | R | 1457.9 | 1.000 | 1598 | 1578 | 0 | 22.6 | 53.7 | 65.4 | 7738 |
| mixed | Q0 | 131.0 | 0.483 | 2212 | 1445 | 14 | 25.5 | 43.9 | 54.7 | 7848 |
| mixed | D60 | 345.7 | 0.843 | 1792 | 1549 | 4 | 23.7 | 51.4 | 62.5 | 7703 |
| mixed | D300 | 1417.6 | 0.973 | 1648 | 1589 | 1 | 24.7 | 44.7 | 57.9 | 7954 |
| mixed | A | 178.6 | 0.667 | 1984 | 1464 | 10 | 25.4 | 52.1 | 63.8 | 7842 |

Notes:
- Memory in MiB, latency in seconds, power in mW. E3's rows for R, D0, D60 and D300 on low, high
  and burst are in the E3 report.
- `not_acquired` = 0 and `lost` = 0 in every run.
- On `mixed`, every arm had 26 reports for 28 events. The other 2 were absorbed (merged into a
  queued event on the same resource) and counted at the covering report's latency.
- As in E3, every task asked the model and ended on the rule after three rejected answers.

### `llm_mib_mean` understates the model memory of any arm that restarts the model

Found while checking Q2. The column is the model unit's cgroup `memory.current`.
- The first start in a run reads about 1410 MiB. Any later start reads about 230 MiB, while
  MemAvailable drops by the same ~1.6 GB as for the first start.
- Why: after the first start the GGUF stays in the page cache, and those pages stay charged to the
  parent cgroup when the unit stops. A later instance of the unit only gets charged its own
  anonymous memory.
- Example: high:A unloaded after the first event (no gap known yet), started again for the second
  and then held the model for the rest of the run (`loaded_frac` 0.958, `avail_mean` 1662, the same
  as E3's D60 at 1665). `llm_mib_mean` reads 277.9.
- E3 has the same fault. Its memory savings for D0, and for D60 on low and burst, are overstated.
  The correction is in the E3 report.

Predictions are scored below on the pre-registered metric, as written. Two estimates that do not
have the fault were added afterwards (`benchmarks/runner/e3_memcost.py`, not pre-registered):
- `loaded_est`: `loaded_frac` × 1611 MiB, the measured footprint (T06). Warm starts still pass the
  100 MiB threshold, so `loaded_frac` is sound. It leaves out the page cache that stays after an
  unload, so it is a lower bound.
- `avail_cost`: MemAvailable given up against the idle board (3262 MiB). It counts that cache
  (about 480 MiB once the model has been loaded once) as a cost, so it is an upper bound. Whether a
  workload under pressure gets it back is E4's question.

| Trace | Arm | `loaded_est` | `avail_cost` |
|---|---|---|---|
| low | A | 123 | 552 |
| high | A | 1544 | 1600 |
| burst | Q0 | 296 | 671 |
| burst | A | 309 | 680 |
| mixed | R | 1611 | 1664 |
| mixed | Q0 | 778 | 1050 |
| mixed | D60 | 1359 | 1470 |
| mixed | D300 | 1568 | 1614 |
| mixed | A | 1074 | 1278 |

For E3's D0 on burst: `loaded_est` 294, `avail_cost` 671.

### Predictions

| | Verdict | Detail |
|---|---|---|
| Q1 | **Not held, strictly** | 2 cold starts (≤ 3) and `lat_p95` 53.8 s (≤ 55.3) held. `llm_mib_mean` 150.3 is 0.3 MiB over 150. The miss is the metric fault: Q0 kept its first, uncached start through the burst, while E3's D0 restarted warm. On both sound estimates Q0 holds the same memory as D0 (296 / 671 against 294 / 671) |
| Q2 | **Not held** | low:A held (38.5 MiB, 4 cold starts). burst:A: 156.2 MiB, over 150 (2 cold starts held). high:A: 277.9 MiB, far under the ≥ 1300 predicted; this is the metric fault, since by `loaded_frac` and `avail_mean` it behaved like D60 as intended, with 2 cold starts (≤ 3) |
| Q3 | **Not held** | high 22.2 s (≤ 22.8) and low 24.9 s (≤ 25.6) held. burst 39.6 s is 0.4 s over 39.2 |
| Q4 | **Not held** | Memory held: 178.6 < 345.7 MiB, and also on both sound estimates (1074 < 1359, 1278 < 1470). Cold starts held: 10 < 14. Latency failed: `lat_p50` 25.4 s against D60's 23.7 + 1.5 = 25.2 s |
| Q5 | **Held** | `not_acquired` 0 and `lost` 0 in every run. Lowest `avail_min` 1445 MiB (mixed-Q0) |

Q2 and Q3 were on the traces the policy was designed against. Their misses are small, but they
are misses as written.

### Findings

1. **The no-unload rule works.** On burst, Q0 against E3's D0: 2 cold starts instead of 10,
   `lat_p50` 38.6 s instead of 44.6, `lat_p95` 53.8 s instead of 65.5, and the same memory on both
   sound estimates. It stays.
2. **The adaptive window failed because queued work entered the gap history.**
   - In mixed-A, the dense phase queued tasks between 482 and 558 s. Each queued task gave a gap
     of about 3.1 s (its own evidence collection). After that run of tasks, all 5 remembered gaps
     were about 3 s, so the window was about 4.7 s.
   - The next real gaps were 14–30 s. 5 of A's 9 restarts came after a window of 8.2 s or less
     set this way.
   - A gap that begins while the next event is already waiting measures service, not arrivals.
     The design recorded it anyway. The pre-registration noted the 3 s value, but neither it nor
     the host simulation caught what it does to the median.
3. **The miss is small, and the rule was fixed in advance.** A's `lat_p50` was 0.2 s outside the
   margin, from one run per arm. That is within what a rerun could move. The decision rule did not
   allow for that, so it is applied as written.
4. **On `mixed`, no arm dominates.** Against D60, A gave up 1.7 s of `lat_p50` for 285–192 MiB less
   (the two sound estimates). Q0 saved more memory again, for 1.8 s. D300 cost almost as much as R
   and was not faster than D60.
5. **E3's "D0 saves 90–97 %" is wrong for the dense trace.** On high, D0 restarted for each event
   and was loaded 55 % of the time: it saved 30–45 %, not 90 %. See the E3 correction.

### What changes

- agentd's default keep-alive is fixed at 60 s again (`ModelConfig::adaptive = false`).
  `--model-keepalive-adaptive` turns the E3b policy on, for further experiments.
- The harness's arm A now passes that flag, so it still means what it meant in E3b.
- A successor policy would record a gap only when nothing was queued at release (arrival gaps, not
  service gaps). It is designed after seeing this data, so it would need a new pre-registration
  and a new held-out trace. Not started.
- Memory comparisons from now on use `loaded_est` and `avail_cost`, not `llm_mib_mean` alone.
