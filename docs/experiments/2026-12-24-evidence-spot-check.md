# Evidence correctness: a manual spot check of the KPI

Date: 2026-12-24 (UTC+8). **Status: pre-registered (afccb65); replay done, rating pending.** This
file and the tool were committed before the C2 replay below was run and before the sample was drawn
with the registered seed. The sections up to "Commands" are unchanged since then.

## Why

The KPI table (plan, `docs/benchmark-report.md`) has "Evidence correctness: ≥ 95 % in a manual spot
check". The benchmark report says it was not measured as defined; only proxies exist (grounding
accepted no wrong model answer in E2 held-out v2, v4 and v5). It is the last open item of P0
(`TODO/next-phase-2027-06.md`).

## What is measured

- **Claim:** a sentence of a report that cites evidence.
  - Service and resource events (the E2 path): each hypothesis of the final report, i.e. the
    sentence agentd writes, with the evidence ids the model or the rule cited.
  - App anomalies (the assessment path): the most likely cause, and each ruled-out cause.
  - Reproduce steps and next checks cite nothing and are not rated.
- **Unit:** one claim × one evidence it cites (an id cited twice by one claim counts once).
- **Labels**, given by the rater for each unit:
  - **S, supports:** the evidence has specific content that supports the sentence (at least one of
    its main facts), and nothing that contradicts it.
  - **N, not relevant:** the evidence exists, but nothing in it supports the sentence (for
    example, background data).
  - **C, contradicts:** the evidence has content that says the opposite.
  - **X, invalid:** the evidence does not exist, is empty, or is only an error.
  - **?, cannot tell:** with the reason in the note.
- The rater judges whether the evidence supports **the sentence as written**, not whether the
  sentence is the true cause. A wrong cause that its evidence does show counts as S.
- **KPI = S / all units.** "?" counts as not supported. **Pass: ≥ 95 %.** Reported with the Wilson
  95 % interval.

## Population: the current build

The build of 5e07610: agentd `10bf87aa`, `planner.py` `670958eb`, the product model
(Qwen2.5-1.5B Q4_K_M through `edgeagent-llm`).

1. **Product:** the 32 reports of held-out v5 F08–F11, fixed condition, run on the board on
   2026-12-21 (`raw/2026-12-21-g-h-usual-sizes/product-final/`).
2. **C2:** C2's 24 recorded evidence sets (`benchmarks/results/c2-heldout-20261218/fixed-in.jsonl`)
   replayed on the board with this build's `edgeagent-c1-replay` and the product model, run once
   after this commit. Output: `raw/2026-12-24-evidence-spot-check/c2-replay.jsonl`.
   - These are out-of-script faults on the assessment path, where the model writes free text.
   - Every record enters, whatever its source: a rule fallback is a product report too.
   - The replay is not rerun to change its answers. If the run fails as a whole (board or server
     problem), it is repeated and the failure is reported.

## Sample

- Seed **20261224**. `random.Random(seed)`: `sample` 10 of the sorted product ids, then, from the
  same generator, 10 of the sorted C2 ids; then `shuffle` the 20. Items are named S01–S20.
- The sample depends only on the seed and the ids, not on what the reports say.
- Every unit of the 20 reports is rated. A dry run of the tool (seed 1, on the C2 answers of the
  older build; deleted, not looked at as data) gave 55 units for 20 reports.

## Rater and blinding

- The rater is the owner. The sheet is in `~/evidence-check/`, outside the repository (like the C2
  rating pack).
- Hidden: the report's source (rule or model), its grounding result, the case id, the fault, the
  expected answer and whether the report was right. Evidence ids are renamed E1, E2, ….
- Not hidden: the wording (the rule's sentences on the assessment path read like templates), and
  the owner wrote C2's faults and rated its reports in C2.
- Ratings are not changed after scoring.

## Mechanical check (whole population, no rater)

- Does every cited id name an observation of the same task? How many claims cite every
  observation of their task?
- **Prediction: 0 invalid ids.** Both paths drop or reject unknown ids by construction
  (`evidence_must_exist` in the task runner; `evidence_exists` in the assessment check), so this
  checks the construction, not the model.
- Dry run on the data at hand: product 102 references, 0 invalid, 12 of 32 claims cite every
  observation; C2 with the older build 60 references, 0 invalid, 7 of 44.

## Analysis

- The KPI overall; by population (product, C2); by source (rule, model) and by tool, after
  unblinding.
- Every unit not labelled S, with its claim, tool and the rater's note.
- If the KPI is below 95 %, it is reported as not met. Causes are read from the units not labelled
  S. A fix is a later change and is measured on new data, not on this sample.

## Limits

- About 55 units: the interval is wide. It is a spot check, as the KPI says.
- One rater, who is also the owner.
- The product population is held-out v5, a regression suite of known fault families.

## Commands

```
python3 tools/eval/evidence_spot_check.py check --product DIR --c2 c2-replay.jsonl --c2-in fixed-in.jsonl
python3 tools/eval/evidence_spot_check.py build --product DIR --c2 c2-replay.jsonl --c2-in fixed-in.jsonl --sheet ~/evidence-check
python3 tools/eval/evidence_spot_check.py score --product DIR --c2 c2-replay.jsonl --c2-in fixed-in.jsonl --ratings ~/evidence-check/ratings.json --json results.json
```

`DIR` holds `results.jsonl` and `traces/` (unpack `product-final/traces.tgz`).

## Run (2026-12-24)

- **C2 replay**, on the board after afccb65: `edgeagent-c1-replay` `37d6fd5a` (built with agentd
  `10bf87aa`), `planner.py` `670958eb`, the input's sha256 `c7989d90…`. agentd's daemon stopped,
  `edgeagent-llm` running. One run, 24/24 records: 23 answered by the model, 1 by the rule after
  the model's answer was rejected. Raw: `raw/2026-12-24-evidence-spot-check/c2-replay.jsonl`,
  `c2-replay.log`.
- **Mechanical check** (`check.txt`), prediction met:
  - product: 32 claims with citations, 102 references, **0 invalid ids**; 12 of 32 claims cite
    every observation of their task;
  - C2 replay: 41 claims with citations, 57 references, **0 invalid ids**; 7 of 41 cite every
    observation.
- **Sheet:** 20 reports, 54 units, built with the registered seed in `~/evidence-check/`; handed
  to the owner.

## Results

(after the rating)
