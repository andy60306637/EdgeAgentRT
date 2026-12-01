# M4-3 (T06): the model server on demand, on the device

Date: 2026-12-01. Board: Jetson Orin Nano 4GB, `edgeagentrt-image`.

**Setup**
- `agentd.service` with the T06 flags: `--worker … --model-managed`.
- `edgeagent-helper.service` with `model_unit`.
- `edgeagent-llm.service` (llama-server, Qwen2.5-1.5B-Instruct Q4_K_M, sha256 `6a1a2eb6…`, installed at
  `/var/lib/edgeagent-llm/models/model.gguf`).
- All installed by hand from the Yocto build of this commit, with production sandboxes.

**Harness:** `benchmarks/runner/m4_e2e.py`, scenarios T1–T4.

**Raw data:** `raw/2026-12-01-m4-model-on-demand/`
- per-scenario reports;
- the agentd model trace: `model_acquire`, `model_unloaded`, worker start and stop.

## The model unit alone (manual, page cache dropped)

| | |
|---|---|
| Cold start (`systemctl start` until `GET /health` returns 200) | **2.7 s** |
| MemAvailable before and with the model | 3356 → 1745 MiB (**−1611 MiB**); back to 3349 MiB after stop |
| cgroup `MemoryCurrent` | 1.39 GiB (`MemoryMax=2200M`) |
| Decode | 20 tok/s on the GPU (GR3D 98 %), as user `edgeagent-llm` inside the sandbox |

The −1611 MiB matches the admission figure (`--model-need-mib 1600`) taken from M3 option C.

## Scenarios (agentd as a daemon, events through the FIFO intake)

All four use an `app_degraded` event for the demo worker (no rule, so the model is needed) while `demo-hog`
burns 2 cores.

| | What | Result |
|---|---|---|
| T1 | Model needed, enough memory | **Started on demand in 3.1 s** (admission at MemAvailable 3250 MiB). Used, then **stopped by the keep-alive**: still active right after the task, `inactive` 70 s later, with trace `model_unloaded why=idle` |
| T2 | Model warm, then a `memory_pressure` event | **Unloaded first** (`unloaded_for_memory_pressure`), before the diagnosis |
| T3 | `demo-hog` holds 1.7 GB, MemAvailable 1332 MiB | **Admission denied**: "MemAvailable 1332 MiB < 1600 MiB model + 512 MiB margin". The model is not started, the worker is not spawned, fallback `model_unavailable`. The rule still names `demo-hog` (RSS ranking) |
| T4 | Model server `SIGKILL`ed between two tasks | The next task found `/health` dead, cleaned up (`stop_model`) and **started it again in 2.0 s** |

**4/4 pass.** In every task the helper was the only path to start or stop the model unit. Recovery ran
after each diagnosis: `demo-hog`'s unit is not in the recovery policy, so `denied`, `not_in_policy`.

## Findings

1. **The lifecycle works inside the sandboxes.**
   - agentd (unprivileged) starts and stops a GPU service through the helper.
   - The model unit, as `edgeagent-llm` with only the `video` group, uses CUDA.
   - A cold start costs about 2–3 s on this board. That is small next to a diagnosis (10–20 s), so a 60 s
     keep-alive loses little when events are sparse.
2. **The model's answer did not survive in any of these tasks.**
   - In T1, T2 and T4 the model's diagnosis was rejected three times (`contradicted_by_evidence`), and the rule's
     answer (`demo-hog`, by CPU) was the final one.
   - The model named the event's own service, the worker, as the culprit while the evidence shows it running:
     "health probe failed …" restated as a fault of the worker.
   - This is the weakness held-out v3 measured (the event's own service as culprit; tool choice driven by the
     symptom wording).
   - It is not a lifecycle problem, and grounding stopped every wrong answer. The prompt work stays on the list.
3. **A synthetic `memory_pressure` event with no real pressure gives a weak rule diagnosis (T2).**
   - After the model was unloaded, the largest non-agent process was the harness's own `python3`, at about
     12 MiB. The rule named it, consistently with the evidence.
   - Recovery skipped it (not in a service unit), so no harm was done.
   - Follow-up: after unloading the model for pressure, re-read MemAvailable and report "pressure relieved by
     unloading the agent's model" when it recovered, instead of blaming the largest small process.

## Not covered

- Thermal admission, adaptive keep-alive and PSI (T07).
- The model file missing, which makes the unit's `ConditionPathExists` skip the start. That leads to a load
  timeout and a backoff, covered by the host test `model.load_timeout` but not run on the device.
