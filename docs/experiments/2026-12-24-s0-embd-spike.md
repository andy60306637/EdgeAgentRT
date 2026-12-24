# S0 spike: embeddings instead of tokens on the board's llama.cpp

Date: 2026-12-24 (UTC+8). **Status: done.** A feasibility spike for the telemetry encoder
(`TODO/idea-telemetry-tokens.md`, §5 S0, "板上打通"), not a pre-registered experiment.

## Question

The telemetry encoder would give the product model 16–128 vectors in its input embedding space
("soft tokens") next to the text prompt, as a vision projector does. Before any training: can the
llama.cpp in the board's image take vectors instead of tokens, does that path compute what the
token path computes, and what does it cost on the 4 GB board?

## Method

`tools/spike/embd_probe.cpp`, built with the Yocto cross compiler against the image's llama.cpp
(0.0.12843, `tools/spike/build-embd-probe.sh`), linked to `libllama` directly. llama-server has
no way to take vectors, so S3 needs a runner of this kind anyway. The model is the product's
(`model.gguf` sha256 `6a1a2eb6…`, Qwen2.5-1.5B Q4_K_M), all layers on the GPU, a 4,096-token context:
the settings of `edgeagent-llm`. agentd and `edgeagent-llm` were stopped during the runs.

- **API.** This llama.cpp marks `llama_batch_init` and `llama_decode` deprecated. The probe uses the
  extended batch API (`llama_batch_ext_add_embd`, `llama_process`), the path llama.cpp's own
  multimodal helper (mtmd) uses for image embeddings.
- **Equivalence.** The input embedding of a token is its row of `token_embd.weight` (`q4_K`, 864
  bytes per row). The probe reads the rows from the GGUF file and dequantizes them with ggml's own
  `to_float`. One prompt (50 tokens, chat template) is decoded:
  - as tokens, in one batch (the reference);
  - as embeddings, every position;
  - mixed: tokens, then the middle third as embeddings, then tokens (three batches);
  - control: the same three batches, all tokens.
  
  The last position's logits are compared (argmax, top-5, max |diff|, cosine), and so are 24
  greedy tokens.
- **Cost.** K soft tokens (K = 16, 32, 64, 128) between a 22-token prefix and a 16-token suffix.
  They are random directions scaled to the mean norm of 2,000 real token rows, so their content is
  noise and only the cost and the numeric stability are measured. The timings are for the vector
  batch, the same number of text tokens, the suffix, and 32 greedy tokens: median of 3, waiting for
  the backend after each batch (`llama_synchronize`).
- **Memory.** MemAvailable and VmRSS before and after loading. The same was measured for
  `edgeagent-llm` (llama-server) with one 32-token request.

## Results

| Check | Result |
|---|---|
| All positions as embeddings vs tokens | **bit-identical logits** (max \|diff\| 0, cosine 1.000000); same 24 greedy tokens |
| Mixed (tokens + embeddings + tokens) vs control (same three batches as tokens) | **bit-identical** (max \|diff\| 0) |
| Three batches vs one batch, all tokens | max \|diff\| 0.51 (max \|logit\| 24.8), cosine 0.9995, same argmax, top-5 4/5; same 24 greedy tokens |
| K soft tokens vs K text tokens | 16: 42.0 vs 41.7 ms; 32: 57.8 vs 57.7; 64: 83.8 vs 83.7; 128: 135.7 vs 135.2 |
| Suffix (16 tokens) after the soft tokens | 48.3–48.6 ms for every K |
| Generation after the soft tokens | 42.4–42.5 ms per token (llama-server: 42.2) |
| Logits after the soft tokens | finite for every K |
| Memory, probe | MemAvailable −1,229 MiB on load; VmRSS 320 MiB loaded, 410 MiB at the end |
| Memory, llama-server | MemAvailable −1,078 MiB; VmRSS 414 MiB |

- **The vector path is exact.** Fed the model's own input rows, it computes what the token path
  computes, bit for bit, alone or between text. The only difference seen came from splitting the
  prompt into batches, and the control shows the same difference with tokens only. A projector's
  output can therefore be placed anywhere in a prompt, with no loss from the path itself.
- **It costs what text costs.** A soft token costs as much as a text token: 64 of them take
  84 ms. A model reply in today's C2 replay took 12.0 s (median of 26, `raw/2026-12-24-evidence-spot-check/`). Generation speed does
  not change.
- **Memory.** The probe used 151 MiB more MemAvailable than llama-server with the same model and
  context. Its buffers: model 934.7 MiB on the GPU, 125.2 MiB of pinned host memory (the
  token-embedding table, which stays on the CPU), KV cache 112 MiB. llama-server does not log its
  buffers at this level, so the difference is not attributed. S3 must match llama-server's
  memory before replacing it.
- **Timing pitfall, kept as a lesson.** The first run timed `llama_process` without waiting for the
  backend. The vector batch looked free (44–47 ms for any K) and the suffix looked slow (42 →
  132 ms) because the suffix waited for the earlier batch to finish (`raw/…/embd-probe-run1.*`).

## What this settles for S0

- **Settled:** the board path for vectors (S0 "板上打通"). The S0 gate still needs the host side:
  the NVIDIA driver must be fixed, then a check that the 6 GB GPU can train.
- **Not settled:** whether vectors carry useful information. That is S1–S2's question; random
  vectors only show that the path is stable.

## Raw data

`raw/2026-12-24-s0-embd-spike/`:
- `embd-probe.log` and `embd-probe.json`: the run above;
- `embd-probe-run1.*`: the first run, timed without waiting for the backend;
- `llama-server-mem.txt`: the llama-server comparison.
