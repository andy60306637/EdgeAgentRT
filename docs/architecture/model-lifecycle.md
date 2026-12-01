# Model lifecycle: the model server on demand (M4-3, T06; ADR-04)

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

scheduler loop, every second: idle >= keep-alive (60 s) → stop_model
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
    `--model-keepalive-s`, `--model-load-timeout-s`.
  - It uses its own helper client without the task's cancel token, so a shutdown can still stop the model.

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

## Not in T06 (T07)

- An adaptive keep-alive (from event density).
- Thermal admission.
- PSI-based pressure.
- Cancelling an in-flight inference on the server side.
