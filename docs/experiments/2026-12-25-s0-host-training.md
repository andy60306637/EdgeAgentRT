# S0 host half: can a 6 GB GPU train the telemetry encoder?

Date: 2026-12-25 (UTC+8). **Status: done. Yes, with 4-bit weights and fp32 computation.** A feasibility
check for `TODO/idea-telemetry-tokens.md` §5 S0, not a pre-registered experiment. The board half is
`2026-12-24-s0-embd-spike.md`.

**It says nothing about usefulness.** The telemetry here is synthetic and the task is easy on purpose. It
shows that the memory suffices and that a gradient reaches the encoder through the frozen model.

## Setup

GTX 1660 SUPER (6 GB, Turing, no bf16), driver 595.112.07, PyTorch 2.14.1. `tools/spike/train_probe.py`:

- a 4-layer transformer encoder and a projector (4.6 M parameters for the 0.5B model, 6.3 M for the 1.5B)
  turn 8 entities × 240 s × 16 features into 16 or 64 soft tokens;
- the language model is frozen: Qwen2.5-0.5B-Instruct, and Qwen2.5-1.5B-Instruct, the product's model before
  its conversion to Q4_K_M;
- task: one of the 8 entities is raised in the second half; the model must name it (A–H). Every step draws new
  random samples, so there is nothing to memorise. Chance is 12.5 %.

## Memory and speed, 1.5B model (4-bit nf4, fp32 computation)

| Batch | Sequence (64 soft tokens included) | Checkpointing | Peak memory | Per step |
|---|---|---|---|---|
| 1 | 571 | no | 3.8 GiB | 1.3 s |
| 4 | 571 | yes | 2.6 GiB | 6.5 s |
| 1 | 1,083 | yes | 2.1 GiB | 3.3 s |
| 1 | 2,059 | yes | 2.5 GiB | 6.6 s |
| 1 | 2,059 | no | out of memory | – |

The largest prompt in the C2 replay was 1,923 tokens, so the product's prompts fit with checkpointing.
Extrapolated, not measured: 10,000 samples of about 570 tokens take 4 h, of about 2,000 tokens 18 h.

## fp16 is five times slower than fp32 on this card

The first probe took 3.3 s per step on the 0.5B model. A plain matrix product runs at 2.87 TFLOP/s in fp32
and 0.57 in fp16, with the GPU at full clock. Weights in 4 bit with fp32 computation cut the step from 3.36 to
0.75 s. The usual advice (fp16 when there is no bf16) is wrong here. Why fp16 is slow was not investigated.

## Does the encoder learn?

| Model | Steps | Accuracy | Loss (chance 2.08) | Time |
|---|---|---|---|---|
| 0.5B, fp32 | 300 | 11 % → 99.6 % | 0.006 | 1.3 min |
| 1.5B, 4-bit | 300 | 12 % → 43 % | 1.57 | 4.3 min |
| 1.5B, 4-bit, run again with more steps | 800 | 13 % → 100 % (from step 480) | 0.00 | 11.6 min |

One seed each. The first attempt did not learn at all (12 % after 800 steps). `train_probe_halves.py` split the
question: free soft tokens reached 100 % through the frozen model within 40 steps, while the encoder did not
learn even with a plain classifier. Its position embeddings started so small (0.02) that it could not tell the
entities apart; started at 1.0 it learns. The path was fine, the encoder was not.

## What this settles

- **The S0 gate** ("the board path works and the host can train") **is met.**
- **Open in S0:** the literature check, the telemetry format, the fact-sheet control.
- **Open for S2:** training sees nf4 weights and the board runs Q4_K_M. How much a projector loses between the two is
  not measured.

Raw data: `raw/2026-12-25-s0-host-training/`.
