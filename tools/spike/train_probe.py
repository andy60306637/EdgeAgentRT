"""S0 host half: can a 6 GB GTX 1660 SUPER (no bf16) train an encoder + projector through a frozen LLM?
Synthetic telemetry, not real data: it tests memory, speed and that a gradient flows, not usefulness.
  train_probe.py MODEL_DIR QUANT(4bit|4bit32|fp16|fp32) BATCH TEXT_TOKENS SOFT_TOKENS CHECKPOINTING(0|1) [STEPS]
Task: the telemetry has one entity that is raised; the text answer names it. If the loss falls well
below ln(8) on fresh samples, the gradient reaches the encoder and the information gets through."""
import json, math, os, sys, time, torch, torch.nn as nn
from transformers import AutoModelForCausalLM, AutoTokenizer, BitsAndBytesConfig
path, quant, bs, tlen, k, ckpt = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4]), int(sys.argv[5]), sys.argv[6] == "1"
steps = int(sys.argv[7]) if len(sys.argv) > 7 else 12
torch.manual_seed(0); dev = "cuda"
r = dict(model=path.split("/")[-1], quant=quant, batch=bs, text_tokens=tlen, soft_tokens=k, checkpointing=ckpt, steps=steps)
try:
    tok = AutoTokenizer.from_pretrained(path)
    CD = torch.float32 if quant.endswith("32") else torch.float16
    kw = dict(dtype=CD, device_map={"": 0})
    if quant.startswith("4bit"):
        kw["quantization_config"] = BitsAndBytesConfig(load_in_4bit=True, bnb_4bit_quant_type="nf4", bnb_4bit_compute_dtype=CD)
    lm = AutoModelForCausalLM.from_pretrained(path, **kw)
    lm.requires_grad_(False); lm.config.use_cache = False
    if ckpt:
        lm.gradient_checkpointing_enable(gradient_checkpointing_kwargs={"use_reentrant": False}); lm.train()
    r["model_mib"] = round(torch.cuda.memory_allocated() / 2**20)
    E, T, F = 8, 240, 16                      # entities x seconds x features
    d = lm.config.hidden_size
    emb = lm.get_input_embeddings(); scale = emb.weight.float().norm(dim=-1).mean().item() / math.sqrt(d)
    class Enc(nn.Module):
        def __init__(s, w=256):
            super().__init__()
            s.inp = nn.Linear(F * 10, w); s.pos = nn.Parameter(torch.randn(1, E * T // 10, w))
            s.tr = nn.TransformerEncoder(nn.TransformerEncoderLayer(w, 4, 4 * w, 0., batch_first=True, norm_first=True), 4)
            s.q = nn.Parameter(torch.randn(1, k, w)); s.att = nn.MultiheadAttention(w, 4, batch_first=True)
            s.out = nn.Sequential(nn.LayerNorm(w), nn.Linear(w, d), nn.GELU(), nn.Linear(d, d), nn.LayerNorm(d))
        def forward(s, x):
            x = s.tr(s.inp(x.flatten(1, 2).unflatten(1, (-1, 10)).flatten(2)) + s.pos)
            return s.out(s.att(s.q.expand(len(x), -1, -1), x, x)[0]) * scale
    enc = Enc().to(dev); r["trainable_m"] = round(sum(p.numel() for p in enc.parameters()) / 1e6, 2)
    opt = torch.optim.AdamW(enc.parameters(), float(os.environ.get("LR", "1e-3"))); sc = torch.amp.GradScaler("cuda", init_scale=1024, enabled=CD == torch.float16)
    pre = tok("Telemetry: ", return_tensors="pt").input_ids[0]
    fill = tok(" The service log is normal." * tlen).input_ids[: max(0, tlen - len(pre) - 12)]
    ask = tok("\nWhich entity is raised? Entity", add_special_tokens=False).input_ids
    mid = torch.tensor(fill + ask); ans = torch.tensor([tok(" " + c, add_special_tokens=False).input_ids[0] for c in "ABCDEFGH"])
    losses, acc, t = [], [], []
    for i in range(steps):
        t0 = time.time()
        y = torch.randint(0, E, (bs,)); x = torch.randn(bs, E, T, F); x[torch.arange(bs), y, 120:] += 1.5
        with torch.autocast("cuda", dtype=torch.float16, enabled=CD == torch.float16):
            soft = enc(x.to(dev))
            tx = lambda ids: emb(ids.to(dev)).expand(bs, -1, -1)
            h = torch.cat([tx(pre[None]), soft.to(CD), tx(mid[None])], 1)
            lo = lm(inputs_embeds=h, logits_to_keep=1).logits[:, -1].float()
            loss = nn.functional.cross_entropy(lo[:, ans.to(dev)], y.to(dev))
        sc.scale(loss).backward(); sc.unscale_(opt)
        g = nn.utils.clip_grad_norm_(enc.parameters(), 1.0); sc.step(opt); sc.update(); opt.zero_grad(set_to_none=True)
        losses.append(loss.item()); acc.append((lo[:, ans.to(dev)].argmax(-1).cpu() == y).float().mean().item()); t.append(time.time() - t0)
    n = max(1, steps // 10); r["lr"] = os.environ.get("LR", "1e-3"); r["curve"] = [[i + n, round(sum(losses[i:i+n]) / n, 2), round(sum(acc[i:i+n]) / n, 2)] for i in range(0, steps, n)]
    r.update(ok=True, seq=h.shape[1], step_s=round(sorted(t[2:])[len(t[2:]) // 2], 3), peak_mib=round(torch.cuda.max_memory_allocated() / 2**20),
             reserved_mib=round(torch.cuda.max_memory_reserved() / 2**20), grad_finite=bool(torch.isfinite(g)),
             loss_first=round(sum(losses[:n]) / n, 3), loss_last=round(sum(losses[-n:]) / n, 3), acc_last=round(sum(acc[-n:]) / n, 3), chance=round(math.log(E), 3))
except torch.cuda.OutOfMemoryError as e:
    r.update(ok=False, error="out of memory", peak_mib=round(torch.cuda.max_memory_allocated() / 2**20))
print(json.dumps(r), flush=True)
