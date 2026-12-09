# ADR-01: An embedded AI agent runtime is the product; diagnostics is the reference application

- Status: Accepted
- Date: decided in the project plan v2.0; text written 2026-12-09

## Context

An LLM on a 4 GB edge device competes with the device's real job for memory, GPU and attention. The
hard part is the system around the model. When should it run? What may it see and do? What happens
when it is wrong, slow or missing? A diagnostics app written straight on top of a model would hide
those questions inside one application.

## Decision

Build the runtime first: event intake, scheduling, typed tools, grounding, policy, recovery, model
lifecycle, health and history. Diagnostics of an embedded application (anomaly → evidence → R&D
report → policy-gated recovery) is the first application on top of it, and the one everything is
measured with.

## Alternatives considered

- **A diagnostics tool with an LLM inside.** Faster to demo, but the runtime questions are answered
  ad hoc and cannot be measured separately.
- **A general-purpose agent framework on the device** (a cloud-style agent runtime). Its context sizes,
  dependencies and process model do not fit 4 GB, and E1 is meant to measure that gap.

## Consequences

- Runtime properties are measured on their own (idle cost, queue behaviour, lifecycle, coexistence),
  separately from diagnosis accuracy.
- Diagnosis quality is reported honestly even where the model loses to rules (E2, C1). The runtime is
  still useful with the model switched off.

## Evidence

M2 idle cost and queue ([m2-daemon-on-device](../experiments/2026-12-01-m2-daemon-on-device.md)),
E3 lifecycle, E2/C1 diagnosis results (see the README's table).
