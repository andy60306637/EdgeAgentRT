# ADR-09: Jetson-specific (Orin Nano 4GB); no multi-SoC HAL

- Status: Accepted
- Date: 2026-11-30 (decision 2026-11-25; text and evidence S07)

## Context

The research question is about one resource-constrained board: 4 GB of unified memory shared by CPU and GPU, a
specific BSP, and specific telemetry. A portable abstraction layer would cost design and test time that the
schedule (ADR-15/16) does not have, and would invite claims the project cannot verify. Several measurements only
exist on Jetson:

- INA3221 power rails;
- Tegra thermal zones;
- BPMP reset reasons;
- tegrastats;
- CUDA on unified memory.

## Decision

- **One platform:** Jetson Orin Nano 4GB (p3767-0004) on the p3768 devkit, L4T R36.4.4 via OE4T (ADR-20).
- **Jetson-specific code is allowed and kept separate**, for example `platform/jetson/` and Jetson tools such as
  `get_jetson_metrics`. Platform-neutral sources (procfs, PSI, systemd) remain the default where they exist.
- **No multi-SoC HAL.** Portability is not a goal for v1.0. Results are reported for this board only.

## Alternatives considered

- **A generic HAL, with Jetson as the first backend:** this looks good on paper but doubles the interface and test
  work, and portability would stay unproven with one backend.
- **x86 host as a second target:** useful for development, and is already used for unit tests and sanitizers. It
  is not a deployment target, and benchmark results do not transfer.

## Consequences

- **Host CI covers logic only.** Platform behaviour is measured on the board, and each experiment records the
  environment (`docs/platform/environment.md`, `tools/platform/s01-inventory.sh`).
- **Platform quirks are first-class findings**, documented with evidence:
  - The power-supply–induced hard hang under load (`BPMPWDT`). The fix is the original PSU; the optional CPU cap
    is kept as a fallback.
  - The volatile journal, and pstore RAM not loaded: a hard hang leaves no on-device evidence.
  - BusyBox userland, and the missing `systemd-analyze` and `getent`.
- **Model choice and memory budgets are tuned to this board's** ~3.3 GB idle MemAvailable, and the conclusions do
  not generalise.

## Evidence

- **Platform manifest:** `docs/platform/environment.md` and the S01 raw inventories (2026-11-29 old image,
  2026-11-30 `edgeagentrt-image`).
- **The hang investigation needed Jetson-specific telemetry** (INA3221, thermal zones, BPMP reset reason):
  `docs/experiments/2026-11-30-cpu-hang-bisection.md`.
- **CUDA on unified memory measured on the board:** llama.cpp sm_87, Qwen2.5-1.5B with full offload, about 1.8 GB
  MemAvailable left.
