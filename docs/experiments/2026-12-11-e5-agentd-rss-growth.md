# agentd RSS growth found during E5 (app log monitor), and the fix

Date: 2026-12-11. Found 9.4 h into the E5 run (`2026-12-11-e5-soak.md`), while it was still in its
smoke phase. **The E5 run goes on unchanged with the old binary** (owner's decision, 2026-12-11):
it was pre-registered, and its result shows the growth as measured. The fix is checked on the host
here; on the board it waits for E5 to end, then gets its own shorter run.

## What E5 showed

agentd (`9aa44b53…`, the product unit with the task history) from 8.9 MB RSS at 1 h to 15.2 MB at
9.4 h:
- **Idle:** about +360 KiB an hour, steady over 9 h.
- **Each probe task:** about +750 KiB more, more for later tasks.
- **Anonymous memory:** `RssAnon` 10.5 MB, `RssFile` 4.7 MB. Two anonymous mappings held almost
  all of it, malloc arenas (main thread and one other thread).
- **FDs and threads:** flat (11–12 FDs, 8 threads).
- **CPU:** 1.6 % of one core over a minute, 1.2 % since boot.

`edgeagent-simapp` writes one heartbeat line every 10 s, 360 lines an hour, which is 1 KiB of
agentd growth per app line.

## Cause

agentd's app monitor (`AppLog`, C1) keeps the app's journal lines of this boot. It is bounded: at
most 3 runs, and in a long run the first 1000 lines plus the newest. Trimming only started at
15,000 lines, 41.7 h of heartbeats. Two things on every 5 s poll touched every kept line:

1. `AppLog::runs()` rebuilt and copied all runs. A task copied them again, in the task thread.
2. `logbase::check` made a normalized copy of each line of the run (`templatesOf`: template, values,
   and the raw message), and threw it away after the poll.

The live data grew by only about 175 bytes a line. The heap grew by about 1 KiB a line, because
each poll's throw-away copies were a little larger than the last ones. glibc's malloc keeps the
freed memory, so RSS followed the number of kept lines up to the trimming point.

This is bounded, not a leak: the reproduction below levels off at the cap. But the cap was far too
high: about 26 MB of agentd's heap, and every poll did work proportional to 15,000 lines.

## Reproduction on the host

`applog_mem.cpp` (scratch, not in the repo) feeds the board's own simapp journal, 3,462 lines of
this boot, then copies of its heartbeat 10 s apart, into an `AppLog`:
- 2 polls per line, each `check`ing the newest two runs against the board's baseline, as the
  daemon does;
- a task every 720 lines (2 h) on another thread, calling `appLogDeviation`.

Memory is taken from `/proc/self/status` and `mallinfo2`. x86-64 with glibc 2.35, so the absolute
numbers differ from the board's.

| Lines (hours) | Before: RSS MB | Before: heap MB | After: RSS MB | After: heap MB |
|---|---|---|---|---|
| 0 | 6.3 | 2.4 | 6.3 | 2.4 |
| 3,000 (8.3 h) | 10.2 | 6.2 | 9.0 | 5.1 |
| 5,000 (13.9 h) | 12.2 | 8.2 | 10.1 | 6.2 |
| 10,000 (27.8 h) | 17.6 | 13.9 | 10.3 | 6.2 |
| 15,000 (41.7 h) | 26.2 | 23.1 | 10.5 | 6.5 |
| 17,000 (47.2 h) | 26.6 | 23.1 | 10.5 | 6.5 |

The run of 17,000 lines took more than 10 min of CPU before and 3 min 40 s after.

Removing the copies alone (step 1 below) barely helped (23.7 MB RSS at 17,000 lines): the
normalized copies in `check` were the larger part.

## Fix

1. **`AppLog` builds its runs as lines arrive** (one step of `logbase::runsFromEntries` per line)
   and hands them over in place, under its lock (`visitRuns`). The app monitor and the
   `get_app_log_deviation` tool no longer copy the log. `runs()` still returns a copy for other
   callers.
   - A new unit test checks it against `runsFromEntries` over all lines: 200 random sequences, with
     service-manager lines anywhere, also out of time order and trailing, read in polls of 1–5
     lines.
   - A mutation (the wrong start time of a run) fails 97 of its checks.
2. **`logbase::check` no longer copies each raw line.** The normalized sequence points at the
   run's message instead.
3. **The cap is now 3,000 lines a run:** the first 1,000 (init) and the newest 2,000 (5.5 h of a
   10 s heartbeat). Trimming starts at 4,500.
   - What is lost: an operator investigation of something more than about 5.5 h old, in a run
     still going, sees only the run's start and its last 5.5 h. Deviations are still raised when
     they happen, from the lines of that moment.
   - Baseline learning (`edgeagent-ctl baseline learn`) reads the journal itself and is unchanged.

All 57 unit and integration tests pass, also under AddressSanitizer.

## Next

After E5: deploy the fixed agentd (or rebuild the image), and run a shorter soak (24 h, the same
probes) to check that RSS levels off on the board. E5's results report the growth as it was
measured, and refer here.
