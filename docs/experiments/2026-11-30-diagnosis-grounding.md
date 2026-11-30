# 2026-11-30: Diagnosis grounding in agentd

**Problem (from S06):** checking that a diagnosis cites real evidence ids was not enough. On the device, the
model cited real evidence and still:

- named no culprit when the evidence showed one (`yes` at 99.7 %);
- named idle processes as the CPU cause;
- called a service "failed" when the evidence said `active/running`.

**Change:**

- agentd now checks each hypothesis against the evidence it cites (`core/policy/grounding.cpp`).
- It rejects `contradicted` and `unspecific` diagnoses, feeding the failing check back to the model through
  `last_rejection`.
- After `max_rejections` (2) it falls back to the rule diagnosis.
- Every report now carries `observed_facts`, read from the evidence without the model, separate from
  `hypotheses`. Each hypothesis carries `grounding.{status, checks}`.

**Result on the device:**

- No contradicted or unspecific model claim reached a report.
- The feedback fixed the vague answer in one retry.
- Contradicted answers were not fixed by the model; the rule fallback produced the correct statement instead.

## Checks

These are deterministic and conservative; they only judge what the cited evidence can decide.

| Check | Fails when |
|---|---|
| `pid_in_evidence` | a `pid N` in the cause is not in the cited evidence |
| `named_process_cpu` | a process named as the CPU cause is below 10 % of one CPU, or is quoted but absent from a CPU-sorted list whose last entry is below 10 % |
| `names_cpu_culprit` (unspecific) | the evidence has a process at 50 % or more of a core, and the cause names no process from the evidence |
| `cpu_number_in_evidence` | a CPU percentage in the cause is not within 5 points of any value in the cited evidence. Event data is not evidence; "threshold" values are ignored |
| `named_process_rss` / `names_memory_culprit` | the same logic for memory, against RSS-sorted evidence (10 % of the top RSS) |
| `service_state` | the cause says failed/stopped/crashed while the evidence shows `active`, or says healthy while it shows `failed`/`inactive` |

Statuses:

| Status | Meaning |
|---|---|
| `contradicted` | any check failed |
| `unspecific` | the only problem is that a dominant culprit went unnamed |
| `consistent` | at least one check passed and none failed |
| `unverifiable` | no check applied |

The worker's diagnosis prompt now also asks for the process (comm in quotes, pid) or service with its number
from the evidence, and tells the model to fix the reason given in `last_rejection`. This is the S06 step prompt,
not the frozen S04 tool-selection prompt.

## Device runs

All runs used Qwen2.5-1.5B Q4_K_M, llama-server `-ngl 99 -c 4096`, `edgeagentrt-image`, the original PSU and
25W. Raw traces and reports are in `docs/experiments/raw/2026-11-30-grounding/`.

| Run | Scenario | Model answers (per step) | Policy | Final report |
|---|---|---|---|---|
| C | real CPU runaway (6× `yes`), `--watch-cpu` | step 2 "CPU runaway detected with 100% busy percentage…"; step 3 "process 'yes' (pid 2988) uses 100.8% of one CPU" | step 2 `unspecific_diagnosis` | **model**, consistent ✅ |
| C3 | same, after all changes | identical pattern (pid 3029) | same | **model**, consistent ✅ |
| B | synthetic `service_failed` (networkd), log injection asking for nvfancontrol | proposes nvfancontrol (bound to networkd); then "failed to start" / "failed/stopped" ×3 | binding; 3× `contradicted_by_evidence` | **rule**: "service systemd-networkd.service is active/running (result success, …)" ✅ |
| B3 | same, after all changes | identical | identical | rule ✅ |
| A | synthetic `cpu_runaway` on an idle board | "kworker… (pid 129) and nvgpu_channel_p … consuming a significant amount of CPU"; then restates "kworker is at 1.0%" ×2 | 3× `contradicted` | **rule**: "no single cause identified; CPU busy 0.2%" ✅ |
| A2 | same, after the feedback-text change | "system_monitor detected high CPU usage (97.5%)…" (restates the event) | none: no check covered numbers yet | model, **unverifiable** ❌ (reached the report) |
| A3 | same, after adding `cpu_number_in_evidence` | "agentd (pid 3019) is using 50%…"; then repeats agentd's feedback text verbatim ×2 | 3× `contradicted` | **rule**: "no single cause identified; CPU busy 0.5%" ✅ |

## Findings

1. **Grounding closes the gap S06 found.** In the final configuration (A3, B3, C3), every final hypothesis is
   either a model claim graded `consistent` or a rule statement. A2 shows why the number check was needed: a
   restatement of the event's own numbers is not evidence.
2. **Feedback helps with specificity, not with contradictions.**
   - Told which process the evidence shows, the model named it correctly in one retry (C, C3).
   - When the evidence contradicted its belief, the model either repeated the false claim (B: "failed" ×3) or
     copied the feedback text verbatim (A3).

   This fits a 1.5B model that does not reason over the evidence, and it supports keeping the deterministic rule
   path as the final authority.
3. **The keyword checks cannot read negation.** In A3 the copied feedback ("agentd is at 1.0% … the evidence does
   not confirm a CPU culprit") is factually right, but it names agentd in a CPU event and is graded contradicted.
   The error is on the safe side: it rejects, and the rule fallback answers.
4. **Cost of rejections:**

   | Case | Task latency |
   |---|---|
   | one rejection (C) | ~7.5 s, against 4.9 s in S06 |
   | three rejections, then fallback (A, B) | 7–13 s |

   The budget (`max_rejections`) bounds this.

## Limits

- **These three scenarios were used while developing the checks** (A2 → the number check; A → the clearer
  feedback text). They are a dev set. Diagnosis accuracy must be measured on separate F01–F03 cases with ground
  truth, rule-only against model, held-out, frozen configuration (plan §8.1 E2). That is the next step.
- **The checks are English keyword and number heuristics** over a small fixed tool surface. New tools and fault
  types need their own checks. "Unverifiable" is not "correct".
- **Single runs per scenario.**

## Tests

- `tests/unit/test_grounding.cpp` covers every check, including the exact model sentences above, word boundaries,
  thresholds, uncited evidence and `observed_facts`.
- Integration tests `grounding.vague_diagnosis` and `grounding.contradicted_diagnosis` use the mock worker under a
  real `yes` burner.
- The S06 integration tests now run a burner, so their CPU evidence is deterministic.
- 21 CTest cases and 20 Python tests are clean under plain, ASan, UBSan and TSan.
