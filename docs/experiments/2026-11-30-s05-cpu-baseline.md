# 2026-11-30: S05 controlled CPU workload baseline

**Question:** does `edgeagent-snapshot` (core/resource) report CPU usage correctly under a known load, and is
the result reproducible? This is plan §10.1 S05, whose DoD is reproducible JSON evidence.

**Answer:** yes.

- **System busy %:** within 0.5 percentage points of the value expected from the load at every level.
- **Per-process load:** each saturating process reads 100 % of one CPU on average.
- **Reproducibility:** three runs agree within 0.1 pp.

## Setup

| Item | Value |
|---|---|
| Board | Orin Nano 4GB devkit, `edgeagentrt-image`, original PSU, nvpmodel 25W, CPU max 1.728 GHz, 6 CPUs |
| State | idle board (no llama-server, no agentd), ~1 h uptime after earlier experiments |
| Load | k = 0, 1, 2, 4, 6 `yes > /dev/null` processes; each saturates one core |
| Sampling | per level: 2 s settle, then 10 × `edgeagent-snapshot --sample-ms 1000 --top 8`; 3 s cool-down between levels |
| Repeats | 3 runs → 150 samples |
| Scripts | `benchmarks/scenarios/s05_cpu_baseline.sh` (on device), `benchmarks/runner/s05_cpu_baseline_report.py` (checks and table) |
| Raw data | `docs/experiments/raw/2026-11-30-s05-cpu-baseline/` (`results.jsonl` holds full system_snapshot v1 per sample, plus env and summary) |

## Results

| `yes` procs | samples | busy % mean (min–max) | expected % | error pp | run spread pp | `yes` % of one core, mean (min–max) | PSI cpu some avg10 |
|---|---|---|---|---|---|---|---|
| 0 | 30 | 0.45 (0.00–3.15) | 0.45 (idle) | +0.00 | 0.05 | — | 0.03 |
| 1 | 30 | 16.96 (16.50–18.60) | 17.12 | −0.16 | 0.09 | 100.0 (99.0–101.0) | 0.00 |
| 2 | 30 | 33.59 (33.28–35.06) | 33.78 | −0.19 | 0.02 | 100.0 (98.5–102.0) | 0.00 |
| 4 | 30 | 66.96 (66.67–68.60) | 67.12 | −0.15 | 0.04 | 100.1 (98.5–101.7) | 0.00 |
| 6 | 30 | 100.00 (100.00–100.00) | 100.00 | +0.00 | 0.00 | 99.5 (96.5–100.8) | 0.09 |

How "expected" is computed:

- k = 0: the measured idle level.
- k > 0: idle + k/6 × 100, capped at 100.

Every snapshot section reported status `ok`, and exactly k `yes` processes appeared in the top list at every load.

## Notes

- **The per-process tolerance was revised after the first evaluation, and this is disclosed here.**
  - The first report used 90–101 % of one core and flagged maxima of 102.0 % (k = 2) and 101.7 % (k = 4).
  - That bound ignored measurement granularity. With USER_HZ = 100 and a 1 s window, one tick is about 1 % of a
    CPU. In addition, the per-process `stat` files are read a few milliseconds apart from `/proc/stat`.
  - The bound is now 90–103 %, with this rationale in the report script. The raw maxima above are unchanged.
- **The system-wide figure is tighter than the per-process one,** because both of its samples come from the same
  `/proc/stat` read.
- **PSI cpu stays at about 0 even at 6/6 load.** `some` measures runnable tasks waiting for a CPU, and with k ≤ 6
  every burner has its own core. PSI is therefore not a load indicator here; it would show contention with more
  runnable tasks than CPUs.
- **MemAvailable in these runs was ~2800 MiB, not the 3281 MiB idle baseline.** This is page cache, not a leak:
  - after the S04/S06 runs, the GGUF model files (~1.7 GB) were still cached;
  - after `sync; echo 3 > /proc/sys/vm/drop_caches`, MemAvailable returned to 3304 MiB;
  - nvmap reported no remaining GPU clients.

  Memory baselines must therefore record the cache state, or drop caches first. Model-eviction checks (ADR-04)
  must not mistake a cached model file for leaked memory.

## Consequences

- **The collector is fit for purpose** as the evidence source for `get_system_snapshot`, `get_process_stats` and the
  `--watch-cpu` monitor. The S06 rule diagnosis ("'yes' uses 99.7 % of one CPU") rests on these numbers.
- **The scripts are reusable** for regression checks after collector changes, and for the E4 coexistence
  baseline.
