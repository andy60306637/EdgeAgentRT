# ADR-08: Thread-per-module with bounded queues and single-owner state

- Status: Accepted (design); implementation T01–T03 (M2). The M1 slice is single-threaded.
- Date: 2026-11-30 (decision 2026-11-25; text S07)

## Context

agentd must do several things concurrently, and none of them may stall the others:

- periodic sampling;
- event intake from journal and systemd;
- task scheduling;
- worker I/O with deadlines;
- model lifecycle;
- health and watchdog.

The main risks are races, deadlocks, unbounded growth under event storms, and a blocking tool or IPC call
freezing monitoring. The developer is fluent with threads and condition variables. The project is time-boxed to
8–10 h/week (ADR-15).

## Decision

- **One thread per module:** System Monitor, Event Monitor, Agent Scheduler, Resource Manager, IPC, and Health
  Monitor (plan §3.3). Monitors may be merged in the MVP.
- **Communication through bounded queues** (mutex and condition_variable) with explicit capacity, dedup and
  coalescing, priority, and drop accounting.
- **Single-owner state.** The Agent Scheduler is the **only writer** of task state. Other modules hand over
  immutable snapshots or messages.
- **Lock discipline.** No lock is held across LLM calls, disk I/O or external IPC.
- **Bounded waits.** Every wait is interruptible. Each thread has a stop signal and a defined join order.
  Long-running tools run under deadlines or in child processes.
- **Signals.** SIGTERM/SIGINT are blocked in all threads and consumed in one place (already done in `agentd`).

## Alternatives considered

- **Reactor / epoll event loop:** fewer threads and no shared-state locking. Rejected: every blocking call
  (procfs sampling windows, `systemctl`, the worker exchange) would have to become non-blocking or be offloaded
  anyway. The developer is less fluent with it, which is a schedule risk.
- **Thread pool with a shared task queue:** flexible, but it makes "who owns the task state" ambiguous and invites
  unbounded growth. Plan §3.3 rules out unbounded pools.
- **Single thread (as in the M1 slice):** simplest, but a tool sampling window or a model call blocks monitoring
  and health. Acceptable only for the slice.

## Consequences

- **The S06 `TaskRunner` is already built for single ownership.** It owns every piece of task state, and its I/O
  goes through `ReasoningChannel` and `ToolExecutor` interfaces with deadlines. M2 moves it onto the scheduler
  thread unchanged and puts the IPC behind a queue.
- **Concurrency must be verified with tools**, not argued: TSan (host), ASan, stress tests, and teardown tests
  (stop under load).
- **Watchdog feeding must reflect the progress of the required threads**, not just one live thread (plan §6.3).

## Evidence

- **Single-ownership design and test harness in place.** S06: `TaskRunner` with scripted channel and tool doubles
  (`tests/unit/test_task_runner.cpp`). The whole suite is clean under TSan, but the slice is single-threaded, so
  TSan has nothing concurrent to check yet.
- **Concurrency evidence: pending (T01–T03).** Planned: queue bound under an event storm, stop/join under load,
  TSan on the threaded build.
