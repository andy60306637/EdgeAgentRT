# E4 coexistence: does the agent hurt the primary video workload?

Date: 2026-12-09. Board: Jetson Orin Nano 4GB, `edgeagentrt-image` 624c06f (flashed 2026-12-03),
kernel 5.15.148-l4t-r36.4.4, nvpmodel 25W, original PSU. IMX219 camera on CAM1.

**Status: done.** This file, the runner and the workload were committed before the formal run
(1278bdc). The results section was added after the run, and nothing above it changed.

## Question

Plan §8.1 E4: with the agent on the device, does the primary workload keep its frame rate and
frame timing? Compare four conditions: the workload alone, with the agent idle, with the model
server run without management, and with the managed agent.

KPI (plan §8.3): managed frame rate ≥ 95 % of the workload alone. The p95 frame interval and the
late frames are reported alongside.

## Setup

**agentd under test:** `/usr/bin/agentd` sha256 `9aa44b53…`, built from 35fc478, product default
configuration:
- `--model-managed`: on-demand model, fixed 60 s keep-alive, no unload while a task is queued;
- the C1 fixed investigation workflow.

C2's evaluation drop-in (open mode, `c2-open.conf`) is set aside for E4 and put back afterwards.
`--history-db` (T08) is not enabled. The helper and the other services run as installed.

**Model server:** `edgeagent-llm.service`, Qwen2.5-1.5B-Instruct Q4_K_M:
`llama-server -ngl 99 -c 4096 -np 1 --cache-ram 0`.

**Workload:** `edgeagent-e4-workload` (`tools/e4/e4_workload.cpp`), aarch64 sha256 `1391b603…`.
Camera 1920×1080 at 30 fps, NV12 in NVMM, `nvarguscamerasrc sensor-id=0`. It runs in two modes:

| Mode | Pipeline | What it loads |
|---|---|---|
| capture | camera → fakesink | Only the camera path (ISP). It is how `edgeagent-simapp` opens the camera. CPU and GPU stay almost idle. |
| process | camera → `nvvidconv` to GRAY8 in system memory → leaky 2-buffer queue → a fixed CPU pass per frame | VIC, memory bandwidth and one CPU core. The CPU pass is a 3×3 box blur, then the difference from the previous frame and a count of changed pixels: a simple motion detector. |

How frames are counted:
- **capture:** a frame counts when it reaches the sink.
- **process:** a frame counts when its CPU pass ends.
- **Late frame:** an interval above 1.5× the 33.3 ms period, so at least one frame is missing.
- **process only:** a frame the analysis cannot keep up with is dropped by the queue, so it shows
  as a late interval. The CPU pass time is reported as `proc_ms`.

Measured alone on the board, before this run:
- **process:** 13.4 ms p50 and 16.3 ms p95 per frame, about 40 % of the frame budget.
- **capture:** its own late frames, 5–35 per minute, come from the camera path itself.

**What GPU-heavy workloads are not covered:** neither mode uses the GPU. A primary workload that
runs its own neural network on the GPU would compete with the model directly. That needs a CUDA
workload and is not tested here.

**Conditions:**

| Condition | What runs besides the workload |
|---|---|
| alone | nothing: agentd and the model server are stopped |
| agent_idle | agentd as installed, no events |
| unmanaged | the model server started by hand and asked back to back: 128-token completions with `temperature` 0 and no prompt cache. No agentd, no admission, no keep-alive. The worst case without management. |
| managed | agentd as installed. Every 60 s, `edgeagent-ctl investigate edgeagent-simapp.service` asks it for an investigation. agentd starts, uses and stops the model by its own rules. |

**Notes on the conditions:**
- `edgeagent-simapp` is stopped for the whole run, because the workload needs the camera.
- The managed investigations therefore look at a stopped app. Each one is the full C1 workflow:
  the evidence tools and one model assessment.
- agentd is stopped before `edgeagent-simapp`, so it does not report the app being stopped.

**Runner:** `benchmarks/runner/e4_coexistence.py` (sha256 `35706e02…`; workload source `493fcd34…`). Settings:

```
run --modes capture,process --seconds 300 --rounds 3 --settle-s 20 --task-every-s 60
```

That is 24 runs of 300 s.

**Order:**
- Each round runs all four conditions in an order rotated by one per round.
- The two modes alternate which goes first: round 1 is capture then process, round 2 process
  then capture, round 3 capture then process.

**Before the run:** reboot the board. The Argus camera path leaks kernel memory per frame
(kmalloc-256). The runner records kmalloc-256 before and after.

**Sampling:** tegrastats every 1 s gives RAM, CPU, GPU (GR3D), CPU temperature and VDD_IN.
VDD_IN is the whole board's input power.

