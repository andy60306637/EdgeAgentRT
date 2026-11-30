# 2026-11-30: board hang under llama.cpp CPU load in 25W mode (bisection and root cause)

**Status: resolved. Root cause: a non-original power supply.** Every hang below happened while the board ran
from a power adapter that belongs to a different SoC board. With the original Orin Nano Super devkit supply,
the hang did not reproduce:

- the same tests passed at 1.728 GHz;
- a 7.5 min mixed CPU/GPU soak also passed (see "Re-test with the original PSU").

The interim conclusion, "a V/F margin problem of the module or BSP at the 1.728 GHz bin", was **wrong**.
The bisection is kept as a record of how the symptom looked and how the wrong hypothesis was ruled out.

`edgeagentrt-cpufreq-cap` stays in the image but is **off by default**. Use it only as a fallback when the
board must run from a weaker supply.

## Setup (bisection runs A–I)

- **Board:** Jetson Orin Nano 4GB (p3767-0004) on the p3768 devkit ("Super" DTB), NVMe rootfs.
- **Power: a non-original adapter** (from another SoC board). This was not known during the bisection.
- **Image:** old `visionrt-demo-image` (L4T R36.4.4, same BSP commits as `edgeagentrt-image`).
- **Power mode:** nvpmodel 25W (mode 1), with CPU max 1.728 GHz, GPU max 1020 MHz and EMC max 3199 MHz.
- **Background workload:** `camera-kiosk` (nvarguscamerasrc → display, GStreamer) was running during every run.
- **llama.cpp:** b12843 (`918fe468db`), CUDA sm_87. The binaries were copied from the
  `edgeagentrt-image` build and run from `/root/llm-eval` with `LD_LIBRARY_PATH`.
- **Model:** Qwen3-0.6B-Q8_0.gguf (Qwen official, sha256 `9465e63a…bb031`, Apache-2.0).
- **Telemetry:**
  - `powerlog.sh` records INA3221 VDD_IN, VDD_CPU_GPU_CV and VDD_SOC, the thermal zones, GPU load,
    cpu0 frequency and MemAvailable.
  - It sampled at about 5.7 Hz (1 Hz in stage 1) and was mirrored live to the host over ssh.
  - tegrastats ran alongside at 1 Hz.

## Symptom

During llama-bench, the board stopped answering ping/ARP within seconds and never recovered on its own.
After the devkit RESET button:

- `/sys/devices/platform/bus@0/c360000.pmc/reset_reason` read `BPMPWDT` after every hang.
- pstore was empty.
- The journal and `/var/log` are volatile, so the telemetry mirror was the only evidence.

## Runs (non-original PSU)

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

Raw logs: `docs/experiments/raw/2026-11-30-cpu-hang/`. They include the host mirrors, the per-run board
`power.log` files, and the `bench*.sh`, `stress-yes.sh` and `powerlog.sh` scripts.

### What the bisection established, and where it went wrong

These conclusions held:

1. **Not thermal.** Tj stayed below 53 °C.
2. **Not memory.** MemAvailable stayed at 1.9 GB or more, with no OOM.
3. **The GPU is not required.** F hung with CUDA disabled.
4. **The trigger was sustained SIMD-heavy CPU load at 1.728 GHz.** A generic integer load (`yes`) at the
   same frequency was stable, and the same llama.cpp load at 1.4976 GHz was stable.

The interim attribution of this to a module or BSP voltage-margin issue was wrong:

- **The supply was never checked.** It was not verified before the bisection.
- **Averaged telemetry cannot show supply droop.** INA3221 samples at about 5 Hz, so microsecond load-step
  droop or adapter protection trips are invisible in it. Run H passing at a higher average power (11.0 W)
  than F failing (10.4 W) is therefore not evidence against the supply.
- **The cap only masked the problem.** Lower frequency means less current and a smaller di/dt on the CPU
  rail, which a marginal adapter can survive. Run H therefore passed for the wrong reason.

The same adapter is also the likely reason force-recovery (FC REC jumper) did not work earlier that evening;
it worked immediately with the original supply.

## Re-test with the original PSU

The re-test used:

- **Power:** the original Orin Nano Super devkit power supply.
- **Image:** `edgeagentrt-image` (flashed 2026-11-30), with the cap lifted to 1728000 through sysfs.
- **Power mode:** nvpmodel 25W.
- **Background workload:** none (no camera pipeline in this image).

| Run | Load | Result |
|---|---|---|
| F | `CUDA_VISIBLE_DEVICES=`, `-ngl 0 -t 6 -p 256 -n 64 -r 3` | pass (pp256 177 t/s, tg64 33 t/s) |
| D | CUDA on, `-ngl 0 -t 6 -p 256 -n 64 -r 3` | pass |
| Soak (2 rounds × 5) | Qwen3-0.6B CPU-only / full GPU / CUDA+CPU, and Qwen2.5-1.5B full GPU / CPU-only, each `-p 512 -n 128` | 10/10 pass |

Over the re-test:

- **Time:** about 449 s, including about 267 s of heavy load at 1.728 GHz.
- **Power:** peak VDD_IN 14.0 W, which is higher than any failing run.
- **Temperature:** max Tj 60.5 °C.
- **Memory:** MemAvailable never fell below 1536 MiB.

Raw logs: `docs/experiments/raw/2026-11-30-psu-retest/`.

llama-bench results (b12843, 25W, CPU 1.728 GHz, `-t 6`), in tokens/s:

| Model | Mode | pp512 | tg128 |
|---|---|---|---|
| Qwen3-0.6B Q8_0 | CPU only | 156 | 32–33 |
| Qwen3-0.6B Q8_0 | full GPU (`-ngl 99`) | 2344–2365 | 56.7 |
| Qwen3-0.6B Q8_0 | `-ngl 0`, CUDA on | ~1155 (±250) | 29–31 |
| Qwen2.5-1.5B-Instruct Q4_K_M | full GPU (`-ngl 99`) | 976 | 25.1 |
| Qwen2.5-1.5B-Instruct Q4_K_M | CPU only | 72–73 | 17.5–17.9 |

These are first S03 data points, not a controlled benchmark. Missing pieces:

- a fixed power-mode or thermal preconditioning protocol;
- per-run memory/PSS accounting;
- the prompt formats the agent will actually use.

## Consequences

- **Use the original devkit power supply** for all EdgeAgentRT measurements. Record the supply in every
  benchmark environment capture (plan §8.4).
- **`edgeagentrt-cpufreq-cap.service` is a no-op by default** (`CPU_MAX_KHZ=off`). Set a value in
  `/etc/default/edgeagentrt-cpufreq-cap` only as a weak-supply fallback, and report it if used.
- **Lesson for the methodology:**
  - Check the supply and cabling before attributing hangs to silicon or BSP.
  - Treat "the mitigation works" as weak evidence for a root cause.
