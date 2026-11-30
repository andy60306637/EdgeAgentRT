# 2026-12-01: T04 service monitor, T09 systemd watchdog, agentd as a service

## What was built

- **T04 service monitor.** A `services` thread polls the watched units with one
  `systemctl show -p … UNIT…` per interval (default 2 s; the default units are the allow-listed units of
  `get_service_status`). `ServiceTracker` raises `service_failed` (source `service_monitor`) only on a
  transition:
  - `failed_at_start`: the unit is already failed when first seen;
  - `entered_failed`: ActiveState became `failed`;
  - `restarted`: NRestarts grew. A `Restart=on-failure` unit may never be seen as failed.

  A unit that stays failed is silent. An absent unit resets its history. The shared
  `tools::runCapture` (fork/exec, deadline, cancel) is now used by both the tool and the monitor.
- **T09 watchdog.** `SystemdNotifier` speaks sd_notify without libsystemd.
  - agentd sends `READY=1` once all threads run, `STOPPING=1` on stop, and `STATUS=`.
  - It sends **`WATCHDOG=1` only while no module thread is over its health budget**, checked at a quarter of
    `WATCHDOG_USEC`. A stalled thread withholds the feed (`watchdog_withheld`, `STATUS=degraded: stalled
    thread(s) …`); progress resumes it.
  - The monitor beats before its first procfs read, so a read that never returns shows up as a stall.
- **Unit.** `deploy/systemd/agentd.service`:
  - `Type=notify`, `WatchdogSec=30s`, `Restart=on-failure`, a crash-loop guard of 5 starts per 300 s;
  - user `edgeagent`, the existing sandbox, `MemoryMax=96M`, `CPUQuota=50%`;
  - rule-only. The trace goes to the journal and reports go to `/var/lib/edgeagent`. The recipe now enables it
    at boot.

## Host tests (33/33 under plain, ASan, UBSan and TSan)

- **`daemon.service`** uses a fake systemctl that controls the unit states. It checks that exactly three events
  arrive, in order: `failed_at_start`, `entered_failed`, `restarted`. A unit that stays failed raises nothing
  more.
- **`daemon.watchdog`** uses a datagram socket standing in for `NOTIFY_SOCKET`:
  - `READY=1` arrives first, periodic `WATCHDOG=1` follows, and `STOPPING=1` arrives on stop;
  - children do not inherit the notify environment.
- **`daemon.watchdog_stall`** blocks the monitor in a real `open()`: the fake procfs `stat` is a FIFO with no
  writer. The timeline:

  | Time from READY | Event |
  |---|---|
  | every 0.4 s until 2.2 s | `WATCHDOG=1` |
  | **2.60 s** (= monitor budget: 3 × 200 ms + 2 s) | `STATUS=degraded: stalled thread(s) monitor`, then no feed |
  | 4.21 s, after the FIFO gets a writer | `STATUS=running` and `WATCHDOG=1` again; clean stop |

## On the device (Jetson, `edgeagentrt-image`, real systemd)

Runner: `benchmarks/runner/t09_agentd_service_on_device.py`. agentd ran rule-only, without llama-server.

| Check | Result |
|---|---|
| `systemctl start` (Type=notify) | active in **64 ms**; `WatchdogUSec=30s`, `User=edgeagent`, `StatusText=running` |
| Idle 300 s, CPU | agentd **0.61 %** of one core. The whole unit cgroup, including systemctl polls every 2 s: **1.26 %**. KPI ≤ 3 % ✅ |
| Idle 300 s, memory | agentd RSS **3.4 MiB**; cgroup MemoryCurrent 1.1 MiB. KPI ≤ 64 MiB ✅ |
| Idle 300 s, watchdog and health | 40 feeds, 0 withheld; all health records `ok`; 0 poll errors |
| F03 × 3: real crash, detected by the service monitor | **3/3**, trigger `entered_failed`; crash → event 2.7–2.9 s, crash → report 2.9–3.1 s |
| Crash loop (`Restart=on-failure`, 20 s) | 6 unit restarts → 5 `restarted` events and 5 tasks. One restart fell inside the same 2 s poll as another and was merged |
| `kill -STOP` (the whole agentd frozen) | `Watchdog timeout (limit 30s)!`, then SIGABRT, `Failed with result 'watchdog'`, then a restart. Active again 28.1 s after the STOP |
| `kill -SEGV` | restarted by `Restart=on-failure`; active again after 5.2 s (`RestartSec=5s`) |
| `systemctl stop` | 32 ms, exit 0, `Result=success` |

F03 detection now needs nothing outside agentd. In M2-4 the event came through the FIFO.

## Defects found on the device and fixed

1. **Children inherited `NOTIFY_SOCKET`.**
   - The first service start logged `Got notification message from PID …, but reception only permitted for
     main PID` on every 2 s poll. The service monitor's systemctl children were sending notifications on
     agentd's socket.
   - `NotifyAccess=main` dropped them, but an inherited socket would let a child (including the future
     long-lived ai-worker) feed the watchdog for a stalled agentd.
   - Fix: `SystemdNotifier` unsets `NOTIFY_SOCKET`/`WATCHDOG_*` (like `sd_notify(unset_environment=1)`) and is
     constructed before any thread starts.
   - Tests: unit and integration. The integration test's fake systemctl logs its environment. A negative
     control, with the unset removed, makes both tests fail.
   - On the device, no such message appeared after the fix. The journal shows the last one at 16454.7 s from the
     old PID, and the fixed agentd started at 16456.5 s.
2. **Reports were overwritten after a restart.**
   - Task ids were `task-<n>`, starting again at 1 on every start. A restarted agentd, whether after a watchdog
     timeout or a crash, overwrote the previous run's `/var/lib/edgeagent/task-1.json`.
   - Task ids are now `task-<run>-<n>`, where `<run>` is the agentd start time in base36 ms.

## Remaining

- **Report rotation (T08).** `/var/lib/edgeagent` grows by one file per task. The trace is in the journal, which
  journald bounds.
- **Crash-loop events.** A crash-looping unit raises one task per observed restart. That is correct, but a
  per-unit cooldown or escalation (for example "crash loop: N restarts in M s") may be the better report. Decide
  this with T05, recovery policy.
- **Restart behaviour after a watchdog kill.** The kill comes from systemd as SIGABRT. The restart uses the same
  `RestartSec`. No core dump policy has been set yet.
- **The image is not reflashed.** The board runs the new agentd and unit from `/usr/bin` and `/etc/systemd/system`.
  The unit is not enabled on the board yet, so experiments are not disturbed. The recipe enables it for the next
  image.

Raw data: `docs/experiments/raw/2026-12-01-t04-t09-service-watchdog/` (summary, run log, journal).
