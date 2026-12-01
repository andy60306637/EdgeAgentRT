# ADR-22: Operator approval through agentd's control socket, root only

- Status: Accepted (owner decision, 2026-12-01)
- Date: 2026-12-01

## Context

Plan §6.1 defines three permission levels for a recovery action: deny, auto-allow, and "can be
approved by a person". The M4 recovery policy already parsed `approval`, but only reported
`pending_approval` and did nothing.

Plan §6.1 also lists what an approval must satisfy:
- it applies only to actions the policy allows to be approved;
- it is bound to the action, its full parameters, the operator, a TTL and a nonce, and is single use;
- the model can never approve itself;
- the preconditions are checked again before acting;
- it fails closed when the audit trail is unavailable;
- an expired or refused approval only produces a report.

The image is headless and has no polkit or sudo (ADR-21). Operators reach the board over SSH as
root.

The owner chose two things:
- **who decides**: root only;
- **what needs approval** in the shipped policy: the demo backend. It is a dependency of
  another service, so restarting it is riskier than restarting the worker.

## Decision

1. **Channel.** agentd serves a control socket (`--control-socket`; on the device
   `/run/edgeagent/control.sock`):
   - mode 0600, owned by `edgeagent`, in agentd's 0750 runtime directory;
   - one request per connection, with the same framing as the rest of agentd (4-byte length,
     then JSON);
   - a dedicated control thread serves it, with its own health beat.

   The client is `edgeagent-ctl list | approve ID UNIT | deny ID UNIT [--note TEXT]`.
2. **Who.**
   - The peer uid comes from `SO_PEERCRED` and must be in the approver set, which is `{0}`.
   - **agentd's own uid is refused unconditionally**, even if it were configured as an
     approver. The AI worker runs as that uid, so the model cannot approve its own diagnosis,
     whatever it outputs.
   - Other users cannot open the socket at all (`EACCES`).
3. **What.** agentd keeps the record: unit, reason, the precondition evidence, the requesting
   task, the diagnosis source and the units to restart after it. The operator's request
   carries only:
   - the approval id: 128 random bits from `/dev/urandom`;
   - the unit, which must match the record (`unit_mismatch` otherwise);
   - an optional note.

   Because agentd holds the parameters, it does not need a parameter hash: no field of the
   action can be changed through the request.
4. **When.**
   - The request is filed only after every automatic gate has passed: policy, cooldown and a
     fresh check that the problem still holds. An approval is never requested for something
     already gone.
   - It expires after `approval_ttl_s` (default 600 s). Expired requests are audited
     (`approval_expired`) and dropped.
   - There is one open approval per unit. A later event caused by the same culprit attaches its
     own unit as a dependent restart instead of filing a second approval (F08 in either event
     order).
5. **Single use and re-check.**
   - A grant only marks the entry. The scheduler thread takes it between tasks, removes it from
     the book, and runs the gates again: policy, cooldown, a fresh check, and the audit record
     before acting.
   - Then come the helper with its own checks (ADR-21) and verification.
   - A second decision on the same id is refused.
6. **Audit before effect.** These records are fsync'ed before they take effect:
   `approval_requested`, `approval_granted` and `approval_denied`. Each decision record carries
   the operator uid. If the record cannot be written, nothing is decided. The executed action's
   `action_requested` record names the approval id and the operator.
7. **Memory only.** Pending approvals live in agentd's memory. If agentd restarts, they are gone
   and nothing is done, which is the fail-closed outcome.

Lock discipline (ADR-08): the book's mutex is never held across the audit's disk I/O. A decision
reserves the entry, writes the audit record unlocked, then commits or rolls back.

## Alternatives considered

- **An operator group with a 0660 socket.** Useful with several operators. It adds an account to
  manage and widens who can reach the socket. Not needed on a single-operator board; it can be
  added later as a set of approver uids or a group.
- **Approval events through the intake FIFO.** The FIFO has no peer credentials, and the AI
  worker's uid can write to it. Rejected.
- **The grant executes the action immediately, on the control thread.** That would add a second
  writer of recovery state (cooldowns) next to the scheduler. Rejected: the scheduler stays the
  only owner of task and recovery state.
- **Persist pending approvals across restarts.** After a restart, the operator should see a
  fresh request based on fresh evidence. Rejected.

## Consequences

- A grant waits for the task in progress. On the device, one grant ran 16.2 s after it was given,
  while the scheduler finished a model task. Every report carries this as
  `approval.started_after_grant_ms`.
- New code: about 250 lines in `core/recovery/src/approval.cpp`, plus the control thread and
  `edgeagent-ctl`. It is covered by unit tests (`recovery.approval`, `recovery.gates`) and host
  integration tests (`approval.pending`, `approval.startup`). The grant path itself needs a
  second uid (root), so beyond the unit tests it is tested on the device (`m4_e2e.py`, S5, S6
  and A1–A4).
- The shipped policy now requires approval for the demo backend, so its F08 recovery needs an
  operator. The v0.2 demo shows the full flow in scene B.
