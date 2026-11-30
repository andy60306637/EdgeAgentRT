# 2026-11-30 — Board hang under llama.cpp CPU load (25W mode) — bisection

**Status:** mitigated with a CPU frequency cap (`edgeagentrt-cpufreq-cap`). The root cause is unconfirmed
(module silicon versus BSP V/F table). A soak test on `edgeagentrt-image` is still pending.

## Setup

- Board: Jetson Orin Nano 4GB (p3767-0004) on the p3768 devkit ("Super" DTB), NVMe rootfs.
- Image: old `visionrt-demo-image` (L4T R36.4.4, same BSP commits as `edgeagentrt-image`).
- nvpmodel 25W (mode 1): CPU max 1.728 GHz, GPU max 1020 MHz, EMC max 3199 MHz.
- `camera-kiosk` (nvarguscamerasrc → display, GStreamer) was running during every run.
- llama.cpp b12843 (`918fe468db`), CUDA sm_87, binaries copied from the `edgeagentrt-image` build.
  They were run from `/root/llm-eval` with `LD_LIBRARY_PATH`.
- Model: Qwen3-0.6B-Q8_0.gguf (Qwen official, sha256 `9465e63a…bb031`, Apache-2.0).
- Telemetry:
  - `powerlog.sh` reads INA3221 VDD_IN, VDD_CPU_GPU_CV and VDD_SOC, plus thermal zones,
    GPU load, cpu0 frequency and MemAvailable.
  - It samples at about 5.7 Hz (1 Hz in stage 1), mirrored live to the host over ssh.
  - tegrastats runs at 1 Hz.

## Symptom

During llama-bench the board stops answering ping/ARP within seconds and never recovers by itself.
After the devkit RESET button, the state was:

- `/sys/devices/platform/bus@0/c360000.pmc/reset_reason` = `BPMPWDT`, which is the same for every hang.
- pstore is empty.
- The journal and `/var/log` are volatile, so the telemetry mirror is the only evidence.

## Runs

| Run | Load | CPU max | Duration before outcome | VDD_IN (peak / at hang) | CPU_GPU_CV rail | Tj max | GPU load | Result |
|---|---|---|---|---|---|---|---|---|
| first try | `-ngl 0` then `-ngl 99`, `-t 6 -p 256 -n 64 -r 3` | 1.728 GHz | unknown (output buffered) | — | — | — | — | **hang** |
| A | `-ngl 0 -t 2 -p 32 -n 16` | 1.728 GHz | ~3 s, finished | 8.9 W | — | 47 °C | — | pass |
| B | `-ngl 99 -t 2 -p 32 -n 16` | 1.728 GHz | ~2 s, finished | — | — | 47 °C | — | pass |
| C | `-ngl 0 -t 6 -p 32 -n 16` | 1.728 GHz | ~2.4 s, finished | — | — | 47 °C | — | pass |
| D | `-ngl 0 -t 6 -p 256 -n 64 -r 3` (CUDA backend still used for the pp batch) | 1.728 GHz | ~2.5 s | 6.9 W | 1.6 W | 48 °C | up to 89 % | **hang** |
| F | same as D with `CUDA_VISIBLE_DEVICES=` (pure CPU) | 1.728 GHz | ~5.5 s at full load | 10.4 W | 5.7 W | 50 °C | 0 % | **hang** |
| I | 6× `yes > /dev/null`, 60 s | 1.728 GHz | 60 s, finished | 9.7 W | 5.2 W | 52 °C | 0 % | pass |
| H | same as F, `scaling_max_freq=1497600` | 1.4976 GHz | ~15 s, finished | **11.0 W** | 4.4 W | 53 °C | 0 % | pass |

Raw logs are in `docs/experiments/raw/2026-11-30-cpu-hang/`:

- Host mirrors.
- Per-run board `power.log` files.
- The `bench*.sh`, `stress-yes.sh` and `powerlog.sh` scripts.

## Findings

1. **Not thermal.** Tj stayed below 53 °C in every run.
2. **Not memory.** MemAvailable stayed at 1.9 GB or more, and there is no OOM.
3. **The GPU is not required.** F hangs with CUDA disabled.
4. **Total input power is not the trigger.** H passes at 11.0 W, above F's 10.4 W at hang.
5. **The trigger needs both conditions:**
   - SIMD-heavy sustained CPU load (llama.cpp Q8_0 matmul, NEON/dotprod) on all 6 cores;
   - the CPU running at the 25W top bin of 1.728 GHz.

   A generic integer load (`yes`) at the same frequency is stable.

   This is consistent with insufficient voltage margin, or a regulator transient, on the CPU rail at that bin.
   It cannot be told apart from a module-specific weakness without another module or BSP.

## Mitigation

`edgeagentrt-cpufreq-cap.service` (meta-edgeagentrt) runs after `nvpmodel.service`. It writes
`CPU_MAX_KHZ` (default 1497600 = the 10W mode CPU limit) to every cpufreq policy. GPU and EMC keep
their 25W limits, so GPU inference is unaffected. Running `nvpmodel -m <mode>` later resets the cap,
so restart the service after it.

Cost: CPU-only llama.cpp at 1.4976 GHz gives pp256 ≈ 158 t/s and tg64 ≈ 31 t/s (Qwen3-0.6B Q8_0, `-t 6`).

## Open items

- **Soak on `edgeagentrt-image` with the cap.** Run the following, each repeated:
  - CPU-only llama-bench;
  - full GPU offload with `-p 256`, which was never run at 25W;
  - Qwen2.5-1.5B-Instruct Q4_K_M.
- **Optional:** find the highest stable CPU bin (1.5744, 1.6512 GHz).
- **Implications for benchmarks:** F01 CPU-runaway injection, the S05 CPU baseline and E4 must all run
  with the cap. Report the cap as part of the platform configuration.
