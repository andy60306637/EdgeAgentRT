# 2026-12-01: M2-4, `agentd --daemon` on the Jetson

This is the first on-device run of the thread-per-module runtime (ADR-08, M2-1..M2-3, commit `814ad18`). It
checks three things:
- the runtime's own overhead against the plan §8.3 KPIs;
- monitor-driven, end-to-end handling of real faults;
- shutdown during a live model exchange, under an event storm.

**This is not an accuracy evaluation.** The fault cases are the known E2 shapes and are not held-out. Diagnosis
accuracy is measured by E2 (`2026-12-01-e2-p0-heldout.md`).

## Setup

| Item | Value |
|---|---|
| Board | Jetson Orin Nano 4GB, `edgeagentrt-image`, original PSU |
| agentd | cross-built from `814ad18` (Yocto `--target edgeagentrt`) |
| Model | Qwen2.5-1.5B-Instruct Q4_K_M, llama-server `-ngl 99 -c 4096 -np 1 --cache-ram 0` (ADR-04) |
| Runner | `benchmarks/runner/m2_daemon_on_device.py` (reuses the E2 fault helpers and ground-truth scoring) |

## 1. Idle overhead (plan §8.3 KPIs)

The daemon ran for 300 s with the CPU and memory monitors at a 1 s interval and no events.

| Metric | Measured | KPI |
|---|---|---|
| agentd CPU | **0.67 %** of one core (201 ticks in 300 s, from `/proc/PID/stat` utime + stime) | ≤ 3 % ✅ |
| agentd RSS (idle) | **1.6 MiB** (VmRSS = VmHWM) | ≤ 64 MiB ✅ |
| agentd RSS after 9 tasks | **5.7 MiB** (VmHWM) | ≤ 64 MiB ✅ |
| Threads | 4 (main, monitor, intake, scheduler) | as designed |
| Health records | 30, all `ok` | — |
| Spurious tasks | 0 | — |

The RSS covers agentd alone. The per-task Python ai-worker and llama-server are separate processes. llama-server
is budgeted in ADR-04 at ~500 MiB RSS plus its GPU allocation.

## 2. Real faults, end to end (3 repetitions each)

Daemon settings: `--monitors cpu,memory --cpu-threshold 50 --cpu-samples 3 --mem-available-pct 30 --mem-samples 3`,
with the real ai-worker. Each fault ran as the transient unit `edgeagent-demo-worker.service`, as in E2.

- **F01 and F02 were detected by agentd's own monitor.**
- **F03 was reported through the intake FIFO**, because the service monitor (T04) is not built yet.

Latencies are measured from the fault start, on CLOCK_MONOTONIC.

| Fault | Correct (ground truth) | Fault → event | Fault → report | Final source |
|---|---|---|---|---|
| F01 CPU (4 threads) | **3/3** | 2.9–3.7 s | 7.8–15.0 s | model 2, rule fallback 1 |
| F02 memory (800 MiB) | **3/3** | 4.6–4.8 s | 11.5–12.6 s | model 3 |
| F03 crash (exit 3) | **3/3** | 1.1 s (crash delay 1 s + intake) | 6.8–7.0 s | rule fallback 3 |

- **Exactly 9 tasks for 9 faults.** The detectors raised once per episode, and no event fired during model
  inference or between cases.
- **Detection latency follows the configuration.**
  - CPU: 3 samples at 1 s, about 3 s.
  - Memory: 3 samples, plus the time demo-worker takes to allocate 800 MiB.
- **The model behaved as in E2 v2.**
  - F03: every answer was rejected as `unspecific`, because it did not name the unit, and fell back to the rule.
  - F01 repetition 1: rejected three times, then fell back, after 15.0 s.
  - F02: the model named demo-worker all 3 times. This is too small a sample, and not held-out, so it must not be
    read as an F02 accuracy improvement.

## 3. Storm and shutdown during a model exchange

One `cpu_runaway` event started a task. While that task's model exchange was in flight, 1000 info events and
3 critical events were written to the FIFO in 5 ms. SIGTERM was sent 0.5 s later.

| Check | Result |
|---|---|
| Queue bound | high-water **32 / 32** |
| Push accounting | 1004 pushed = 36 queued + 0 coalesced + 968 dropped new + 0 after close ✅ |
| Queue accounting | 36 queued = 1 popped + 3 evicted (by the critical events) + 32 discarded at stop ✅ |
| SIGTERM → exit | **338 ms** (`shutdown_ms` 314) |
| In-flight task | report `cancelled`, evidence kept (1 observation), rule diagnosis |
| Worker | terminated with SIGTERM after the 300 ms grace: blocked in its HTTP call, it does not read the EOF |
| Exit code / threads | 0; intake and scheduler `finished` |

## Findings and follow-ups

- **All three M2-relevant §8.3 KPIs are met on the device:** idle CPU, agentd RSS, and a queue that never exceeds
  its capacity with reported drops.
- **Cancelling the worker does not cancel the inference.** On shutdown, the ai-worker is terminated while its
  HTTP request is in flight. llama-server most likely finishes that generation anyway, a few seconds of GPU,
  because it was not observed to stop. This belongs to the lifecycle work (T06/T07): cancel the server-side
  request, or abort the slot, when a task is cancelled.
- **Trace volume under a storm.** Every overflow is traced: 971 `queue_overflow` records for one storm. That is
  correct, but it is unbounded disk I/O under an adversarial input. To do: rate-limit to one summary record per
  interval, with the counters already in `health`.
- **Service monitor (T04)** is still missing. F03 depends on the intake FIFO.
- **systemd watchdog (T09).** Health already identifies a stalled thread. Wire `WATCHDOG=1` to it, and add an
  agentd systemd unit to the image.

Raw data: `docs/experiments/raw/2026-12-01-m2-daemon-on-device/`, with the summary, traces, reports and run log
for each phase.
