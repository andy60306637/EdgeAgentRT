# Architecture Decision Records

Each ADR: Context · Decision · Alternatives · Consequences · Evidence · Status.
Use [ADR-00-template.md](ADR-00-template.md). Accepting a decision does **not** mean its
performance benefit is verified; the Evidence section links to measured data when it exists.

| ADR | Decision | Status |
| --- | --- | --- |
| 01 | Embedded AI Agent Runtime as the product; diagnostics is a reference app | Accepted, text pending |
| 02 | Event-driven, not chat-driven | Accepted, text pending |
| 03 | C++ core + Python AI worker | Accepted, text pending (S07) |
| 04 | Adaptive model lifecycle | Accepted, text pending (S07) |
| 05 | Local-only inference, rule-only fallback | Accepted, text pending (S07) |
| 06 | Constrained ReAct | Accepted, text pending |
| 07 | Structured persistent memory (RAM + SQLite + local KB), no vector DB | Accepted, text pending |
| 08 | Thread-per-module with bounded queues | Accepted, text pending (S07) |
| 09 | Jetson-specific, no multi-SoC HAL | Accepted, text pending (S07) |
| 10 | Policy-driven autonomy | Accepted, text pending |
| 11 | Multi-layer recovery + graceful degradation | Accepted, text pending |
| 12 | Comprehensive system benchmark | Accepted, text pending |
| 13 | Automated benchmark framework | Accepted, text pending |
| 14 | Vertical-slice development | Accepted, text pending |
| 15 | 8–10 h/week budget | Accepted, text pending |
| 16 | Core engineering focus | Accepted, text pending |
| 17 | Name: EdgeAgentRT (RT = runtime, not hard real-time) | Accepted, name check pending |
| 18 | Public, Apache-2.0 | Accepted, pre-release review pending |
| 20 | [Headless Yocto image (OE4T meta-tegra) as the target platform](ADR-20-yocto-headless-platform.md) | Accepted |
