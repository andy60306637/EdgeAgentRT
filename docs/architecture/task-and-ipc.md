# Task, IPC, state ownership and the daemon runtime (M1 slice S06, M2, M3)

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
| `evidence` | no evidence yet, or (M3) right after `investigation_required` or a rejected answer while investigating | a tool call only. The grammar drops `no_tool` for monitor events, and agentd rejects it anyway |
| `evidence_or_diagnosis` | some evidence, budget left | one more tool call, or a diagnosis |
| `diagnosis` | `max_tool_calls` (6) reached, or the fixed workflow (default) | a diagnosis only |

## Policy rules (deterministic, in agentd)

1. **Typed validation.** The tool must be in the static registry. Arguments are checked exactly: required keys,
   no extras, integer ranges, enum values and string length. The registry mirrors the tool schema file, and a
   unit test keeps the two in sync.
2. **First-step evidence.** A monitor-raised event cannot end with `no_tool` on step 1. If the first proposal is
   rejected, the rule-baseline evidence tool runs instead (`first_step_default_tool`).
3. **Service binding.** If the event's `resource_id` is an allow-listed service, the `service_id` of every
   service query (status, dependencies, logs) is forced to that service until its status has been read. The
   trace records the model's original value. After that, other allow-listed units may be read
   (`related_service_query`, M3): a failed dependency is often the real cause, and reading a unit's state is
   harmless. What a diagnosis may then *claim* about such a unit is grounding's job (rule 6).
4. **No duplicates.** The same tool with the same arguments is rejected.
5. **Diagnosis evidence.** Evidence ids that this task did not produce are dropped. A diagnosis citing no real
   evidence is rejected.
6. **Diagnosis grounding** (`policy/grounding.cpp`). Each hypothesis is checked against the evidence it cites:
   pids, the CPU or memory culprit, CPU numbers and service state.
   - `contradicted` or `unspecific` hypotheses are rejected, and the failing check's text goes back to the
     model.
   - v3 (M3): the agent's own processes (llama-server, agentd) may not be the subject of a cause while another
     process is in the evidence; every unit a cause names needs its state in cited `get_service_status` or
     `get_service_dependencies` evidence (else `unsupported`; log lines never count); blaming a unit the
     evidence shows active is `contradicted`. A confident (`medium`/`high`) answer that no check can confirm
     is rejected as `unverifiable_diagnosis`.
   - v4 (M3 follow-up): every hypothesis carries a structured `culprit` `{kind: process|service|none, id}`
     (diagnosis reply schema v2; rule hypotheses too), checked exactly:
     - a process must be in the cited evidence and dominate the CPU (>= 50 % of a core) or be the largest
       non-agent RSS of an RSS ranking (appearing by pid is not support);
     - a service must be failed in cited structured evidence, and is not the root cause while the task's evidence
       shows another unit failed (the symptom-only and inverted-direction answers of held-out v1);
     - `none` is unspecific while a dominant process or a failed unit is in the evidence.
     With a culprit, keyword guesses at the sentence's subject are skipped; numbers and unit-state claims in the
     sentence are still checked. agentd adds uncited evidence ids that hold the culprit's state
     (`citation_completed`) before grounding.
   - Rendered cause (M3 A'): once a model hypothesis with a culprit is accepted, the report's `cause` is
     written by agentd from the culprit and the evidence that holds it (`cause_rendered`). Examples: "root cause:
     service B is failed/failed (result ..., exit status n); affected: service A is ...", or "root cause: process
     'x' (pid n) uses c% of one CPU, the highest on the system". The model's sentence is kept as
     `model_rationale`. In M3 option C both model sizes got the field and their sentence inconsistent, and only
     the field is checked. The worker prompt defines the culprit by role, shows no example answers, and is
     linted in the unit tests: no quoted phrases, no example values, no causal connectives.
   - Culprit candidates (E2 v4): in the diagnosis phase, agentd sends `context.culprit_candidates`, the
     culprits the task's evidence can support (`policy::culpritCandidates`). These are failed or inactive
     services, a process outside the agent at >= 50 % of a core, the largest one in an RSS ranking if it holds
     >= 200 MiB, and `none`. The worker's grammar allows only those, and a culprit grounding rejected is not
     offered again. Grounding still checks the pick. Held-out v4: rejections 1.59 -> 0.07 per task, rule
     fallbacks 14 -> 0, F08-F11 32/32 (`docs/experiments/2026-12-02-e2-v4-culprit-candidates.md`).
     `--no-culprit-candidates` restores the free culprit id.
   - Candidate order (E2 v5, opt-in `--culprit-pick order`): agentd picks from the same candidates by a fixed
     order per event type (`policy::pickCandidate`), with no worker exchange. The pick goes through the same
     checks as a model answer; `diagnosis_source` is `candidate_order`. Evaluated against the model in
     `docs/experiments/2026-12-02-e2-v5-candidate-order.md`.
   - Reports carry `observed_facts` (from evidence, no model) and per-hypothesis `grounding`.

   See `docs/experiments/2026-11-30-diagnosis-grounding.md`.

7. **Rule authority (M3).** For a known event, agentd runs the rule's evidence plan first (status and
   declared dependencies for `service_failed`). If the rule explains the event (`RuleAssessment.complete`:
   a process ranking for CPU/memory events; a failed dependency, a signal/core-dump/watchdog/oom-kill/timeout
   result, or an active unit for services), its diagnosis is final and no worker is started
   (`rule_authoritative`). `--no-rule-authoritative` asks the model anyway (ablation).
