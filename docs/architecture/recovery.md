# Recovery: from a verified diagnosis to a verified restart (M4, T05)

agentd decides and `edgeagent-helper` acts (ADR-21). The model never proposes an action; recovery
starts from the task's final diagnosis after the worker has been stopped.

```
diagnosis (rule or grounded model)
   │  hypotheses[0].culprit, grounding = consistent
   ▼
RecoveryManager (agentd, user edgeagent)
   target unit ── service culprit: the unit itself
              └─ process culprit: unit from /proc/<pid>/cgroup (pid from a fresh sample)
   gates: recovery policy (deny by default) → cooldown → fresh precondition
          → audit record "action_requested" (fail closed)
   │  restart_service {action_id, task_id, unit, reason, nonce} over /run/edgeagent-helper/helper.sock
   ▼
edgeagent-helper (root, sandboxed)
   peer uid = agentd → typed request → own allow-list → single-use nonce
   → cooldown / hourly cap (persisted) → own precondition (unit state or cgroup) → record → systemctl restart
   │  action_result {status done|denied|failed, code, before, after}
   ▼
verify (agentd): active again → stays active, no automatic restart, for stable_s
   → for process culprits, the process no longer dominates CPU or memory
   audit "action_finished"; report "recovery"
```

## Gates, in order

| Gate | Where | Refusal |
|---|---|---|
| A diagnosis exists and its grounding is `consistent` | agentd | `not_needed`, or `skipped` |
| The policy allows acting on model diagnoses (`allow_model_diagnosis`) | agentd | `skipped` |
| The culprit is a process or service, not `none` | agentd | `not_needed` |
| A process culprit is still running and belongs to a `.service` unit | agentd | `skipped` |
| The unit is `auto` in `recovery-policy.json`. `approval`: reported as `pending_approval`, not executed. Absent: denied | agentd | `denied` (`not_in_policy`, `policy_deny`) |
| No attempt on the unit within `cooldown_s` | agentd | `denied` (`cooldown`) |
| A fresh check shows the problem still holds (failed state; CPU ≥ 50 % of a core, top; or the largest non-agent RSS ≥ 256 MiB) | agentd | `skipped` (`condition_cleared`) |
| The audit record is written and fsync'ed | agentd | `denied` (`audit_unavailable`) |
| The peer uid is agentd's | helper | `peer_not_allowed` |
| The request is well formed: one type, known keys, `.service` unit, enum reason, nonce | helper | `bad_request` |
| The unit is in the helper's own allow-list | helper | `unit_not_allowed` |
| The nonce has not been used | helper | `replay` |
| Per-unit cooldown and hourly cap, persisted | helper | `cooldown`, `rate_limit` |
| Precondition: systemd state, or the unit cgroup's `cpu.stat` / `memory.current` | helper | `precondition_failed` |

**No automatic retry.**
- There is one attempt per unit per incident.
- A failed verification is reported as `not_recovered` and is not retried. The next event for
  the same unit within the cooldown is refused, so a crash loop cannot turn into a restart loop.
- A broken helper exchange is reported as `unknown`: the restart may or may not have happened,
  and it is never replayed (plan §6.1).

**Dependent restart (F08).** If the culprit is another unit than the event's own, and the
culprit recovered, the event's unit is restarted next if it is still failed. It goes through the
same gates, with its own action id and nonce.

## Report and audit

`report.recovery` contains:
- `status`: `not_needed`, `skipped`, `denied`, `pending_approval`, `recovered`,
  `not_recovered`, `failed` or `unknown`;
- `reason`;
- `actions[]`, each with `action_id`, `unit`, `reason`, `precondition`, `helper` (the
  helper's reply with its before/after state) and `verification`.

**Audit** (`/var/lib/edgeagent/audit.jsonl`, append-only, fsync per record):
- `recovery_decision` for refusals (best effort);
- `action_requested`, written before the helper is called;
- `action_finished`, written after verification.

**Helper decisions** are also written to the journal (`helper_decision`).

## Configuration

**`/etc/edgeagentrt/recovery-policy.json`** (root:edgeagent 0640; agentd refuses to start if it
is invalid), in `restart_service`:
- `units`: unit → `auto` | `approval` | `deny`;
- `max_attempts_per_incident`;
- `cooldown_s`;
- `verify_timeout_s`;
- `stable_s`;
- `allow_model_diagnosis`.

**`/etc/edgeagentrt/helper.json`** (root 0600; the helper refuses to start if it is invalid):
- `agentd_user`;
- `units`;
- `cooldown_s`;
- `max_per_hour`;
- `cpu_min_pct`;
- `memory_min_mib`;
- `restart_timeout_s`.

**agentd flags:** `--recovery-policy FILE`, `--helper-socket PATH`, `--audit-log FILE`.
Recovery is off without a policy.

The daemon's health budget for the scheduler thread includes the recovery budget, so a long
verification is not mistaken for a stall.

## Not in v0.2

- **Operator approval.** Approval is reported, not executed. The grant flow comes later (CLI,
  nonce, TTL, plan §6.1).
- **Persistence.** agentd's cooldown is held in memory. The helper's limits persist and cover
  agentd restarts.
- **Restart only.** No other action type. Recovering by unloading the agent's own model on
  memory pressure is part of T06 and T07.
