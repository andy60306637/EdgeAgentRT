# Evidence correctness: a manual spot check of the KPI

Date: 2026-12-24 (UTC+8). **Status: done; the KPI is not met (83.3 %).** Pre-registered in afccb65; the rater
changed, see "Deviation". This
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

## Deviation from the plan: an AI agent rated, not the owner

The plan names the owner as the rater and the KPI says "manual". On 2026-12-25 the owner decided to
have another AI agent rate the sheet and did so. The decision came before the rating, but it was written
down here only after the scoring. So:

- this is an **AI-rated** spot check. It does not replace a manual one, and nothing here measures how
  well this rater agrees with a person;
- the rater was **Google Gemini**, and it worked only in the rating folder outside the repository and did not
  see this repository (told by the owner on 2026-12-26; the version is not recorded). So it did not
  see this plan, the tool's source or the case labels. What it had besides the sheet in that folder is
  not logged;
- the labels, the sample, the pass mark and the scorer are the registered ones. The ratings were scored
  as received and not changed (`ratings.json`, SHA-256 `c2ec61df…`).

## Results

2026-12-25, 54 of 54 units rated, no "?":

| | Units | S | N | C | X | S share | Wilson 95 % |
|---|---|---|---|---|---|---|---|
| **All** | 54 | 45 | 9 | 0 | 0 | **83.3 %** | 71.3–91.0 % |
| Product (service and resource events) | 30 | 21 | 9 | 0 | 0 | 70.0 % | 52.1–83.3 % |
| C2 (application anomalies) | 24 | 24 | 0 | 0 | 0 | 100 % | 86.2–100 % |

**The KPI (≥ 95 %) is not met.** The upper end of the interval is below 95 % as well.

**What the 9 units are.** All are "not relevant": no evidence contradicts its sentence and no citation is
invalid. All are in reports answered by the model, on the service and resource path:

| Cited evidence | Units | What it shows |
|---|---|---|
| `get_service_dependencies` | 5 | an empty dependency list |
| `get_service_status` | 3 | another service, running normally |
| `get_service_logs` | 1 | normal lines of the service the event is about |

**Reading it.** The model cites evidence that was gathered but does not carry the sentence. The mechanical
check had already shown that 12 of 32 product claims cite every observation of their task. Grounding
checks the facts of a claim against what it cites; it does not ask whether each citation is needed.

**After the fact, not the KPI:** each of the 28 claims has at least one citation rated S (28/28), and 22 of
28 have only such citations. The sentences are supported; the citation lists are padded.

**How far the rater matters.** Seven of the nine N would have to become S to reach 95 % (52/54). In the other
direction, the rater marked two C2 units as borderline in its notes: S15 `1-E2`, where the probe says "normal"
but also that nothing listens on port 8443, and S17 `1-E1`, where part of the sentence has no support. A
stricter rater could label them C or N, so C2's 100 % is the lenient end.

## What follows

Not fixed here. As registered, a fix is a later change and is measured on new data. The candidate for
P2: agentd keeps only the citations that carry a fact of the sentence and lists the rest as "also
checked".
