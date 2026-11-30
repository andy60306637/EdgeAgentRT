# 2026-12-01: llama-server memory growth (`--cache-ram`) and lazy worker start

Two follow-ups from the E2 v2 held-out run (`2026-12-01-e2-p0-heldout.md`):

- (b) the ai-worker's interpreter start-up appeared in the rule's CPU evidence;
- (c) llama-server RSS grew from 411 to 848 MiB over about 140 requests.

## Setup

| Item | Value |
|---|---|
| Board | Jetson Orin Nano 4GB, `edgeagentrt-image`, original PSU |
| Model | Qwen2.5-1.5B-Instruct Q4_K_M, `-ngl 99 -c 4096 -np 1 --jinja` |
| llama.cpp | 1.1.0-dev, build 12843 (commit `918fe468db`) |

## (c) `--cache-ram`: what grows, and what it buys

In this llama.cpp build, `--cache-ram` (the host-RAM prompt cache) **defaults to 8192 MiB**, which is more than
the board's 3.6 GB of RAM. In practice that means no limit.

**Method.** `benchmarks/runner/e3_llama_cache_ram.py` rebuilds the 77 reasoning requests of the 35 E2 v2
model-condition traces:

- each request is rebuilt from the event, the tool results recorded before it, its phase and the last rejection;
- prompts are 3.1–3.9 kB, the same as production.

The requests are replayed twice (154 requests) against a fresh server for each setting, using
`benchmarks/scenarios/e3_cache_ram.sh`. Page cache is dropped before each server start. After every request the
script samples three things:

- llama-server VmRSS and RssAnon;
- system MemAvailable;
- latency, plus a fingerprint of the answer.

| Setting | llama-server RSS start → end | RssAnon growth | MemAvailable start → end | Median / p90 latency | Same answer as default |
|---|---|---|---|---|---|
| default (8192 MiB) | 406 → **864 MiB** | +442 MiB | 1732 → 1272 MiB (**−460**) | 3233 / 3560 ms | — |
| `--cache-ram 256` | 408 → 738 MiB | +314 MiB | 1733 → 1407 MiB (−326) | 3232 / 3556 ms | 153/154 |
| `--cache-ram 0` | 406 → **500 MiB** | +78 MiB | 1729 → 1635 MiB (**−94**) | 3234 / 3544 ms | 153/154 |

### Mechanism, from the traces and server logs

- **Growth comes in ~33 MiB steps.** That is one saved prompt state: ~1000 tokens of KV cache for this model.
  - With the cache on, steps happened on alternate requests at n = 21–39, then once more around n ≈ 110–116.
  - With `--cache-ram 0` there were no steps larger than 30 MiB. The remaining +94 MiB comes in the first ~80
    requests (compute buffers, allocator), then RSS stays flat at 500 MiB.
- **`--cache-ram 256` evicts, but RSS does not fall back.**
  - The server logged 12 "removing oldest entry (size ≈ 33 MiB)" events.
  - RSS still ended 330 MiB above start, more than the limit. Freed host memory is not returned to the system,
    so the limit bounds the cache's logical size, not the process's footprint.
- **In the default run growth stopped near 864 MiB,** with no evictions logged. The reason was not verified. On a
  longer or more varied workload it is not safe to assume it stops there.
- **The cache bought no speed.**
  - Latency was the same in all three settings, to within 2 ms at the median.
  - Server logs show why. The slot's own KV cache already reuses the shared system-prompt prefix, so only
    ~335 new prompt tokens are evaluated per request, in about 0.4 s. Most of the ~3.2 s is constrained
    generation.
  - The cross-prompt RAM cache helps only when an earlier full prompt is repeated, and agent prompts are not:
    each carries fresh evidence. In the second replay pass, every prompt was a repeat, and latency still did not
    change.
- **Answers barely change.** One request out of 154, number 114, gave a different diagnosis with the cache off,
  identically for `0` and `256`. This is consistent with numerical differences between a restored and a
  recomputed KV state. Both answers were diagnoses.

### Decision (recorded in ADR-04)

- **Run llama-server with `--cache-ram 0`.** On this workload it saves about 360 MiB of RAM over a few dozen
  requests, which is roughly 10 % of the board, at no latency cost.
- **Admission and eviction (T06/T07) should budget llama-server at ~500 MiB RSS** for this model and context
  size, not at the ~410 MiB start value.
- **Memory baselines** (E2 F02 sizes, E3, E4) are to be measured with `--cache-ram 0` from now on.

## (b) Lazy worker start

`SpawningChannel` (`core/ipc`) starts the ai-worker at the first model exchange instead of at task start. With
rule-first evidence the rule's tools have already run by then. agentd traces `worker_started` with the PID, and
all worker records now carry the correlation id. The integration test `s06.rule_first` checks that the worker
starts after the first tool finishes.

On the device, the 10 F01 cases of the v2 set were rerun. These cases were already seen, so the rerun checks
evidence hygiene only, not accuracy. `--cache-ram 0` was used.

| | v2 (worker at task start) | Lazy start |
|---|---|---|
| ai-worker `python3` in the rule's CPU evidence | 10/10, at 10–11 % of one CPU | **0/10** |
| Worker started after the first tool (trace) | — | 10/10 |

One `python3` at 0.0 % remains in the list. It is the benchmark runner `e2_p0_eval.py`: a constant PID, already
present as PID 4070 in v2. It is not part of the agent.

**Side observation, not a held-out result.** With the worker gone from the evidence, the model's F01 answers that
named a second process now named llama-server at 0 % instead of python3. 7 of 10 were again rejected as
contradicted and fell back to the rule, against 4/10 in v2. The model's habit of listing two processes is the
issue, not the evidence. This feeds into grounding v3 and the M3 work. It is not counted as an accuracy change,
because these cases are no longer held-out.

Raw data:

- `docs/experiments/raw/2026-12-01-e3-cache-ram/`: per-request samples and server logs for each setting;
- the lazy-start traces are not kept, because they reuse seen cases.
