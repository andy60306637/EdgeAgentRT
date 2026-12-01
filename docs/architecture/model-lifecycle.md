# Model lifecycle: the model server on demand (M4-3, T06; T07; ADR-04)

The model is the largest consumer on the board, about 1.6 GB of a 3.6 GB system. It runs only while
a task needs it.

```
task needs the model (the rule cannot explain the event)
   │  first model exchange → SpawningChannel pre-start hook → ModelLifecycle::acquire
   ▼
 READY?        yes → GET /health 200? → reuse
                     no → the server died: stop_model (cleanup), continue below
 BACKOFF?      yes → refuse: "backoff" → the rule answers (fallback model_unavailable)
 admission     MemAvailable >= need (1600) + margin (512) MiB? no → refuse: "admission_denied"
 start         helper start_model (the helper checks MemAvailable >= 1800 itself; unit fixed in its config)
 load          poll GET /health on 127.0.0.1:8080 until 200 or the load timeout (90 s)
               timeout → stop_model, backoff (60 s, doubling to 10 min)
   ▼
 READY → worker spawned → exchanges → task ends → release (keep-alive starts)

scheduler loop, every second: no event waiting and idle >= keep-alive → stop_model
   (never while an event is queued: the next task would only start it again)
memory_pressure event: stop_model before the diagnosis (the agent gives its own memory back first)
shutdown: stop_model
```

## Pieces

- **`edgeagent-llm.service`.** llama-server with `--cache-ram 0`.
  - User `edgeagent-llm`, in group `video` for the GPU nodes.
  - Sandboxed; `Restart=no` (agentd decides); `MemoryMax=2200M`.
  - Not enabled at boot.
  - The model file is not in the image (size, licence). Install it as
    `/var/lib/edgeagent-llm/models/model.gguf`, owned by `edgeagent-llm`, mode 0640. Record its sha256; the
    1.5B Q4_K_M used in the evaluations is `6a1a2eb6…`.
- **edgeagent-helper `start_model` / `stop_model`** (ADR-21).
  - The request names no unit; the helper's config names it (`model_unit`).
  - Start: refused below `model_min_available_mib`, and capped at `model_starts_per_hour`.
  - Stop: always allowed, since it only gives resources back.
  - The model unit can never be a `restart_service` target.
- **agentd `ModelLifecycle`** (`core/runtime/model_lifecycle.*`).
  - Flags: `--model-managed`, `--model-port`, `--model-need-mib`, `--model-margin-mib`,
    `--model-load-timeout-s`, and the keep-alive flags below.
  - It uses its own helper client without the task's cancel token, so a shutdown can still stop the model.

## Keep-alive (T07)

**Fixed 60 s, the default** (`--model-keepalive-s N` to change it). In every mode the model is
never unloaded for idleness while an event is queued (E3: D0 restarted it between queued tasks;
E3b: 2 cold starts instead of 10 on the burst trace).

**Adaptive, opt-in (`--model-keepalive-adaptive`).** It was the default until E3b, where it failed
its held-out test by 0.2 s of median latency. Queued tasks fill the gap history with ~3 s gaps, and
the window then drops below the next real gap. It is kept for experiments.
- Idle gaps are measured from a task's release of the model to the next task's acquire. The last
  5 are kept. Queued work gives a short gap: the next task's evidence collection before its first
  model exchange, about 3 s.
- The window is 1.5 × their median, if that is at most `--model-keepalive-max-s` (300).
  - Beyond that, the next task is too far away to be worth the memory, so the window is
    `--model-keepalive-min-s` (0).
  - With no gap known yet, it is also the minimum.
- Once starts in the last hour reach half of `--model-starts-per-hour` (30, the helper's cap), the
  window is the maximum. It stays there until those starts age out, so the helper's cap is never
  what stops the model.

**Why.** E3 (`docs/experiments/2026-12-01-e3-lifecycle-baselines.md`):
- a cold start costs about 2.1 s;
- a fixed window just under the event gap pays both memory and cold starts;
- D0 restarted the model between queued tasks.

**Evaluation:** `docs/experiments/2026-12-02-e3b-adaptive-lifecycle.md`. It also found that the
unit's cgroup `memory.current` reads only ~230 MiB for a start with the GGUF already cached;
compare memory with time loaded and MemAvailable instead (`benchmarks/runner/e3_memcost.py`).

**Trace.** `model_unloaded` carries `why`, `policy`, `keepalive_ms` and `idle_ms`. `report.model`
carries `idle_gap_ms` when a previous task used the model.

## Report

`report.model` contains:
- `action`: one of
  - `started`, `reused`, `adopted` (it was already running);
  - `admission_denied`, `backoff`, `start_failed`, `load_timeout`, `cancelled`;
  - `unloaded_for_memory_pressure`;
- `ms`;
- `mem_available_mib`;
- `helper` (the helper's reply).

The trace adds `model_acquire`, `model_unloaded`, `model_backoff` and `model_unhealthy`. A task that never
reaches the model has no `model` section: the rule-authoritative P0 events never start it.

## Not done yet

- A keep-alive that also reads memory headroom (E4).
- Thermal admission.
- PSI-based pressure.
- Cancelling an in-flight inference on the server side.