8. **Investigation protocol (M3).** When the rule cannot explain the event (a bare exit-code failure) or there
   is no rule for the event type, the request carries `open_question`, and:
   - a diagnosis must cite evidence the model itself requested (`investigation_required`);
   - units that the model's log evidence names (`mentioned_units`) must be inspected before a diagnosis is
     accepted; the injected unit of a log then shows up as healthy and may not be blamed;
   - a rejected answer is not retried without new evidence (the next step is tools-only).
9. **Fixed workflow (default since M4; `--react` restores constrained ReAct).** When the rule cannot explain
   the event, agentd gathers a fixed evidence set and asks the model only for the diagnosis:
   - unknown events: snapshot, CPU and RSS rankings;
   - service resources: status, dependencies, logs, and the status of up to two units the logs name.

   It was the E2 ablation in M3 and beat ReAct on every held-out set (F08–F11: 22 vs 17, 29 vs 23, 29 vs 20),
   at lower latency. The 1.5B model concludes well from gathered evidence but plans investigations poorly. The
   owner made it the default on 2026-12-01.

Rejections are fed back to the model through `last_rejection`. After `max_rejections` (default 2), the task
falls back to rules. The generic rule fallback prefers a failed service, then a process dominating the CPU,
then a process dominating resident memory (>= 256 MiB and 2x the next non-agent process; the rule plan for
event types without a rule includes the RSS ranking), then an abstention; a healthy service is never offered
as a cause.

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

## Daemon runtime (M2-3, ADR-08)

`agentd --daemon` runs the thread-per-module layout around one bounded `EventQueue` (`core/runtime`, `core/event`).

```
 monitor thread ──┐  (CPU busy %, MemAvailable % → ThresholdDetector → event)
                  ├──► EventQueue (bounded, coalescing, priority) ──► scheduler thread ──► Agent::runTask
 services thread ─┤  (systemctl show of watched units → ServiceTracker → service_failed)
 intake thread  ──┘  (--event-fifo, JSON lines)                         (sole task owner)    (TaskRunner, tools,
                                                                                               lazy ai-worker)
 main thread: SIGTERM/SIGINT (sigtimedwait), health records, sd_notify (READY, WATCHDOG only while
              no thread is stalled, STOPPING), ordered stop
```

| Thread | Produces or consumes | Beats (health budget) |
|---|---|---|
| monitor | One sample per `--sample-interval-ms`. Raises `cpu_runaway` and `memory_pressure` after N consecutive breaches, once per episode, and re-raises every `--cooldown-s` while the breach lasts | every sample (3 × interval + 2 s) |
| services | One `systemctl show` per `--service-interval-ms` for the watched units. Raises `service_failed` on `failed_at_start`, `entered_failed` or `restarted` | every poll (2 × interval + 7 s) |
| intake | Reads the FIFO, 0600 and owned by agentd (symlinks and non-FIFOs are refused). Lines must be ≤ 64 KiB and JSON objects; rejects are traced | every wake-up (5 s) |
| scheduler | Pops the most urgent, oldest event, runs one task, emits the report | idle 5 s; busy: task deadline + 15 s |
| main | Consumes signals, writes a `health` record every `--health-interval-s`, stops the daemon | — |

- **Queue.**
  - `push` never blocks.
  - An event coalesces with a queued one that has the same `type|resource_id`. The task then sees
    `coalesced.count` and `span_ms`.
  - Overflow never lets a less urgent event displace a more urgent one.
  - Every outcome is counted and every overflow is traced (`queue_overflow`).
- **Stop order.**
  1. `CancelToken::cancel()`. This interrupts monitor sleeps, intake polls and an in-flight task: its tools, the
     worker exchange and systemctl. The task ends with outcome `cancelled`.
  2. `queue.close()`.
  3. Join the producers (intake, monitor), then the scheduler.
  4. `drain()` and count the remaining events.
  5. Write `agentd_stopping` (`shutdown_ms`) and `agentd_stopped` (final health and queue accounting).
- **Trace records added:** `agentd_started`, `event_dequeued` (priority, `queued_ms`, coalesced),
  `event_rejected`, `queue_overflow`, `health`, `agentd_stopping`, `agentd_stopped`, and `worker_started` (pid).

## Not done yet

- **Worker and model lifecycle.** The worker is spawned per task, on demand (plan §3.2). A long-lived worker and
  the model lifecycle come in T06 and T07.
- **Recovery tools.** The action-helper and L2 tools (T05). Everything is read-only end to end.
- **Report rotation (T08).** One report file per task in the state directory.
- **Grounding beyond keywords.** The structured culprit (v4) is checked exactly, and the report sentence of an
  accepted model answer is rendered from it. The model's own rationale is free text, checked by keyword rules for
  numbers and unit states only. See the E2 reports for measured limits.
