# ADR-05: Local-only inference; rule-only fallback

- Status: Accepted
- Date: 2026-11-30 (decision 2026-11-25; text and evidence S07)

## Context

The device must keep diagnosing when it is offline, when the network is the fault being diagnosed (F05), and
when it must not ship logs or system state to a third party. A cloud model would make the most important
failures, such as loss of connectivity, undiagnosable. It would also add a data-exfiltration path and a
dependency on an external service.

## Decision

- **Local only.** All inference is local: llama.cpp `llama-server` on the device, bound to `127.0.0.1`, with GGUF
  weights stored on the device, pinned by sha256 and licence.
- **No fallback to the cloud.** There is no cloud API and no cloud fallback, not even optionally.
- **Rule-only when the model is unavailable.** If the model is missing, failed, too slow, or denied by resource
  admission, agentd runs the **rule baseline**: a deterministic evidence tool per event type plus a rule
  diagnosis. The task still ends with a report.
- **The v1.0 gate needs real local inference.** If a small model is not good enough, the limitation is reported;
  the project does not switch to a cloud model to pass (plan §5.3).

## Alternatives considered

- **Cloud fallback when the local model fails:** better answers, and a common pattern. Rejected: it breaks the
  offline requirement exactly when it matters (network faults), and leaks device data.
- **A cloud model for development only:** convenient, but the results would not transfer. Every measurement must
  come from the model that ships.

## Consequences

- **Model size is limited** by about 1.8 GB of headroom after loading (ADR-04). S04 showed that a 0.6B model is
  not usable for tool selection; 1.5B is the current baseline.
- **The rule baseline is a first-class component, not a stub.** It is tested on every failure path, and it is the
  comparison baseline for E2.
- **Weights are not committed to the repo.** Download source, sha256 and licence are recorded per experiment.

## Evidence

- **Everything ran locally.** S03/S04/S06 used only the on-device llama-server on localhost. The only network use
  was downloading the weights beforehand (Qwen official GGUFs, Apache-2.0; sha256 in the S04 write-up).
- **The rule baseline works and can win.** In S06 on the device, under the same CPU runaway, the rule path named
  `yes` (pid 2388, 99.7 %) in 1.0 s. The local model took 4.9 s and gave a generic cause
  (`docs/experiments/2026-11-30-s06-vertical-slice.md`).
- **Fallback coverage:** the 9 S06 integration tests.
