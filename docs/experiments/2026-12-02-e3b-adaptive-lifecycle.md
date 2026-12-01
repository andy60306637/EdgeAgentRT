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

(after the runs)
