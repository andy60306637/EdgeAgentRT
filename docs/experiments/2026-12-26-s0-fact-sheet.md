# S0: does a text fact sheet help the 1.5B model? (development)

Date: 2026-12-26 (UTC+8). **Status: planned; this file, the tool and the inputs are committed before the first run.**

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
