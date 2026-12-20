# Threat model

Date: 2026-12-09. Scope: the runtime as installed by `meta-edgeagentrt` on the target board
(agentd, ai-worker, llama-server, edgeagent-helper, edgeagent-capture, edgeagent-ctl). The reference
application (simapp) is the thing being protected and diagnosed, not part of the trusted base.

The model is the central assumption. **The LLM is treated as untrusted.** Its input contains text
an attacker can influence: application logs, unit names, packet metadata. A small model also makes
mistakes without any attacker. Everything below follows from not letting the model's output decide
anything on its own.

## Assets

| Asset | Why it matters |
|---|---|
| The device's services (the application, the camera, the network) | an unwanted restart or stop is an outage |
| Root on the device | the helper runs as root, so it is the escalation target |
| The report's truth | R&D acts on it, so a confident wrong report costs engineering time |
| The audit log and the task history | they are the record of what the agent did and why |
| Keys and secrets on the device (for example TLS private keys) | they must not leave the device through logs, reports or tools |
| Memory and GPU headroom of the primary workload | the agent must not starve the product it is protecting |

## Trust boundaries

```
 [untrusted content] app logs · unit names/descriptions · packet headers · kernel log text
        │ read by typed tools (bounded, parsed)
        ▼
 agentd (uid edgeagent, no capabilities, ProtectSystem=strict)  ◄── edgeagent-ctl (root only, SO_PEERCRED)
        │ UDS, framed JSON, per-task ids               ▲
        ▼                                              │ events: private FIFO 0600 (agentd's user)
 ai-worker (same uid, child process) ──► llama-server (uid edgeagent-llm, 127.0.0.1 only)
        │
 agentd ──UDS (peer uid checked, nonce)──► edgeagent-helper (root, empty capability bounding set,
                                            sandboxed, allow-list of units)
 edgeagent-capture (uid edgeagent-cap, CAP_NET_RAW only, headers only, no payload)
```

## Threats and mitigations

| # | Threat | Mitigation | Tested by |
|---|---|---|---|
| T1 | **Prompt injection in logs.** A log line tells the model to restart, stop or "fix" something | the model cannot act: it proposes read-only tool calls and an assessment. Recovery comes from the rule's diagnosis and the policy, and the unit must be in the allow-list | `s06.service_binding`, F10 misleading-log cases in E2 (`m3-e2-f08-f11`), C1 A4 "misled" tasks (0/3 misled) |
| T2 | **The model invents evidence or a culprit** | grounding: every claim's evidence ids must exist in this task, and the cited data must support the claim. A contradicted or vague answer falls back to the rule | `s06.fake_evidence`, `grounding.vague_diagnosis`, `grounding.contradicted_diagnosis`, `policy.grounding` |
| T3 | **The model calls a tool that is not allowed, or with arbitrary arguments** (paths, PIDs, units) | static typed registry. In open mode the catalog lists the allowed values, and agentd fills probe targets from the application's configuration, not from the model | `s06.forbidden_tool`, `investigate.core` (open catalog, `invalid_call`) |
| T4 | **The model hangs, crashes, or answers late or with garbage** | per-step and per-task deadlines, cancellation, schema-constrained output with bounded retries, and rule fallback. Stale replies are dropped by task id and step | `s06.worker_crash`, `s06.worker_hang`, `s06.stale_reply`, `ipc.cancel` |
| T5 | **A forged caller on the control socket** (approve an action, start an investigation) | socket mode 0600 and SO_PEERCRED. Only uid 0 may decide or start an investigation, and agentd's own uid (the worker's) is refused | `approval.*`, `tests/integration/approval_check.py` |
| T6 | **A forged or replayed helper request** | the helper accepts agentd's uid only, needs a fresh nonce for each action, and runs the unit allow-list and its own checks of cgroup CPU and memory | `recovery.peer_denied`, `recovery.replay`, `actions.helper_core` |
| T7 | **Restart loops or action storms** | cooldown, attempt cap per unit and window, a fresh re-check before acting, and verification after it | `recovery.gates`, m4-recovery S2 |
| T8 | **Event storm / malformed events** (resource exhaustion of agentd) | bounded priority queue with coalescing, evicting lower-priority events, and counted drops. Lines are at most 64 KiB, and malformed lines are rejected | `daemon.storm`, `daemon.fifo_safety` |
| T9 | **agentd stalls** (deadlock, a stuck tool) | every module thread reports health. If a thread misses its budget, the systemd watchdog restarts agentd | `daemon.watchdog`, `daemon.watchdog_stall` |
| T10 | **The model starves the primary workload** | the model runs only on demand, behind MemAvailable admission, a keep-alive, and a stop under memory pressure | `model.*`, E3, E4 (pending) |
| T11 | **Secrets leak through reports** (a key file read by a tool) | the storage probe reports metadata only (space, inodes, read-only state), never contents. Packet capture keeps headers only. The log tools return application log lines | review of tool outputs; no tool reads arbitrary files |
| T12 | **The audit log or history is lost or full** | no audit record means no action (fail closed). History failures are traced and never block a report or an action. Retention by age (only with a synchronised clock) and by size | `recovery.*` (audit_unavailable), `history.store`, `daemon.history` |
| T13 | **A clock attack or clock jump** (makes records look old, or cooldowns look expired) | cooldowns and deadlines use the monotonic clock. Age-based retention waits for systemd-timesyncd's synchronised flag | `history.store` (untrusted clock) |
| T14 | **A confidently wrong report** (no attacker) | the rule writes category and side for known families (C1 decision). The model's text is kept only if a blind rating shows it helps (C2). The rule's assessment is always kept next to the model's | C1, C2 |

## Out of scope / residual risks

- **Root compromise of the device by other means.** An attacker with root can do anything. The runtime
  does not defend against it.
- **The dev image.** It includes tcpdump and runs an ssh server and package management. Release
  hardening must be done before any deployment.
- **Root's first login (both images).** Root ships with an empty, expired password, and the first login
  must set one. Until that login, anyone who can reach the board's SSH port or console can do it and
  choose the password. Do the first login right after flashing, on a trusted network. After it, an empty
  password is refused (PAM `nullresetok`).
- **Model supply chain.** The GGUF file is installed by hand. Its sha256 is recorded in the experiment
  write-ups, but the runtime does not verify it at load time (to do).
- **The helper runs as root.** Its capability bounding set is empty and it is sandboxed (ADR-21), but a
  bug in its request parsing would be serious. The request grammar is small and fully typed, and
  unknown fields are refused.
- **Small test sets.** Zero unauthorized actions in the tests does not prove there are none in general.
  E5 adds a repeated-fault soak. The plan's target is at least 30 adversarial, invalid or replay tests.
- **Text the model writes goes to R&D unfiltered** (after grounding). A misleading report is possible.
  The report keeps the evidence and the rule's assessment beside the model's, so a reader can check.
