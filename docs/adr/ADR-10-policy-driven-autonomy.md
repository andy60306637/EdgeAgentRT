# ADR-10: Policy-driven autonomy

- Status: Accepted
- Date: decided in the project plan v2.0; text written 2026-12-09

## Context

An agent that diagnoses but never acts saves less time. One that acts on a model's word can cause the
outage it was meant to fix. The safe level of autonomy differs per unit and per site.

## Decision

- **A deny-by-default recovery policy, per unit:**
  - `allow`: act without asking, for low-risk units;
  - `approval`: an operator must approve;
  - `deny`.
- **The action is chosen by the rule's diagnosis, not by the model.** The model's text never selects
  an action.
- **Gates before every action:**
  - the policy;
  - the cooldown, measured on the monotonic clock;
  - the attempt cap per incident;
  - a fresh re-check that the fault is still there;
  - the audit record, written first (no record means no action);
  - the helper's own checks.
- **After the action:** agentd verifies the result, and stops if it is failed or unknown.
- **Approvals:** root only, through the control socket. A grant is single use and expires, and the
  gates run again after it.

## Alternatives considered

- **Full autonomy.** Unsafe with a small model and an untrusted log input.
- **Advisory only.** Safe, but it leaves mild, well-understood faults (a crashed service) to a human.

## Consequences

- Operators set autonomy in one JSON file. The default product policy is the owner's decision.
- Loops are bounded: repeated failures end in a report, not in endless restarts.

## Evidence

[m4-recovery-on-device](../experiments/2026-12-01-m4-recovery-on-device.md),
[m4-approval](../experiments/2026-12-01-m4-approval.md), tests `recovery.*`, `approval.*`,
`actions.helper_core`; [ADR-21](ADR-21-action-helper-privilege.md), [ADR-22](ADR-22-operator-approval.md).
