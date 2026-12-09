# Architecture Decision Records

Each ADR: Context · Decision · Alternatives · Consequences · Evidence · Status.
Use [ADR-00-template.md](ADR-00-template.md). Accepting a decision does **not** mean its
performance benefit is verified; the Evidence section links to measured data when it exists.

| ADR | Decision | Status |
| --- | --- | --- |
| 01 | [Embedded AI Agent Runtime as the product; diagnostics is a reference app](ADR-01-agent-runtime-product.md) | Accepted |
| 02 | [Event-driven, not chat-driven](ADR-02-event-driven.md) | Accepted |
| 03 | [C++ core + Python AI worker](ADR-03-cpp-core-python-worker.md) | Accepted |
| 04 | [Adaptive model lifecycle](ADR-04-adaptive-model-lifecycle.md) | Accepted (implementation T06/T07) |
| 05 | [Local-only inference, rule-only fallback](ADR-05-local-only-inference.md) | Accepted |
| 06 | [Constrained ReAct](ADR-06-constrained-react.md) | Accepted |
| 07 | [Structured persistent memory (RAM + SQLite + local KB), no vector DB](ADR-07-structured-memory.md) | Accepted |
| 08 | [Thread-per-module with bounded queues](ADR-08-thread-per-module.md) | Accepted (implementation T01–T03) |
| 09 | [Jetson-specific, no multi-SoC HAL](ADR-09-jetson-specific.md) | Accepted |
| 10 | [Policy-driven autonomy](ADR-10-policy-driven-autonomy.md) | Accepted |
| 11 | [Multi-layer recovery + graceful degradation](ADR-11-recovery-and-degradation.md) | Accepted |
| 12 | Comprehensive system benchmark | Accepted, text pending |
| 13 | Automated benchmark framework | Accepted, text pending |
| 14 | Vertical-slice development | Accepted, text pending |
| 15 | 8–10 h/week budget | Accepted, text pending |
| 16 | Core engineering focus | Accepted, text pending |
| 17 | Name: EdgeAgentRT (RT = runtime, not hard real-time) | Accepted, name check pending |
| 18 | Public, Apache-2.0 | Accepted, pre-release review pending |
| 20 | [Headless Yocto image (OE4T meta-tegra) as the target platform](ADR-20-yocto-headless-platform.md) | Accepted |
| 21 | [Action helper runs as root in a strict sandbox (no polkit on the image)](ADR-21-action-helper-privilege.md) | Accepted |
| 22 | [Operator approval through agentd's control socket, root only](ADR-22-operator-approval.md) | Accepted |
