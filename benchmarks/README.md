# Benchmarks

Runners for the plan's experiments (§8.1). Results go to `benchmarks/results/` (not in the
repository; the write-ups in `docs/experiments/` quote them). Every runner records the board's
facts (agentd's ExecStart and hash, kernel, uptime) next to its results.

| Experiment | Runner | Status |
|---|---|---|
| E1 runtime efficiency (vs a general agent runtime) | `runner/e1_runtime.py` + `e1/` (OpenCode configuration, MCP bridge), `tools/eval/e1_tool.cpp` | done 2026-12-17: P1–P5 hold; OpenCode 15× memory, 36× CPU per task, 10× idle RSS; agentd's idle CPU higher (2.4 % vs 0.2 %) ([results](../docs/experiments/2026-12-17-e1-runtime-efficiency.md#results-2026-12-17)) |
| E2 intelligence (rule vs fixed+LLM vs constrained ReAct) | `runner/e2_*.py` | done for P0 and F08–F11 (`docs/experiments/2026-12-0*-e2-*`) |
| C1/C2 out-of-script anomalies | `tools/eval/c1_eval.py`, `tools/eval/c2_eval.py` | C1 done; C2 done (2026-12-19, negative) |
| E3 lifecycle (resident vs on-demand vs adaptive) | `runner/e3_*.py` | done (`docs/experiments/2026-12-0*-e3*`) |
| E4 coexistence with the video workload | `runner/e4_coexistence.py` + `tools/e4/e4_workload.cpp` | done 2026-12-10, 7/7 predictions (`docs/experiments/2026-12-09-e4-coexistence.md`) |
| E5 security and reliability (fault matrix, soak) | `runner/e5_soak.py` + `collectors/soak_sampler.sh` | done 2026-12-14: P1–P8, P11 hold; P9 and P10 (MemAvailable) fail ([results](../docs/experiments/2026-12-11-e5-soak.md#results)); P9 fix confirmed on the board 2026-12-15 ([E5b](../docs/experiments/2026-12-14-e5b-agentd-rss-confirm.md#results)) |

## Before a run on the board

- **Power supply.** Use the original power supply (`docs/experiments/2026-11-30-cpu-hang-bisection.md`).
- **Kernel leak.** On stock L4T R36.4.4 the Argus camera path leaks one kmalloc-256 object per frame
  in the kernel, about 630 MB a day at 30 fps. Long runs then show a falling MemAvailable that is
  not agentd's. The board has the backported fix since 2026-12-10
  (`docs/experiments/2026-12-10-host1x-fence-leak-fix.md`). Without it, reboot first. The E5
  sampler records kmalloc-256 either way.
- **The agentd under test.** Write down its configuration. An evaluation drop-in (for example C2's
  open mode) changes what is measured.

## E4

```
python3 benchmarks/runner/e4_coexistence.py run --out benchmarks/results/e4-<date> \
    --workload-bin <aarch64 edgeagent-e4-workload> [--source camera|test] [--modes capture,process] \
    [--seconds 300] [--rounds 3]
```

**Conditions.** Four conditions, in a rotated order each round:

- `alone`: the workload only.
- `agent_idle`: plus agentd, with no tasks. The run counts as invalid if agentd ran a task.
- `unmanaged`: the model server is asked back to back, without agentd.
- `managed`: agentd is asked for an investigation every 60 s.

**Workload and measurements.** `edgeagent-e4-workload` is a fixed GStreamer pipeline (camera 1080p30
NV12 in NVMM, or a test pattern). It runs in two modes:

- `capture`: frames go to a fakesink, as `edgeagent-simapp` opens the camera. CPU and GPU stay
  almost idle.
- `process`: frames are copied to system memory as GRAY8 and a fixed CPU pass runs per frame (a
  simple motion detector). A leaky queue drops the frames the pass cannot keep up with.

It measures the interval between frames at the sink, or in `process` mode when the pass ends.
tegrastats gives RAM, CPU, GPU, temperature and VDD_IN. Pre-registration and results:
`docs/experiments/2026-12-09-e4-coexistence.md`.

**KPI (plan §8.3).** Managed frame rate ≥ 95 % of `alone`. The p95 interval and late frames are
reported alongside.

## E5

```
python3 benchmarks/runner/e5_soak.py start    --out DIR [--interval-s 60]   # sampler on the board
python3 benchmarks/runner/e5_soak.py schedule --out DIR [--smoke-h 24 --fault-h 48 --every-min 30 \
    --probe-every-min 120 --seed 1]                                          # events, on the board
python3 benchmarks/runner/e5_soak.py stop     --out DIR                      # stop both, fetch
python3 benchmarks/runner/e5_soak.py analyse  DIR
```

**Phases.** One boot, one 72 h run: 24 h smoke (no faults), then 48 h with a fault every 30 min.
An operator investigation (a probe) runs every 2 h for the whole run, so the worker, the model
and the history are used, not only idle.

**On the board.** The sampler and the schedule both run as transient units and write to
`/var/lib/e5-soak`; the host is needed only to start and to fetch. The schedule takes its times
from `/proc/uptime` and appends the agentd and kernel journal after each event.

**Faults.** The eight of plan §8.2 that can be injected from outside: worker and model killed
mid-task, agentd stalled (watchdog), an event storm, four forged control requests, the app killed,
memory pressure with a task in it, the helper killed. The runner's docstring has the details.

**Recorded.**

- Injected and unexpected restarts are counted separately.
- Recovery time per fault, and the watchdog's time for a stall.
- RSS, FD and thread trends per unit and for the worker, over the smoke phase and the run.
- MemAvailable, SUnreclaim and kmalloc-256 trends (the camera path's kernel leak).
- Each investigation's outcome, matched by event id.
- Forged control requests, which must all be refused; audit records by kind; event drops;
  history write errors; kernel OOM kills.

Pre-registration and results: `docs/experiments/2026-12-11-e5-soak.md`.
