# ADR-04: Adaptive model lifecycle

- Status: Accepted. T06 (M4-3, 2026-12-01) implements admission, on-demand start, keep-alive, idle and pressure
  eviction and backoff. T07 (2026-12-02) adds no unload while work is queued, and an adaptive keep-alive that failed
  its evaluation (E3b) and is opt-in; the default is a fixed 60 s. Thermal admission and a keep-alive that reads
  memory headroom remain open.
- Date: 2026-11-30 (decision 2026-11-25; text and evidence S07)

## Context

On a 4 GB unified-memory board the model is the largest single consumer:

- the board idles at 3281 MB MemAvailable (`edgeagentrt-image`, no workload);
- with Qwen2.5-1.5B Q4_K_M loaded in llama-server (`-ngl 99`, `-c 4096`), MemAvailable drops to about 1.8 GB.

That is about 1.5 GB held whether or not a task is running. The primary workload (for example a GStreamer or
DeepStream pipeline, see E4) needs that memory more than an idle model does. On the other hand, loading on every
event costs cold-start latency, and events can come in bursts.

## Decision

agentd's Resource Manager owns the model server's lifecycle:

- **State machine:** UNLOADED → ADMISSION → LOADING → READY ⇄ INFERENCING → EVICTING, with FAILED, BACKOFF and
  RULE_ONLY (plan §5.2).
- **Load (admission).** Load only when all of these hold:
  - memory headroom is enough (MemAvailable/PSI, safety margin calibrated against the primary workload's peak);
  - thermal state is acceptable;
  - there is a pending AI task.
- **Keep or evict.**
  - Keep the model warm for a keep-alive window after a task (initial 60 s).
  - Extend the window while events are dense and resources allow.
  - Evict on idle expiry or memory pressure: cancel inference, stop the server, then **verify** that the process
    exited and that memory came back.
- **Damping.** Use hysteresis and cooldown so the model does not flap between loaded and unloaded.
- **When the model is unavailable,** tasks run on the rule baseline (ADR-05), never block.
- **Server flags (2026-12-01).** Start llama-server with `--cache-ram 0`.
  - The host-RAM prompt cache defaults to 8192 MiB. It grew the server by ~450 MiB over ~40 agent requests and
    bought no latency, because agent prompts carry fresh evidence and are never repeated.
  - Budget the warm server at ~500 MiB RSS (Qwen2.5-1.5B Q4_K_M, `-c 4096`) plus its GPU allocation.

## Alternatives considered

- **Always resident:** best latency and simplest. Holds about 1.5 GB permanently, and is the first thing to cause
  pressure when the primary workload grows.
- **Strictly on-demand** (load per task, unload at once): smallest time-weighted footprint. Pays a cold load on
  every event, and is bad for bursts.
- **Unload through an API only** (for example a slot or KV reset): the process and its CUDA context stay. It does
  not return the memory, so it does not meet the goal.

## Consequences

- agentd must supervise llama-server as a child or a systemd unit, without two supervisors fighting over
  restarts (plan §3.2).
- Every task's latency has a cold or warm component. Reports must split cold-load time from inference time
  (plan §8.3).
- E3 compares resident, on-demand and adaptive on the same trace. The adaptive policy is **not** assumed to win.

## Evidence

- **Memory cost of a resident model:** `docs/platform/environment.md`, idle 3281 MB available. S03/S04 runs: about
  1.80 GB available after loading Qwen3-0.6B Q8_0 or Qwen2.5-1.5B Q4_K_M with `-c 4096`.
- **Page cache can look like a leak.** After llama-server exits, the GGUF file stays in the page cache, so
  MemAvailable reads ~2.8 GB instead of ~3.3 GB. Dropping caches restores 3304 MiB, and nvmap shows no GPU
  clients (`docs/experiments/2026-11-30-s05-cpu-baseline.md`). Eviction checks must therefore look at the process,
  nvmap and anonymous memory, not only at MemAvailable. Keeping the file cached is also what makes a warm reload
  cheaper.
- **Load time and the cold/warm split:** not measured yet. The S06 run used a server started beforehand (warm).
  To do in T06/T07.
- **Prompt cache growth:** `docs/experiments/2026-12-01-e3-cache-ram-and-lazy-worker.md`.
  - The default setting cost −460 MiB MemAvailable over 154 replayed requests; `--cache-ram 0` cost −94 MiB.
  - Latency was the same in both, and 153/154 answers matched.
  - A finite limit (256 MiB) bounds the cache, but freed memory is not returned to the system.
- **E3 comparison (fixed keep-alives):** `docs/experiments/2026-12-01-e3-lifecycle-baselines.md`.
  - A cold start costs about 2.1 s, or 3.1 s with the page cache dropped.
  - On-demand with a keep-alive of 0 saved 67–92 % of the model memory on the sparse trace and 30–45 % on the
    dense one, for about +3.2 s per event. (First reported as 90–97 %; corrected 2026-12-02, the cgroup metric
    undercounts warm restarts.)
  - Fixed windows lose when the event gap is just over them.
- **E3b (adaptive):** `docs/experiments/2026-12-02-e3b-adaptive-lifecycle.md`.
  - No unload while work is queued: burst cold starts 10 → 2, p95 65.5 → 53.8 s, same memory. Kept.
  - Adaptive keep-alive (1.5 × median idle gap): on the held-out trace, less memory than 60 s fixed and fewer
    cold starts than 0 s, but median latency 0.2 s over the pre-registered margin. Not the default.

## Implementation (T06, 2026-12-01)

See `docs/architecture/model-lifecycle.md`.

**How it maps to the decision**
- **Who runs it.** llama-server runs as the systemd unit `edgeagent-llm.service` (user `edgeagent-llm`,
  `Restart=no`). agentd starts and stops it through edgeagent-helper (`start_model` / `stop_model`, ADR-21), so
  there is one supervisor and agentd decides.
- **Admission.** MemAvailable must be at least `need` (1600 MiB, measured) plus a margin (512 MiB). The helper
  repeats its own check (1800 MiB).
- **Keep-alive.** Fixed at 60 s (`--model-keepalive-s N`). Never unloaded while an event is queued (T07).
  `--model-keepalive-adaptive` (T07, opt-in after E3b): from the recent idle gaps (1.5 × median, within
  300 s, else 0), held at the maximum when starts reach half the helper's hourly cap.
- **Eviction.** On idle expiry, on a `memory_pressure` event (before the diagnosis), and at shutdown.
- **Failures.** A failed start or load backs off: 60 s, doubling, up to 10 min. A server that died between
  tasks is cleaned up and started fresh. Throughout, tasks fall back to the rule (`model_unavailable`).

**Measured on the device**
- Cold start (`systemctl start` until `/health` returns 200, page cache dropped): **2.7 s**.
- Footprint: MemAvailable 3356 → 1745 MiB (**−1611 MiB**), and back after stop.
- cgroup `MemoryCurrent`: 1.39 GiB.
- Decode: 20 tok/s on the GPU.
