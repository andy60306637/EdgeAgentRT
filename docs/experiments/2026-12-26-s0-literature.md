# S0: has someone done the telemetry encoder already?

Date: 2026-12-26 (UTC+8). **Status: done.** A focused search (about 15 queries), not a systematic review.

## Answer

**The idea as first written is not new.** "Treat telemetry as a modality: an encoder and a projector turn it into
vectors that a language model reads next to the text" has been published for cloud failures, for logs, for
networking and for medical sensors. In October 2026 it was also shown running fully on a phone with a 1B model.
We should not claim it.

**What we did not find** is the same thing for one embedded Linux device diagnosing itself: processes, services
and log templates of the host as the input, a model small enough to share 4 GB with the product it watches, and
conclusions that must still cite text evidence. That is a narrower claim, about a system and its
evaluation, not about a new method. "Not found" in a search of this size is not proof that it does not exist.

**The comparison is the more useful contribution.** The papers below compare their encoder with raw numbers
printed as text. We found none that compares, for fault diagnosis on a small model, an encoder with **sentences
a program derived from the same data**. One benchmark suggests that this is where much of the gain is.

## What is closest

Read = the paper's text was read for the points listed; abstract = only the abstract or a search excerpt.

| Work | What it does | Same as ours | Different |
|---|---|---|---|
| [TimeRAG](https://arxiv.org/abs/2601.04709) (2026-01), read | patches of cloud performance metrics → one token each → encoder into the embedding space of a frozen LLM, plus retrieval of past incidents | metrics as vectors, LLM frozen, root cause | cloud, 4 × A100; a 235B model makes the patch tokens and a 7B model diagnoses; multiple-choice questions, best 48.75 %; the authors name real-time deployment as open |
| [SCALER](https://ieeexplore.ieee.org/document/11670047/) (ICWS 2026), abstract | encoders for metrics, logs and traces aligned with fault texts through an LLM | several telemetry types, one shared space | which service is at fault in a microservice system; model and hardware not seen |
| [LogLLM](https://arxiv.org/abs/2411.08561) (2024, v6 2026-10), read | BERT turns each log line into a vector, a projector feeds Llama-3-8B, 4-bit training | a vector per log line instead of text | answers normal or anomalous, no explanation; 8B |
| [NetLLM](https://arxiv.org/abs/2402.02338) (2024), read | encoders for network measurements, frozen LLM, low-rank matrices | system measurements as input vectors | decides (bitrate, scheduling), does not diagnose |
| [OpenTSLM](https://arxiv.org/abs/2510.02410) (2025), read | time series and text in Llama/Gemma 270M–3B, with a written rationale | small models, soft prompt, free text out | ECG, sleep, movement |
| [PocketTSLM](https://arxiv.org/abs/2610.21308) (2026-10), read | OpenTSLM's soft-prompt variant with Llama-3.2-1B on an iPhone | **on the device, 1B, vectors injected past the tokenizer** | medical signals; bf16, no quantised model tested; up to 4.2 GiB |
| [ChatTS](https://arxiv.org/abs/2412.03104) (2024), read in part | encoder trained on synthetic series with generated descriptions | how to get training data | 14B, not diagnosis |
| [NeSy-Edge](https://arxiv.org/abs/2603.21145) (2026-03), read in part | logs → events → symbolic causal graph on an edge node, Qwen3-0.6B locally, within about 1.5 GB | edge, small local model, rules first | text only; a cloud model makes the final diagnosis |
| [Fault-Free Profiles](https://arxiv.org/abs/2611.02416) (2026-11), read | a 4B model for root causes; writes next to each signal how often it is flagged in normal operation | small model, "what is normal" from normal runs | text only, microservices |

## What the papers say about our design

1. **A frozen model may not be enough.** OpenTSLM and PocketTSLM train low-rank adapters (LoRA) as well as the
   encoder. NetLLM does too. Our S2 plan has "LoRA if needed"; it should be planned for, including how to ship it
   next to a Q4 model. The host test of 2026-12-25 trained an encoder through the frozen model, but only on a
   toy task.
2. **The text control must be good.** In [MMTS-Bench](https://arxiv.org/abs/2602.08588) (read), encoder
   type and depth hardly mattered, the size of the language model mattered most, and a text prefix with
   statistics of the series mattered a lot: the same encoder model scored 0.24 without it and 0.59 with it on
   one task, 0.21 and 0.46 on another, and about the same on a third (0.37 and 0.38). So the encoder arm must
   also get the fact sheet, and "encoder + facts" has to beat "facts".
3. **Raw numbers as text are a weak opponent.** OpenTSLM's fine-tuned text baselines reach at most 9 % F1 on
   sleep staging against 70 % with the encoder. PocketTSLM saves 12 times the tokens. Beating raw numbers
   would show nothing new.
4. **Saying what is normal helps small models.** With an off-the-shelf Qwen3-4B, Fault-Free Profiles found that
   76 % of the runs it studied justified the answer with a large anomaly score, and that putting the normal frequency next to
   each signal (and sorting by it) raised accuracy before any training. That is our problem H of 2026-12-21
   (the largest process is blamed) and the usual-size fix, found independently. It belongs in the fact sheet.
5. **Rules that choose the evidence can hide it.** [Free to Look](https://arxiv.org/abs/2610.35767)
   (2026-10, read in part): simple harnesses in which the model chooses what to read beat hand-made agents,
   because a fixed procedure can skip the decisive evidence. That was with large models; our 1.5B model chose its
   tools correctly in 10 of 32 cases (E1). But it is the same failure as C2's, and an argument for wide input,
   which is what the encoder is for.
6. **Nobody we read keeps the claims checkable.** The papers score answers. None ties each sentence to a piece of
   evidence that a program can check. Our mix (vectors to notice, text evidence to cite) stays the distinctive
   part.

## What changes

- **Wording** (TODO, plan, any public text): not "the first to give system telemetry to an LLM as a modality",
  but: *a 4 GB embedded device that diagnoses itself with a telemetry encoder, tested against program-written
  facts, with every conclusion tied to text evidence.*
- **S2's gate** is "encoder + facts" against "facts". It stays, and the literature says it is a hard one.
- **S2 plans for LoRA** from the start.
- **The fact sheet comes first.** It is cheap, it is the control arm, and it may turn out to be the better product.

## Limits

- Search engine results and arXiv; paywalled papers only by abstract. Terms searched: soft tokens, projector, soft
  prompt, time-series language model, log encoder, root cause, edge, on-device, Jetson, observability.
- Most of these are preprints, and the numbers are the authors' own.
- The field moves quickly: three of the closest papers are from October and November 2026. **Repeat the search
  before S2 starts and before anything is published.**
