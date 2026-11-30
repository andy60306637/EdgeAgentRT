# ADR-08: Thread-per-module with bounded queues and single-owner state

- Status: Accepted; implemented in M2-1..M2-3 (2026-12-01). `agentd --daemon` is thread-per-module.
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
- **T01 bounded queue (M2-1, 2026-12-01).** `core/event` `EventQueue`, tested in `tests/unit/test_event_queue.cpp`:
  - non-blocking push; coalescing by `type|resource_id`;
  - priority order with FIFO inside a priority;
  - overflow that never lets a less urgent event displace a more urgent one;
  - deadline-bounded pop, and close() that wakes waiters in well under 1 s.
  - **Stress test:** 8 producers push 40,000 events into a 16-slot queue with one consumer. High-water stays at
    16, and every push is accounted for exactly once (`queued + coalesced + dropped_new = pushed`,
    `queued = popped + evicted + depth`). It is clean under ASan, UBSan and TSan.
- **Toolchain finding.** `std::condition_variable::wait_for` compiles to `pthread_cond_clockwait`, which the host's
  GCC 11 TSan runtime does not intercept. It produced false "double lock" and race reports. Waits now go through
  `MonotonicCondVar` (`pthread_cond_timedwait` on a CLOCK_MONOTONIC condattr). TSan does intercept that, and its
  deadlines are immune to wall-clock jumps.
- **M2-2 cancellation (2026-12-01).** `ipc::CancelToken` is a one-shot eventfd. Every blocking wait polls it or
  sleeps on it:
  - worker frame I/O, including the lazy spawn;
  - tool sampling windows;
  - the systemctl pipe (the child is killed on cancel).

  `TaskRunner` checks it between steps and ends with outcome `cancelled`, plus a rule diagnosis of the evidence
  already gathered. `tests/unit/test_cancel.cpp` cancels each wait after 100 ms and requires a return within
  600 ms. The un-cancelled waits are 1–30 s: a silent worker with a 10 s deadline, a 1 s process sample, and a
  systemctl that hangs for 30 s. Clean under ASan, UBSan and TSan.
- **M2-3 threaded daemon (2026-12-01).** `core/runtime`: monitor, intake and scheduler threads, and the main thread
  for signals and health (`docs/architecture/task-and-ipc.md`). The Health Monitor and System Monitor are merged as
  the plan allows: health runs on the main thread, and one monitor thread covers CPU and memory.
  `tests/integration/daemon_check.py` runs the real binary:
  - **storm:** 504 events plus 3 malformed lines into an 8-slot queue.
    - High-water is 8; 99 repeats coalesced and 392 low events were dropped.
    - The 3 critical events are served right after the in-flight one.
    - Every push and every queued event is accounted for exactly once, and every overflow is traced.
  - **shutdown:** SIGTERM while the task waits on a hung worker. agentd exits in 0.32 s (`shutdown_ms` 317) with a
    `cancelled` report that keeps its evidence.
  - **cpu_monitor:** with real load on every core, the monitor raises `cpu_runaway`. The task names the burner and
    `--max-tasks` stops the daemon.
  - **fifo_safety:** a regular file, a world-writable FIFO and a symlink are all refused.
  - **idle:** periodic health records come from all three threads.

  30/30 tests pass under the plain, ASan, UBSan and **TSan** builds. TSan instruments the threaded agentd, and a
  report would make agentd exit 66, which fails the test. The daemon, queue and cancel tests also passed 5
  repeated TSan runs.
- **M2-4 on the device (2026-12-01).** `docs/experiments/2026-12-01-m2-daemon-on-device.md`.
  - Idle agentd: 0.67 % of one core and 1.6 MiB RSS (5.7 MiB HWM after 9 tasks), with 4 threads. KPIs ≤ 3 % and
    ≤ 64 MiB.
  - Monitor-driven F01 and F02, and F03 through the intake: 9/9 diagnosed, exactly one task per fault.
  - SIGTERM during a live model exchange under a 1004-event storm: exit in 338 ms. Queue high-water 32/32, and the
    accounting is exact.
- **T04/T09 (2026-12-01).** `docs/experiments/2026-12-01-t04-t09-service-watchdog.md`.
  - A services thread was added.
  - The watchdog is fed only while every module thread is within its health budget.
    - On the host, a monitor stuck in `open()` withholds the feed exactly at its 2.6 s budget, and the feed
      resumes after the monitor recovers.
    - On the device, a frozen agentd was killed by systemd's 30 s watchdog and restarted.
  - The notifier unsets `NOTIFY_SOCKET` before any thread starts, so no child can feed the watchdog on agentd's
    behalf. This was found on the device.
- **Lock discipline as built.**
  - The queue mutex is never held across I/O.
  - The trace writer's mutex is the only lock held across a write, and no other lock is held while tracing.
  - `Health` is a short critical section.
  - Task state has a single writer: the scheduler thread's `TaskRunner`.
