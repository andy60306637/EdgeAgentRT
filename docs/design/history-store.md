# Task history and retention (T08)

Date: 2026-12-09. Plan §4.3 (L2 episodic memory). **Status: implemented** (`core/history/`).

## What it keeps

One SQLite file (`--history-db`, on the device `/var/lib/edgeagent/history.db`), written only by the
scheduler thread after each task:

| Table | One row per | Columns |
|---|---|---|
| `tasks` | finished task | task and event ids, wall time, event type, source, resource, outcome, who concluded (rule or model), fallback reason, category, side, confidence, cause (≤ 300 chars), duration, agentd version |
| `evidence` | observation | tool, origin (rule or model), status. The data stays in the report file |
| `actions` | recovery action | action id, tool, unit, status, code |

Indexes: wall time; (event type, resource, wall time).

## What reads it

- **The report's `history` section.** Earlier tasks of the same event type and resource in the last
  7 days: their count and the newest 3 (time, outcome, who concluded, category, cause). It is added
  after the task has concluded, so neither the rule nor the model sees it. History is a hint to the
  engineer ("the third time this week"), not evidence (plan §4.3: a past diagnosis never replaces new
  evidence).
- **`edgeagent-ctl history [--unit U] [--type T] [--last N] [--json]`**, root, read-only.

## Retention

At start and hourly, for both the history and the report files (`task-*.json` in `--report-dir`):

1. With a synchronised clock (systemd-timesyncd's flag), everything older than `--retention-days`
   (30) is removed.
2. Then the oldest go until each is under its cap: `--history-max-mib` (100) and
   `--reports-max-mib` (100).

30 days and 100 MiB are the plan's test configuration; the owner decides the product's values.
The age rule waits for a synchronised clock because a clock that jumped forward (C1 task B4 set it two
years ahead) would make every record look old. The size caps hold regardless of the clock.
The pruned history gives its pages back to the file system (`auto_vacuum = INCREMENTAL`, WAL
checkpoint).

## Failure behaviour

History is not on the critical path:

- **The file cannot be opened.** A `history_unavailable` trace record is written, and agentd runs
  without history.
- **A write fails.** A `history_write_failed` record is written, and the task's report is still
  written.

The audit log stays the record that recovery depends on (no audit record, no action; ADR-21). A
history failure never blocks an action, and a history success never permits one.

## Not done

- **Knowledge (L3).** Runbooks and fault knowledge as versioned files.
- **Using the history in the assessment.** For example, "this category was confirmed last time". It
  would need its own evaluation: a model can be pulled toward a past answer.
- **Structured fault fingerprints beyond (event type, resource).**
