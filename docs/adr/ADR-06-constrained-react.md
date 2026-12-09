# ADR-06: Constrained ReAct: the model chooses tools inside limits set by C++

- Status: Accepted, with the defaults changed by evidence (see Evidence)
- Date: decided in the project plan v2.0; text written 2026-12-09

## Context

A ReAct loop lets the model decide what to look at next. On a 1.5B model the loop is unreliable: it
repeats calls, invents arguments and cites evidence that does not exist. Without a loop, though, the
agent can only follow a script.

## Decision

The model may choose tools, but agentd owns the loop:

- **A static, typed, read-only tool registry.** In open mode the model sees a catalog of allowed
  values. Probe targets come from the application's configuration, never from the model.
- **Limits enforced in C++:**
  - the number of steps (open mode at most 8; 4 in C2);
  - a time limit for each step and for the task;
  - a deadline reserved for the assessment;
  - output in a JSON schema;
  - bounded retries.
- **Duplicates and held evidence are refused**, and the reason is passed back to the model.
- **Grounding of the final assessment** (ADR-10): an answer that is not grounded falls back to the rule.

The fixed workflow is a mode of the same runtime. The rules choose the tools, and the model only
assesses.

## Alternatives considered

- **Free ReAct** with arbitrary shell or file access: unacceptable on a device (T1, T3 in the threat model).
- **Fixed workflow only:** safe, but it cannot follow a fault the rules did not foresee.

## Consequences

- With the product's 1.5B model, the fixed workflow plus model beat free tool choice on the harder
  fault families. The default is therefore fixed, and open mode is an evaluation configuration until
  C2 shows otherwise.
- Every model step is traced: request, reply, rejection and its reason.

## Evidence

E2 F08–F11 held-out: rule 44 %, model choosing tools 53 %, fixed workflow plus model 69 %
([m3-e2-f08-f11](../experiments/2026-12-01-m3-e2-f08-f11.md)). C2 open mode: in progress
([c2](../experiments/2026-12-05-c2-out-of-script-anomalies.md)).
