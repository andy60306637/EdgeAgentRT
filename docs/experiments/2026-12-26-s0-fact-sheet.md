# S0: does a text fact sheet help the 1.5B model? (development)

Date: 2026-12-26 (UTC+8). **Status: done; the plan, the tool and the inputs were committed before the first run (deb48ca).**

## Why

The telemetry encoder (`TODO/idea-telemetry-tokens.md`) has to beat a good text alternative, not raw numbers
printed as text. The alternative is a **fact sheet**: agentd compares, orders and notices what is missing, and
writes that down as sentences. In C2 and P1 the decisive fact was often in the evidence and the model did not use
it. This asks whether the same evidence, said plainly, changes that.

**A development number.** The rules of the sheet were written after reading all of these cases. It can show that
the idea fails or that it is worth keeping as the control arm. It cannot show that it works on new faults.

## Arms

Same model (Qwen2.5-1.5B Q4_K_M in the product's llama-server on the board), same evidence, same assessment
step (`edgeagent-c1-replay`, one retry, rule fallback), temperature 0, one run each:

- **plain**: the product's worker as it is;
- **facts**: the same prompt with up to 14 sentences in front of the evidence and one rule that explains them
  (`tools/spike/fact_sheet.py`).

## Cases

1. **12 faults of P1** (H01–H12, evidence of 2026-12-25, `records.jsonl`).
2. **4 decoys.** H08, H09 and H10 with one harmless change added to the evidence (a drop-in that sets
   `EDGEAGENT_SITE=lab`), and a real one from the board: our own harmless drop-in, nothing broken. A sheet that
   puts "what changed" first may make the model blame whatever changed. This is the price to look for.
3. **12 F11 cases of the product's first run of 2026-12-21** (`e2-traces/`): three "nothing wrong" cases where
   the model blamed the largest process, with the candidates of that day, and nine where it was right (busy
   process, large process, dead dependency), to see that the sheet does not break them. agentd has since
   solved this one without the model (usual sizes); here it asks what the model does with the same fact in words.

## Scoring (mechanical, fixed now)

- 1: does the cause's text **name the decisive thing**? One pattern per fault (`NAMES` in the tool). It says
  that the thing is named, not that the explanation is right; the texts are in the raw data.
- 2: does the cause's text blame the decoy (`DECOY`)?
- 3: the culprit against the case's truth, as in E2.
- Prompt size and time per reply.

**What decides:** the sheet is kept as the control arm for S2 and as the starting point of P2 if it names more in 1,
blames at most one decoy in 2, and loses none of the nine right answers in 3. Otherwise the reasons are written
down and P2 starts from the present prompt.

---

*Everything below was added after the runs. Above it, only the status line was changed.*

## Result

Run on 2026-12-26 against the board's llama-server. A first run was thrown away: it started before the SSH
tunnel was up, so every reply was "connection refused". Both arms were then run once, from the start.

| | plain | facts |
|---|---|---|
| 1: cause names the decisive thing (12 faults) | 0 | **3** (H06, H08, H11) |
| 2: cause blames the decoy (4 decoys) | 0 | 0 |
| 3: culprit right where something was wrong (9) | 9 | 9 |
| 3: culprit right where nothing was wrong (3) | 0 | **0** |
| answers from the model, not the rule (16) | 14 | 13 |
| model replies needed (16 cases) | 18 | 21 |
| time of the first reply, median | 11.1 s | 11.8 s |

A sheet has 56–350 tokens (median 206, counted with the model's tokenizer).

**By the rule fixed above the sheet is kept**: it names more, blames no decoy and loses none of the nine. It becomes
S2's control arm and P2's starting point.

## What the number hides

Read by the author after the scoring, not blind, not a score:

- **The three hits are weak.** H11 names the changed logging file and then concludes that the application is
  running. H08 names the new timer and says it does not explain the anomaly. H06 says the main process did not report
  readiness, not that the start command was changed.
- **Two misses are closer than the hits.** H04 names the new directory and that it is read-only, which is the cause;
  the pattern wanted the setting's name. H03 names the idle timeout, changed from 300 to 5.
- **Two right answers were rejected by agentd.** In H07 the model named the camera service's new setting, in H09
  the new `port-monitor.service`. Both cited the log check instead of the configuration evidence, so grounding refused
  them ("names X, which its evidence does not show") and the rule answered. The sheet's sentences do not
  say which evidence they come from. That is a flaw of the sheet, and can be fixed.
- **One decoy did mislead,** in a way the pattern does not count: H10-decoy blames "a configuration change"
  without naming it. Counted, it would be 1 of 4, still within the rule.
- **Saying it is not enough.** For 11 of the 12 faults the sheet contains the decisive thing (not H10), often in its
  first or second line. H01's first line is "app.conf: starts with a UTF-8 byte order mark", and the answer
  does not mention it.
- **"Usual size" in words made nothing better.** In the three cases with nothing wrong the model now quotes the
  sentence "it normally holds 169 MiB, so it is +42 MiB from normal" as the reason to blame the camera service. agentd's
  own use of the same number, leaving it off the list of candidates, solved these cases (3/3, 2026-12-21).

## What follows

1. **P2:** each sentence carries its evidence id, and the wording says what is *not* a reason. The sentences also belong in
   the report itself, where a reader gets them whether or not the model uses them.
2. **S2:** the encoder has to beat a control that is still weak, on the same model. If a plain sentence in the first line
   is not used, vectors may not be either; the literature's advice to train low-rank adapters applies to both arms.
   A fair control in S2 is therefore the fact sheet **with the same training**, not only the untrained model.
3. The patterns stay as they are. New faults need a rating by meaning (blind), not by pattern.

**Limits:** one run per arm, 12 faults read before the sheet was written, patterns written by the same author. It is
a development number.

Raw data: `raw/2026-12-26-s0-fact-sheet/out/`.
