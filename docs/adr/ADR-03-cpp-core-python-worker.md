# ADR-03: C++ control plane + Python AI worker

- Status: Accepted
- Date: 2026-11-30 (decision 2026-11-25; text and evidence S07)

## Context

The runtime has two kinds of work with opposite needs:

- **Control plane:** event monitoring, task state, policy, tool execution, deadlines and recovery. It must be
  long-running, small and predictable, and must survive when the model misbehaves.
- **AI reasoning:** prompt construction, context compression, the model adapter and structured-output parsing.
  This changes often, follows the fast-moving LLM ecosystem, and fails in non-deterministic ways.

The target image (ADR-20) has no compiler and no pip on the device. Plan §1.3 requires that an AI failure never
stops monitoring, and that the model never holds system authority.

## Decision

- **agentd (C++17)** owns all authority: events, the task FSM, the tool registry, policy, evidence ids, deadlines
  and the trace.
- **ai-worker (Python, standard library only)** is a separate process. It only turns a `reasoning_request` into a
  proposal (`action_proposal` or `diagnosis`), or a `worker_error`. It cannot run tools, touch systemd or reach
  the action helper.
- The two talk over a framed Unix-socket protocol (`schemas/ipc/`). In the M1 slice agentd starts the worker
  itself on a socketpair (fd 3), so the peer is authenticated by construction.
- llama.cpp runs as its own process (`llama-server`, localhost only). Only the worker talks to it.

## Alternatives considered

- **All Python** (the original ESDA plan): fastest to write. Rejected because:
  - a large interpreter would hold system authority and the model client in one address space;
  - a crash there takes down monitoring;
  - the M2 thread-per-module design (ADR-08) wants deterministic memory and timing.
- **All C++, linking llama.cpp in-process:** one process and no IPC. Rejected because:
  - a model crash, OOM or CUDA fault would kill the control plane;
  - prompt and parser iteration would need a C++ rebuild and a Yocto deploy;
  - it gives up the separate model lifecycle that ADR-04 needs.
- **C++ core + Python worker that calls tools itself:** fewer round trips. Rejected because it puts the tool
  boundary on the untrusted side (plan §6.1).

## Consequences

- **IPC is a real interface.** It needs schemas on both sides, framing, deadlines, stale-reply handling and
  tests. Implemented in S06.
- **Every model failure mode maps to a fallback path** with a recorded reason: crash, hang, invalid JSON, stale
  reply, `worker_error`, or a proposal policy rejects.
- **The worker is stdlib-only** (`urllib`, `json`, `socket`). The validator in `ai_worker/tools.py` is a small
  subset implementation. agentd re-validates everything in C++, and a unit test keeps the C++ registry in sync
  with the schema file.
- **Cost:** one extra process. An on-demand worker per task costs Python start-up: about 140–150 ms on the device
  (interpreter + `ai_worker` imports, measured 2026-11-30). A long-lived worker is deferred to T06/T07.

## Evidence

- **Fault injection.** `docs/experiments/2026-11-30-s06-vertical-slice.md`: 9 agentd + worker integration tests
  cover crash, hang, stale reply, fabricated evidence, forbidden tool, no worker and binding. All end in a report,
  with agentd unaffected.
- **Policy outside the model.** On the device, the model followed a log injection, and agentd's policy (C++)
  rewrote the target. Fixing this inside the model or the prompt had failed in the S04 held-out set
  (`docs/experiments/2026-11-30-s04-tool-selection.md`).
- **Memory.** Measuring agentd RSS against the ≤ 64 MiB KPI is pending (M2).
