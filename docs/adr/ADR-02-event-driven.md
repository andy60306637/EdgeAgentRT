# ADR-02: Event-driven, not chat-driven

- Status: Accepted
- Date: decided in the project plan v2.0; text written 2026-12-09

## Context

Nobody is chatting with a device in the field. Faults arrive as resource pressure, failed units,
log deviations and broken connections, often in bursts, sometimes at night. Keeping a model resident
in case someone asks costs about 0.5–1 GB of a 4 GB device.

## Decision

agentd reacts to events from its own monitors (resources, systemd units, the application's log
against its baseline, connections) and from a private FIFO. Events go into one bounded priority queue
with coalescing, and a single scheduler thread runs one task at a time. The model is started only
when a task needs it (ADR-04). A human enters through `edgeagent-ctl`, to approve an action or to ask
for an investigation of a configured application, and nothing else.

## Alternatives considered

- **A chat or CLI agent with a resident model.** Natural for development, wrong for an unattended device.
- **Cron-style periodic analysis.** It misses short faults and wastes inference when nothing happened.

## Consequences

- Backpressure must be explicit: capacity, coalescing, priority eviction and counted drops.
- Detection is the rules' job. If no monitor raises an event, nothing is investigated. C2 measures how
  often that happens for faults outside the script (D), and the operator path covers the gap.

## Evidence

Storm handling: `daemon.storm`; M2 on device (971 overflows traced in one storm, queue never above
capacity). C1: 33/33 faults detected, 0/19 false events.
