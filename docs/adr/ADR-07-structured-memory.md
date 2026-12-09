# ADR-07: Structured persistent memory (RAM + SQLite + local files), no vector database

- Status: Accepted (L1, L2 implemented; L3 not yet)
- Date: decided in the project plan v2.0; text written 2026-12-09

## Context

The agent should remember what happened ("the third time this week") and what is normal for the
application. A vector database and embedding model would cost memory and a second model on a 4 GB
device. Retrieval by similarity also adds a new way to be wrong, a past answer pulling the
assessment.

## Decision

- **L1 working memory (RAM):** per-task evidence with ids, bounded in size, discarded with the task.
- **L2 episodic memory (SQLite, `core/history`):** one row per task, with its evidence and actions.
  Retention is by age (only with a synchronised clock) and by size. Lookup is by event type and
  resource. It is shown to R&D in the report's `history` section, added after the assessment,
  and it is **never fed to the model** until an evaluation shows that it helps
  ([history-store](../design/history-store.md)).
- **Learned baselines (files):** the application's normal log (`edgeagent-logbase`) and its
  connections, versioned with the application.
- **L3 knowledge:** runbooks and fault notes as versioned local files. Not done yet.

## Alternatives considered

- **A vector DB with embeddings.** It costs memory and another model, and it is hard to evaluate. Can
  be revisited if structured lookup proves too weak.
- **No persistence.** Then every incident looks like the first one.

## Consequences

- The history is a hint for engineers, not evidence. A history failure never blocks a report or an
  action (fail open for history, fail closed for audit).
- Using history inside the assessment is a separate, future decision that needs its own held-out test.

## Evidence

`history.store`, `daemon.history` tests. On-device use from the T08 deployment (2026-12).
