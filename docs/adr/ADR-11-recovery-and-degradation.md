# ADR-11: Multi-layer recovery and graceful degradation, no high availability

- Status: Accepted
- Date: decided in the project plan v2.0; text written 2026-12-09

## Context

The parts most likely to fail are the newest and largest: the Python worker, the model server and
the GPU memory. The device has one agentd, and running a second one for high availability would
double the cost for little gain.

## Decision

Contain failures at three layers, and degrade instead of stopping.

| Layer | Failure | Handling |
|---|---|---|
| Task | the model is slow, wrong, unparseable or ungrounded | deadlines, cancellation, bounded retries, rule fallback; the task always ends with a report |
| Process | the worker or the model server crashes or hangs | the worker is restarted per task. The model server is restarted with backoff, or not at all under memory pressure |
| Service | agentd stalls or crashes | per-thread health, the systemd watchdog and `Restart=`; the state needed at start is rebuilt, and unknown side effects are not replayed |

Degraded modes, in order:

1. Model available.
2. Rule only: no model, no memory for it, or repeated model failures.
3. Monitoring and reports only: the helper or the audit log is unavailable, so no actions are taken.

## Alternatives considered

- **Active/standby agentd.** It doubles the cost, the failure modes it covers are rare, and it needs
  shared state.
- **Crash-only design without degradation.** A missing model would stop all diagnosis.

## Consequences

- Every report says which source concluded it (rule or model) and why the model's answer fell back,
  if it did.
- E5 measures this: injected faults versus unexpected restarts over a soak.

## Evidence

Tests `s06.worker_crash`, `s06.worker_hang`, `daemon.watchdog*`, `model.*`, `recovery.helper_down`;
E5 runner (`benchmarks/runner/e5_soak.py`).
