# E4 coexistence: does the agent hurt the primary video workload?

Date: 2026-12-09. Board: Jetson Orin Nano 4GB, `edgeagentrt-image` 624c06f (flashed 2026-12-03),
kernel 5.15.148-l4t-r36.4.4, nvpmodel 25W, original PSU. IMX219 camera on CAM1.

**Status: pre-registered.** This file, the runner and the workload were committed before the
formal run. The results section is added after the run and nothing above it changes.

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

(after the run)