## Metrics (per run, then the median per mode and condition)

| Metric | Definition |
|---|---|
| `fps` | Frames counted ÷ run time |
| `fps_vs_alone_pct` | `fps` ÷ `fps` of alone in the same mode |
| `p95_ms`, `max_ms` | Frame interval percentiles |
| `late` | Intervals above 50 ms |
| `proc_p95_ms` | process only: the CPU pass p95 |
| RAM, CPU, GPU, VDD_IN, temperature | tegrastats mean (max for RAM and temperature) |
| `model_requests` | unmanaged: finished completions |
| `tasks_finished`, `task_s_median` | managed: agentd tasks finished in the window and their median time |

**Validity:**
- A run is valid if the workload exits 0 with a summary line.
- An agent_idle run is valid only if agentd finished no task in it.
- An invalid run is repeated once at the end of the run and reported as a deviation.

## Known before the run (smoke tests, not part of the data)

Three short smoke runs (60 s per condition, 1 round) were used to check the harness:
1. **First smoke run:** every run counted as invalid.
   - `pkill -f e4-loadgen.sh` killed the ssh shell that ran it, so `rc` was lost.
   - The agentd task count used `journalctl -S`, which is unreliable on this board (see C1), so
     it counted tasks from earlier boots.
   - Both were fixed. Tasks are now counted by boot and monotonic time, and the load generator is
     stopped by its pid.
2. **Second smoke run (capture):** all four conditions were within 2 % of alone (29.2–29.7 fps).
   Unmanaged ran 11 requests, GPU 96 %, VDD_IN 13.3 W against 6.4 W alone. Managed ran 1 task in
   60 s.
3. **Third smoke run (process):** again all four within 0.2 % of alone (29.73–29.79 fps), 0 late
   frames, CPU pass p95 15.9–16.6 ms in every condition.
   - Unmanaged: GPU 96 %, VDD_IN 13.6 W against 6.8 W alone.
   - Managed: 1 task (15.5 s), GPU 19.7 %, RAM max +1344 MB against alone.
   - The model server runs on the GPU and uses little CPU, so even unmanaged it does not reach this
     workload. The smoke runs are one 60 s run each, so the predictions below leave a margin.

## Predictions (written before the run)

Per mode, on the medians of the three rounds unless said otherwise.

| | Prediction |
|---|---|
| P1 (KPI) | managed `fps` ≥ 95 % of alone in both modes |
| P2 | managed `fps` within 2 % of alone in both modes |
| P3 | unmanaged `fps` ≥ 95 % of alone in both modes: with these workloads even the unmanaged worst case does not cost frame rate |
| P4 | process: managed and unmanaged `proc_p95_ms` at most 2 ms above alone; managed `late` ≤ 5 |
| P5 | agent_idle: all 6 runs valid (no task), `fps` within 1 % of alone |
| P6 | Cost: unmanaged GPU mean ≥ 90 % and VDD_IN ≥ 1.8× alone; managed GPU mean ≤ 30 %, VDD_IN between alone and unmanaged; managed RAM max at most 1500 MB above alone |
| P7 | Every managed run: ≥ 4 tasks finished, every outcome `assessed` |

**What follows:**
- **P1 holds:** the KPI is met for these two workloads. It says nothing about a GPU-heavy one.
- **P3 also holds:** management is not what protects the frame rate here. Its value on this board
  is memory and power (P6), and keeping a GPU-heavy workload safe is still untested. The report
  will say so.
- **P1 fails:** managed inference costs frame rate even with a light workload. That would point
  at admission or throttling work before E5.

## Not measured here

- **GPU-heavy primary workloads:** see the setup.
- **Other power modes:** only 25W.
- **Long-run thermal behaviour and the kernel leak:** E5.
- **Diagnosis quality:** the investigations look at a stopped app; quality is C1/C2's subject.

## Results

**The run:**
- 2026-12-09 22:00 to 2026-12-10 00:11 (host time), 24 runs in the pre-registered order.
- The board was rebooted before the run: uptime 51 s at the start.
- On the board: agentd sha256 `9aa44b53…`, workload `1391b603…`, no agentd drop-in.
- All 24 runs were valid, and every agent_idle run finished no task. Nothing was repeated or
  dropped, and there were no deviations.

**Raw data:** `raw/2026-12-09-e4-coexistence/`:
- `summary.json`, `board.json`, `full.log`;
- per run: the workload's JSON lines, tegrastats (gzip), the load generator's output and the
  agentd `task_finished` lines.

### Medians per mode and condition (3 runs each)

