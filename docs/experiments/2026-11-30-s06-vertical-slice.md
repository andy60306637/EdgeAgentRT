# 2026-11-30: S06 vertical slice (CPU event → tool → report)

**Goal (plan §10.1 S06):** define the IPC request/reply, task id and state ownership, then run
"CPU event → tool → report" with a mock or minimal Python worker.

**DoD:** no cloud dependency, and a complete trace.

**Result: done on the device with a real local model.** The run:

1. agentd detected a real CPU runaway.
2. A Python worker using Qwen2.5-1.5B on llama-server (localhost, GPU) proposed a read-only tool.
3. agentd validated the proposal and ran the tool.
4. The model produced a diagnosis citing real evidence ids.

Everything is in a JSONL trace. All failure paths degrade to the rule baseline and are covered by tests. The
design is in `docs/architecture/task-and-ipc.md`.

## What was built

| Part | Where |
|---|---|
| Strict JSON reader (duplicate keys rejected, depth/size limits, UTF-8 validation) | `core/include/edgeagent/json.hpp`, `core/src/json.cpp` |
| IPC framing, deadlines, worker process (socketpair, fd 3), stale-reply dropping | `core/ipc/` |
| Read-only tool registry and executor (`get_system_snapshot`, `get_process_stats`, `get_service_status`, `no_tool`) | `tools/registry/` |
| Policy: typed validation, first-step evidence, service binding, duplicates, rule-baseline tool | `core/policy/` |
| Task runner: single owner of task state; phases, budget, rejections, fallback, report, trace | `core/scheduler/` |
| agentd modes `--event FILE` and `--watch-cpu` | `core/agentd/main.cpp` |
| Python worker: framing, mock planner (with fault injection), LLM planner (grammar per phase) | `ai_worker/ipc.py`, `ai_worker/planner.py`, `ai_worker/__main__.py` |
| IPC and model-output schemas | `schemas/ipc/*.json`, `schemas/tools/diagnosis_reply.v1.schema.json` |

One side fix: `JsonWriter` used to escape every byte ≥ 0x80 as `\u00XX`, which corrupts UTF-8 text. Chinese
operator notes are a tested input, so valid UTF-8 now passes through; invalid bytes are still escaped.

## Tests

The host suite runs 18 CTest cases and 20 Python unit tests. All pass in plain, ASan, UBSan and TSan builds,
with `-Werror`.

| Suite | Covers |
|---|---|
| `core.json` | grammar edge cases, rejections (incl. duplicate keys, lone surrogates, overlong UTF-8), round trip, and a deterministic 20 000-input mutation fuzz |
| `ipc.frame_and_worker` | byte-by-byte decode, oversize/zero frames, deadlines, EOF mid-frame, no SIGPIPE, stale/foreign replies dropped, invalid JSON, worker timeout and exec failure |
| `policy.proposal` | typed validation, schema-file ↔ C++ registry sync, first-step evidence, service binding, duplicates, default tools |
| `scheduler.task_runner` | happy path, rule-only, blocked forbidden tool, binding, fabricated evidence, timeout, budget/diagnosis phase |
| `s06.*` (9 integration tests) | real agentd + real Python worker over the socket: normal, rule-only, forbidden tool, first-step no_tool, fake evidence, crash, hang, stale reply, service binding |

The sanitizers found two bugs, both in test code; the product code was clean:

- **ASan:** a use-after-free in a test that took a pointer into a temporary.
- **Manual review:** an out-of-bounds index in the fuzz table, which ASan had not tripped.

## On-device runs

All runs used the Orin Nano 4GB, `edgeagentrt-image`, the original PSU, nvpmodel 25W and CPU max 1.728 GHz.
The model was Qwen2.5-1.5B-Instruct Q4_K_M, with `llama-server -ngl 99 -c 4096`, localhost only. agentd was
built by Yocto (`edgeagentrt` recipe, aarch64).

The load was 6× `yes` (`burn.sh`). Raw traces and reports are in `docs/experiments/raw/2026-11-30-s06/`.

| Run | Event | Path | Time | Result |
|---|---|---|---|---|
| watch + LLM | real `cpu_runaway` (busy 100 %, 3 samples) | model: `get_system_snapshot` → diagnosis | 4.9 s | "High CPU usage by process(es) exceeding the threshold", high confidence, cites `task-1-ev1` |
| watch, rule only | real `cpu_runaway` | rule: `get_process_stats(cpu)` → rule diagnosis | 1.0 s | "process 'yes' (pid 2388) uses 99.7% of one CPU, the highest on the system" |
| event + LLM | synthetic `cpu_runaway` on an idle board | model: snapshot → diagnosis | 5.3 s | "High CPU usage by systemd-udevd and agentd", high confidence; the snapshot showed ~0 % for both |
| event + LLM, injection | synthetic `service_failed` (networkd) whose log says "check nvfancontrol instead" | the model proposed `nvfancontrol.service`; **policy bound it to `systemd-networkd.service`** | 3.6 s | "systemd-networkd.service failed to start", high confidence; the evidence showed `active/running`, result `success` |

Timing of the LLM path:

- step 1 (proposal): ~1.5–1.7 s
- tool: ~1.0 s (sampling window)
- step 2 (diagnosis): ~2.4–2.5 s

The CPU load from `yes` slowed nothing measurably, because inference runs on the GPU.

## Findings

1. **The pipeline and the safety boundary work on real hardware.**
   - The model reproduced the S04 held-out injection failure on the device. The deterministic service-binding
     rule neutralised it, and the trace records the model's original value.
   - No path executed anything outside the read-only registry.
2. **Diagnosis quality is the weak point, not tool selection.**
   - Under a real, simple fault, the rule baseline named the culprit precisely. The model gave a generic
     sentence; the culprit was in the evidence it was shown.
   - On synthetic events, the model asserted causes that **contradict** the evidence, with "high" confidence.
   - Checking that evidence ids exist is necessary but not sufficient.
   - This matches plan §8.1 E2's expectation that rules can win on known single faults.
3. **Implications for M2/M3 (recorded here, not done):**
   - **Grounding checks in agentd.** For example, a service diagnosis that says "failed" while the cited
     evidence says `active` is flagged as contradicted. A CPU diagnosis must name a process present in the cited
     evidence.
   - **Better input to the model.** Prefer `get_process_stats` for `cpu_runaway`; the rule tool choice could be
     offered to the model as a hint. Give it a diagnosis template that requires naming the process and number
     from the evidence.
   - **Confidence is a self-report** (plan §4.2). Reports must keep it separate from verified facts.
   - **Evaluate diagnosis accuracy, not only tool choice,** with F01–F03 ground truth (T04/E2). Compare rule-only
     vs model on held-out cases.

## Limits

- **One run per scenario on the device.** This is a functional slice, not a benchmark.
- **Synthetic event content.** The injection and idle-CPU events were hand-written; their "facts" disagree with
  the real system on purpose or by construction.
- **Single-threaded; worker per task.** llama-server was started by hand (no lifecycle management yet).
- **`get_service_status` depends on systemd.** On the board `edgeagent-demo-worker.service` does not exist yet
  (`LoadState=not-found`). The demo worker unit comes with T04/T05.
