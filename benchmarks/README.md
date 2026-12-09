# Benchmarks

Runners for the plan's experiments (§8.1). Results go to `benchmarks/results/` (not in the
repository; the write-ups in `docs/experiments/` quote them). Every runner records the board's
facts (agentd's ExecStart and hash, kernel, uptime) next to its results.

| Experiment | Runner | Status |
|---|---|---|
| E1 runtime efficiency (vs a general agent runtime) | — | not started |
| E2 intelligence (rule vs fixed+LLM vs constrained ReAct) | `runner/e2_*.py` | done for P0 and F08–F11 (`docs/experiments/2026-12-0*-e2-*`) |
| C1/C2 out-of-script anomalies | `tools/eval/c1_eval.py`, `tools/eval/c2_eval.py` | C1 done; C2 dev rehearsal |
| E3 lifecycle (resident vs on-demand vs adaptive) | `runner/e3_*.py` | done (`docs/experiments/2026-12-0*-e3*`) |
| E4 coexistence with the video workload | `runner/e4_coexistence.py` + `tools/e4/e4_workload.cpp` | runner ready |
| E5 security and reliability (fault matrix, soak) | `runner/e5_soak.py` + `collectors/soak_sampler.sh` | runner ready |

## Before a run on the board

- **Power supply.** Use the original power supply (`docs/experiments/2026-11-30-cpu-hang-bisection.md`).
- **Reboot first.** On L4T R36.4.4 the Argus camera path leaks one kmalloc-256 object per frame in
  the kernel, about 630 MB a day at 30 fps. Long runs show it as a falling MemAvailable that is
  not agentd's. The E5 sampler records kmalloc-256 so the two can be told apart.
- **The agentd under test.** Write down its configuration. An evaluation drop-in (for example C2's
  open mode) changes what is measured.

## E4

```
python3 benchmarks/runner/e4_coexistence.py run --out benchmarks/results/e4-<date> \
    --workload-bin <aarch64 edgeagent-e4-workload> [--source camera|test] [--seconds 300] [--rounds 3]
```

**Conditions.** Four conditions, in a rotated order each round:

- `alone`: the workload only.
- `agent_idle`: plus agentd, with no tasks. The run counts as invalid if agentd ran a task.
- `unmanaged`: the model server is asked back to back, without agentd.
- `managed`: agentd is asked for an investigation every 60 s.

**Workload and measurements.** `edgeagent-e4-workload` is a fixed GStreamer pipeline (camera 1080p30
NV12 in NVMM, or a test pattern). It measures the interval between frames at the sink. tegrastats
gives RAM, CPU, GPU, temperature and VDD_IN.

**KPI (plan §8.3).** Managed frame rate ≥ 95 % of `alone`. The p95 interval and late frames are
reported alongside.

## E5

```
python3 benchmarks/runner/e5_soak.py start  --out DIR        # sampler on the board
python3 benchmarks/runner/e5_soak.py faults --out DIR --hours 48 --every-min 30
python3 benchmarks/runner/e5_soak.py stop   --out DIR        # and fetch
python3 benchmarks/runner/e5_soak.py analyse DIR
```

**Phases.** 24 h smoke (no faults), then 48 h repeated faults, then the 72 h final soak.

**Recorded.**

- Injected and unexpected restarts are counted separately.
- agentd's RSS, FD and thread trends per hour.
- Event drops, and audit records by kind.
- Forged control requests, which must all be refused.
