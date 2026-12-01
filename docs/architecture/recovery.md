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
| The unit is in `recovery-policy.json`: `auto` acts; `approval` files an operator approval once the next two gates pass (below); absent or `deny` is refused | agentd | `denied` (`not_in_policy`, `policy_deny`) |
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

## Operator approval (ADR-22)

For an `approval` unit, agentd runs the policy, cooldown and fresh-check gates, then files a
request instead of acting.

1. **Request.** The `approval_requested` audit record is written first (fail closed). The
   action's status is `pending_approval` with code `approval_required`, an `approval_id` and
   `expires_in_s`. The detail line tells the operator what to run.
2. **Decide.** On the board, as root:
   - `edgeagent-ctl list`
   - `edgeagent-ctl approve <id> <unit>`
   - `edgeagent-ctl deny <id> <unit> [--note TEXT]`

   The rules:
   - only uid 0 may decide;
   - agentd's own uid, which is also the AI worker's, is always refused (`peer_not_allowed`);
   - the unit must match the request (`unit_mismatch`);
   - a decided id cannot be decided again;
   - each decision is audited before it takes effect (`approval_granted` / `approval_denied`,
     with `operator_uid`).
3. **Execute.** Between tasks, the scheduler takes the granted entry (single use). It runs the
   policy, cooldown and fresh-check gates and the audit again, then the helper and verification,
   and then the dependent units.
   - It writes a separate report: `outcome: approved_action`, `event_type: approval_granted`,
     correlated to the requesting task.
   - `recovery.approval` holds:
     - the operator uid;
     - `waited_ms` (request to grant);
     - `started_after_grant_ms` (grant to execution; a task in progress delays it).
4. **Expire.** If nobody decides within `approval_ttl_s`, the entry is dropped and audited
   (`approval_expired`). Nothing is done.

One open approval per unit. A repeated incident, or another unit failing because of the same
culprit, is pointed at it (`approval_pending`), and that unit is attached as a dependent restart.
Pending approvals are held in memory: if agentd restarts, they are dropped.

## Report and audit

`report.recovery` contains:
- `status`: `not_needed`, `skipped`, `denied`, `pending_approval`, `recovered`,
  `not_recovered`, `failed` or `unknown`;
- `reason`;
- `actions[]`, each with `action_id`, `unit`, `reason`, `precondition`, `helper` (the
  helper's reply with its before/after state) and `verification`.

**Audit** (`/var/lib/edgeagent/audit.jsonl`, append-only, fsync per record):
- `recovery_decision` for refusals (best effort);
- `approval_requested`, `approval_granted`, `approval_denied`, `approval_expired` (ADR-22);
- `action_requested`, written before the helper is called (with `approval_id` and
  `approved_by_uid` for an approved action);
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
- `allow_model_diagnosis`;
- `approval_ttl_s` (30..86400, default 600).

The shipped policy is `auto` for the demo worker and `approval` for the demo backend.

**`/etc/edgeagentrt/helper.json`** (root 0600; the helper refuses to start if it is invalid):
- `agentd_user`;
- `units`;
- `cooldown_s`;
- `max_per_hour`;
- `cpu_min_pct`;
- `memory_min_mib`;
- `restart_timeout_s`.

**agentd flags:** `--recovery-policy FILE`, `--helper-socket PATH`, `--audit-log FILE`,
`--control-socket PATH` (daemon mode; without it, `approval` units are reported with
`no_approval_channel` and never acted on). Recovery is off without a policy.

The daemon's health budget for the scheduler thread includes the recovery budget, so a long
verification is not mistaken for a stall.

## Not in v0.2

- **Approval while a task runs.** A grant waits for the task in progress (up to the task budget).
- **Persistence.** agentd's cooldown is held in memory. The helper's limits persist and cover
  agentd restarts.
- **Restart only.** No other action type. Recovering by unloading the agent's own model on
  memory pressure is part of T06 and T07.
