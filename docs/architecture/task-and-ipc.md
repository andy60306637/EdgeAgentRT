# Task, IPC and state ownership (M1 slice, S06)

This describes what is implemented now. It is the single-threaded slice that the thread-per-module runtime
(T01–T03) builds on.

## State ownership

| State | Owner | Notes |
|---|---|---|
| task id, step counter, phase, budget, deadline | `scheduler::TaskRunner` (agentd) | sole writer; the worker only receives a copy |
| evidence ids and tool results | `TaskRunner` | ids are `<task_id>-ev<n>`; a diagnosis may cite only these |
| policy decisions | `policy::checkProposal` (pure function) | the model proposes; policy decides |
| tool execution | `tools::ToolExecutor` (read-only, static registry) | fixed argv for `systemctl`, no shell, per-tool deadline |
| model I/O | ai-worker process | no tools, no system access, one reply per request |

The worker is stateless between requests. Everything it needs comes in the `reasoning_request`: the event,
the phase, the observations and the last rejection.

## Message flow

```
agentd                                         ai-worker (fd 3, socketpair)
  | reasoning_request(step 1, phase=evidence)  ->
  |                                            <- action_proposal(tool, arguments)
  | policy check -> run read-only tool -> evidence task-1-ev1
  | reasoning_request(step 2, phase=evidence_or_diagnosis, observations=[ev1]) ->
  |                                            <- diagnosis(hypotheses citing ev ids) | action_proposal
  | verify evidence ids -> task_report
  | close socket (worker exits on EOF; SIGTERM/SIGKILL after a grace period)
```

The framing and message schemas are in `schemas/ipc/` (`frame.md`, `reasoning_request`, `action_proposal`,
`diagnosis`, `worker_error`). The model's own output format is `schemas/tools/readonly_tool_call.v1` and
`diagnosis_reply.v1`; the worker turns that output into the IPC messages.

## Phases

| Phase | When | The worker may return |
|---|---|---|
| `evidence` | no evidence yet | a tool call only. The grammar drops `no_tool` for monitor events, and agentd rejects it anyway |
| `evidence_or_diagnosis` | some evidence, budget left | one more tool call, or a diagnosis |
| `diagnosis` | `max_tool_calls` reached | a diagnosis only |

## Policy rules (deterministic, in agentd)

1. **Typed validation.** The tool must be in the static registry. Arguments are checked exactly: required keys,
   no extras, integer ranges, enum values and string length. The registry mirrors the tool schema file, and a
   unit test keeps the two in sync.
2. **First-step evidence.** A monitor-raised event cannot end with `no_tool` on step 1. If the first proposal is
   rejected, the rule-baseline evidence tool runs instead (`first_step_default_tool`).
3. **Service binding.** If the event's `resource_id` is an allow-listed service, the `service_id` of
   `get_service_status` is forced to that service. The trace records the model's original value.
4. **No duplicates.** The same tool with the same arguments is rejected.
5. **Diagnosis evidence.** Evidence ids that this task did not produce are dropped. A diagnosis citing no real
   evidence is rejected.
6. **Diagnosis grounding** (`policy/grounding.cpp`). Each hypothesis is checked against the evidence it cites:
   pids, the CPU or memory culprit, CPU numbers and service state.
   - `contradicted` or `unspecific` hypotheses are rejected, and the failing check's text goes back to the
     model.
   - Reports carry `observed_facts` (from evidence, no model) and per-hypothesis `grounding`.

   See `docs/experiments/2026-11-30-diagnosis-grounding.md`.

Rejections are fed back to the model through `last_rejection`. After `max_rejections` (default 2), the task
falls back to rules.

## Degradation (every path ends in a report)

| Situation | Behaviour | `fallback_reason` |
|---|---|---|
| no worker configured, or worker fails to start | rule evidence tool + rule diagnosis | — / `worker_failure` |
| worker crashes, EOF, invalid JSON, oversize frame | rule path | `worker_failure` |
| worker silent past `step_timeout_ms` | rule path; the stuck worker is terminated | `worker_timeout` |
| replies for the wrong (task_id, step) | dropped and counted; times out if no valid reply | `worker_timeout` |
| `worker_error` reply (e.g. model call failed, invalid model output) | rule path | `worker_error` |
| too many rejected proposals or diagnoses (incl. contradicted/unspecific) | rule diagnosis over the evidence gathered so far | `too_many_rejections` |
| task deadline | rule path with whatever evidence exists | `task_deadline` |
| model gives up after collecting evidence (`no_tool` on step > 1) | rule diagnosis | `model_gave_up` |

## Trace (JSONL)

Each record carries `kind`, `task_id`, `correlation_id`, `t_ms` (ms since task start, monotonic) and `mono_ms`
(absolute CLOCK_MONOTONIC). The record kinds are:

| `kind` | Content |
|---|---|
| `task_started` | the event |
| `request` | step, phase, bytes |
| `reply` | step, status, duration, the full reply, stale count |
| `policy` | rule, action, details |
| `tool` | evidence id, tool, arguments, origin, status, data, duration |
| `task_finished` | outcome, source, hypotheses |
| `worker_stopped` | how the worker ended |

The task report (`type: task_report`) repeats the observations and policy notes and adds counters.

## Not in this slice

- **Threads and queue.** Thread-per-module and the bounded event queue (T01).
- **Worker and model lifecycle.** The worker is spawned per task (on demand, plan §3.2). A long-lived worker
  and the model lifecycle come in T06 and T07.
- **Recovery tools.** The action-helper and L2 tools (T05). The slice is read-only end to end.
- **Monitors.** Memory and service monitors (T04). Only the CPU monitor (`agentd --watch-cpu`) exists.
- **Grounding beyond keywords.** Grounding uses English keyword and number checks over the current tools.
  Measuring diagnosis accuracy (F01–F03 ground truth, held-out) is next.
