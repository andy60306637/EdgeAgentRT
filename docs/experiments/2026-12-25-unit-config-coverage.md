# Evidence coverage with `get_unit_config` (P1)

Date: 2026-12-25. Design: `docs/design/unit-config.md`. **Status: checklist frozen, starting point measured;
the tool is not written yet.**

**This is a development number, not a conclusion.** The 12 faults are C2's. Whoever wrote the checklist
and the design had read their labels.

## Method, fixed before the code

- **Checklist:** the key facts of each fault, taken from its label. *Required* facts identify the cause;
  *supporting* facts only exclude a wrong answer. There are 28 required facts over 12 faults. The file
  stays outside the repository with the labels.
  SHA-256 `a13e252bdebf4fb56c1ec0454debc5471935b80a0ffa10779ff309b424bbfd92`.
- **What is searched:** the observations the fixed workflow makes (origin `rule`), which is what the
  product gathers. Evidence the model asked for in C2's open mode does not count, and neither does what
  the assessment says.
- **Levels:** *covered* = all required facts found, *partly* = some, *missing* = none.
- **Scorer:** `tools/eval/evidence_coverage.py`. The checklist does not change after this commit. If a
  pattern turns out to be wrong, the result is reported as scored, and the correction next to it.
- **New run:** each fault injected once on the board, with `c2_eval.py`, the fixed workflow and the rule.

## Starting point: the C2 reports

24 tasks (12 faults, 2 runs each):

| Covered | Partly | Missing | Required facts found |
|---|---|---|---|
| 0/24 | 20/24 | 4/24 (H02, H10) | 22/56 |

- The symptom is nearly always in the evidence. The cause is in none.
- This is stricter than C2's own table (3 faults "yes"), which looked for one decisive string per
  fault. In H01, for example, the parse error at line 1 is there, but not the byte order mark that causes
  it.
- It replaces the "2/12" in the TODO, which was never measured.

One pattern was corrected before the freeze: H11's first fact asked for at least 9 missing init
steps, and one run has 5. The missing lines are in the evidence of both runs.
