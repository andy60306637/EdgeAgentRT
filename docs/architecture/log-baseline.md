# Log baseline (F13)

Status: implemented 2026-12-02 (library and CLI). Used by agentd since 2026-12-03 (C1, `docs/design/anomaly-investigation.md`).

## Why

F13 is an application whose start-up goes wrong. An engineer compares the bad run's log with a
good one: which step never came, which step was slow, which lines are new. `edgeagent::logbase` does
that comparison deterministically, so agentd (and the model) get a short list of deviations instead
of a raw log that does not fit a 4K context.

## Parts

- `core/logbase/`: `normalize`, `runsFromJournal`, `runsFromText`, `learn`, `check`.
- `edgeagent-logbase` (`tools/logbase/logbase_main.cpp`):
  - `learn --out B.json (--journal F | --text F --run-start S)`;
  - `check --baseline B.json ... [--now]`;
  - exit code 0 = normal, 1 = deviates.

## How it works

**Templates.** Each line becomes a template:
- the timestamp is stripped;
- IPv4 addresses become `<ip>`, hex ids `<x>`, numbers `<n>`;
- log-code tokens such as `I049` are kept;
- numbers in `key=value` pairs are kept as values.

**Runs.**
- A journal export (`journalctl -u UNIT -o json`) is split at each new application PID.
- systemd's own lines about the unit (PID 1) are held until the next application line shows where
  they belong:
  - "Starting"/"Started" go with the new run;
  - exit status and failures go with the run that ended.
  - With `Type=notify`, "Started" is logged after the app's init lines, so it cannot simply open a
    run. This was found on the board.
- Plain text logs are split at a marker line.

**Baseline** (from known-good runs, at least 3):

| Part | What |
|---|---|
| spine | templates seen exactly once in every run, in a consistent order: the init sequence, with the time between steps. Only steps before the app settles into its routine are timed. When the app writes log codes, only coded lines and the service manager's lines are steps (a library's buffered stdout lands at varying places); a line once per run inside the steady state is not a step |
| vocabulary | every template, its level, its count range per run and its highest count per minute of run |
| values | per template and key, the level range, for keys that go up and down (fps) |
| rates | for keys that only rise within a run (uptime, frame and request counters, a resident size that only grows), the rate range per second; their level depends on run length |
| periodic | lines repeated (3+ times, median interval at least 500 ms: not a burst) in every run, with their interval; lines that share a log code (`code=H100`) count as one family, so a heartbeat whose text names the state is still periodic; values and rates are learned per family too |

**Check** (one run, finished or in progress with `--now`):

| Deviation | Meaning |
|---|---|
| `spine_stopped` | two or more consecutive steps never came. Gives the step after which the run stopped, the first missing step and the count; `resumed_at` is set if later steps, such as the shutdown, still came. A run still in progress is not missing a step that comes after the routine began (the shutdown) |
| `spine_missing` | one step skipped |
| `spine_order` | steps out of order |
| `spine_slow` | a timed step took longer than its learned maximum × 1.5 + 500 ms |
| `novel` | a template never seen in the normal runs; errors, warnings and systemd lines first |
| `count_high` | a known line far more often than ever before (not routine lines); "before" scales with the run's length at the learned count per minute, so a long run is not high just for being long (a heartbeat whose text names a state is not in every run, hence not routine) |
| `value_out_of_range`, `rate_out_of_range` | a value or a rate outside its learned range, with a margin |
| `periodic_stopped` | a routine line (the heartbeat) stopped |

The output also gives the last spine step reached and the unusual lines that followed it. For a
crash, those are systemd's exit lines, for example "Main process exited, code=killed, status=6/ABRT".

## Verified

- **Unit tests** (`logbase.core`), on synthetic runs: normalisation, learning, each deviation kind,
  a long run staying normal, journal splitting with `Type=notify`. Clean under ASan and UBSan.
- **Garbled input:** 600 garbled pcap and journal inputs gave no sanitizer report (both parsers).
- **`logbase.simapp`, on real `edgeagent-simapp` logs:**
  - Learned from 6 normal runs.
  - 3 held-out normal runs (one twice as long) were all `normal`.
  - Each of 7 faults showed its expected deviation:

    | Fault | Deviation |
    |---|---|
    | slow network stage | `spine_slow` |
    | crash at the tls stage | `spine_stopped` after I060 |
    | missing interface | E045, init stopped at the network stage |
    | expired certificate | E066 |
    | misleading network error | N145 |
    | memory leak | `rss_kib` rate out of range |
    | hung video thread | H190 |

  - This is a development check: the faults and the checker were written together. It is not a
    frozen held-out evaluation.
- **Board**, from the real journal of the simapp kit run as a transient unit:
  - Learned from 4 runs: a 30-step spine.
  - A normal run: `normal`.
  - A crash: init stopped after I060, 16 steps missing, with systemd's exit lines attached. The
    report is about 2 KB.
  - A misleading error: V175 and W002 (the previous run had crashed).

**What developing it on real logs fixed:**
- Run-length counters were range-checked, which gave false alarms on longer runs. They are now
  checked as rates.
- Shutdown steps were timed. Only init steps are timed now.
- A crash listed every remaining step. It is now one `spine_stopped`.

## Limits

- The baseline is per application version and configuration. A changed config line, for example a
  different interface name, is reported as new.
- One-off variation in the learning runs widens what counts as normal. A deviation that also
  happened in a learning run is not reported.
- Lines with free text that changes every run (random words, not numbers) become new templates.
- Detection only. Which subsystem to probe next, and why, is for agentd and the report.