| Mode | Condition | fps | % of alone | p95 ms | max ms | late | CPU pass p95 ms | RAM MB (mean) | CPU % | GPU % | VDD_IN mW | CPU temp max °C | Model work |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| capture | alone | 29.58 | 100.0 | 35.52 | 101.0 | 114 | | 976 | 5.9 | 0.0 | 6381 | 51.6 | |
| capture | agent_idle | 29.55 | 99.9 | 35.46 | 100.8 | 121 | | 957 | 6.4 | 0.0 | 6392 | 51.2 | 0 tasks |
| capture | unmanaged | 29.77 | 100.6 | 35.24 | 102.1 | 54 | | 2264 | 6.7 | 95.8 | 13414 | 61.3 | 56 completions |
| capture | managed | 29.69 | 100.4 | 35.36 | 100.0 | 83 | | 2291 | 7.0 | 15.6 | 7505 | 58.3 | 5 tasks, 11.5 s median |
| process | alone | 29.95 | 100.0 | 37.21 | 68.2 | 4 | 16.22 | 955 | 15.4 | 0.0 | 6783 | 52.2 | |
| process | agent_idle | 29.96 | 100.0 | 37.26 | 65.7 | 2 | 16.09 | 971 | 15.7 | 0.0 | 6793 | 52.0 | 0 tasks |
| process | unmanaged | 29.95 | 100.0 | 37.43 | 70.1 | 3 | 16.19 | 2282 | 16.0 | 95.9 | 13738 | 61.9 | 56 completions |
| process | managed | 29.96 | 100.0 | 37.35 | 68.9 | 2 | 16.29 | 2295 | 16.3 | 15.2 | 7940 | 58.7 | 5 tasks, 11.7 s median |

The spread across rounds was small:
- every run's `fps` was within 29.53–29.81 (capture) and 29.93–29.96 (process);
- the lowest 10 s window in any run was 27.8 fps (capture, alone, round 3).

### Predictions

| | Result | Held? |
|---|---|---|
| P1 (KPI) | managed 100.4 % (capture), 100.0 % (process) of alone | yes |
| P2 | within 2 %: +0.4 % and 0.0 % | yes |
| P3 | unmanaged 100.6 % and 100.0 % of alone | yes |
| P4 | process CPU pass p95: managed +0.07 ms, unmanaged −0.03 ms against alone; managed late 2 | yes |
| P5 | 6/6 agent_idle runs valid; fps 99.9 % and 100.0 % | yes |
| P6 | unmanaged GPU 95.8/95.9 %, VDD_IN 2.10×/2.03× alone; managed GPU 15.6/15.2 %, VDD_IN 7.5/7.9 W (between); managed RAM max +1340/+1365 MB | yes |
| P7 | 6/6 managed runs: 5 tasks finished, all `assessed` | yes |

7/7 held.

### What it means

- **KPI met for these workloads.** With the agent managed, idle or even unmanaged, the camera
  workload kept its frame rate. That held for the capture path as simapp uses it, and with a CPU
  analysis pass per frame. Frame timing and the analysis pass's time did not move either.
- **Management did not protect the frame rate here, because nothing needed protecting.**
  - The model runs on the GPU. These workloads use the camera path, VIC and one CPU core.
  - Even the back-to-back unmanaged worst case (GPU 96 %) cost nothing measurable.
  - P3 holding means E4 gives no evidence for or against management as a frame-rate guard.
- **What management did change is cost.** Against the unmanaged worst case:
  - **GPU:** 15 % mean instead of 96 %.
  - **Board power:** +1.1 W instead of +7.0 W.
  - **CPU peak temperature:** 58 °C instead of 61–62 °C.
  - **RAM:** about the same within these 300 s runs, since the model stays loaded under a 60 s
    keep-alive with a task every 60 s. The memory saving between tasks is E3's subject.
  - **Model work:** the two did different amounts, 5 investigations against 56 completions per
    run, so this is the price of each condition as run, not a like-for-like efficiency number.
- **Late frames in capture mode come from the camera path itself:** 114 per 300 s alone. They were
  fewer under load: 54 unmanaged, 83 managed. A plausible reason is that clocks run higher when the
  GPU or CPU is busy. That was not checked, so treat it as a guess.
- **Still open:**
  - A primary workload that uses the GPU itself, for example its own neural network, would compete
    with the model directly. That is the case where admission and throttling matter, and it is
    not tested. It needs a CUDA (or TensorRT) workload in the image.
  - Other power modes are not tested.
- **The kernel leak showed as expected.** kmalloc-256 objects went from 11,536 to 227,504 over the
  2.2 h camera run, about 55 MB. That matches about 630 MB a day at 30 fps.
