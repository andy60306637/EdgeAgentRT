# ADR-21: The action helper runs as root in a strict sandbox (no polkit on the image)

- Status: Accepted (owner decision, 2026-12-01)
- Date: 2026-12-01

## Context

M4 (T05) adds the first action that changes system state: restarting an allow-listed systemd
unit after a verified diagnosis.

Plan §6.2 asks for this to happen in a separate helper process under its own account, never in
agentd. agentd runs as the unprivileged `edgeagent` user, and the model or worker never reaches
the helper.

On the `edgeagent-image` (ADR-20, systemd 255), only root may restart a system unit. A non-root
caller needs polkit to authorise `org.freedesktop.systemd1.manage-units`, and the image has
neither a polkit daemon nor sudo. This was checked on the device on 2026-12-01: only
`/usr/share/polkit-1` action files exist, and there is no `polkitd`, `pkexec` or `sudo`.

## Decision

`edgeagent-helper` runs as **root**, and makes up for it by doing exactly one thing and
checking everything itself:

1. **One typed operation.** `restart_service`, with `unit` and `reason` (`failed`, `cpu` or
   `memory`). There is no command line, no path and no PID in the request. Strict parsing:
   unknown keys, a bad unit name or a bad reason are refused.
2. **Peer check.** The caller's uid, taken from `SO_PEERCRED`, must be agentd's (`agentd_user`
   in `/etc/edgeagentrt/helper.json`).
   - The socket is root:edgeagent 0660, in a directory (`/run/edgeagent-helper`, 0750) that
     only root and the group can enter.
3. **Its own allow-list.** The helper keeps an allow-list in a root-only config (0600) that
   agentd can neither read nor change. A unit must be in both agentd's policy and the helper's
   list.
4. **Independent precondition.**
   - `failed`: systemd must show the unit failed, or stopped with a non-success result.
   - `cpu`: the unit's cgroup `cpu.stat` must show at least `cpu_min_pct` of one core over 1 s.
   - `memory`: the unit's cgroup `memory.current` must be at least `memory_min_mib`.

   agentd's claim alone is never enough.
5. **Rate limits and replay.**
   - Per-unit cooldown and an hourly cap, persisted across helper restarts.
   - Nonces are single-use.
   - The attempt is recorded before `systemctl restart` runs, so a crash in between still
     counts.
6. **Sandbox** (`deploy/systemd/edgeagent-helper.service`):
   - empty `CapabilityBoundingSet`, `NoNewPrivileges`;
   - `ProtectSystem=strict`, private `/tmp` and devices;
   - read-only cgroups and kernel tunables;
   - only `AF_UNIX`;
   - `SystemCallFilter=@system-service`;
   - `MemoryMax=32M`, `TasksMax=16`.
7. **Every decision is logged** to the journal as one JSON line.

agentd keeps its own gates: policy, cooldown, attempt cap, a fresh precondition and the audit
record. It writes the audit record before it calls the helper (fail closed). See
`docs/architecture/recovery.md`.

## Alternatives considered

- **Add polkit to the image; the helper runs as its own unprivileged user.** This matches the
  plan text. It needs polkit and a JavaScript engine (mozjs or duktape) in the Yocto image, plus
  a resident `polkitd`. That means more image size and resident memory on a 4 GB board, and
  more moving parts. The narrow interface and the helper's own checks matter more than the
  helper's uid. Rejected for now. It can be revisited if the image gains polkit for other
  reasons.
- **agentd restarts units itself.** agentd would need root or polkit, and the whole control
  plane, including model-facing code, would hold the privilege. Rejected (plan §6.2).
- **A setuid binary.** It is harder to sandbox and audit than a systemd service. Rejected.

## Consequences

- The process that holds root privileges is about 650 lines (`actions/`), covered by unit tests
  for every refusal path and by host integration tests over a real socket.
- The deviation from plan §6.2 ("own account") is explicit. Since `User=root`, the sandbox is
  what limits the helper, so changes to it need review. Plan §6.2 still applies: never widen
  the sandbox to make a failure disappear.
- Adding an action type means changing the helper. There is no generic or dynamic action
  interface, which is intended.

## Evidence

- Polkit and sudo absent on the device: checked 2026-12-01.
- Unit tests `actions.helper_core` and `recovery.gates`, and integration tests `recovery.*`:
  - recovered, policy denied, helper denied, peer denied, replay, helper down;
  - negative controls with the allow-list check or the uid check disabled fail them.
- On-device sandbox verification: M4-2 (`docs/experiments/`).
