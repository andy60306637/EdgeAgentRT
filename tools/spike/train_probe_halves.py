"""Which half does not learn? A: encoder + a plain classifier (no LLM). B: the LLM path with a table of
free soft tokens per class (no encoder). Both on the probe's task, chance = 0.125, loss 2.079.  train_probe_halves.py MODEL_DIR"""
import sys, time, torch, torch.nn as nn
E, T, F, k, w = 8, 240, 16, 16, 256; dev = "cuda"; torch.manual_seed(0)
def batch(bs):
    y = torch.randint(0, E, (bs,), device=dev); x = torch.randn(bs, E, T, F, device=dev); x[torch.arange(bs), y, 120:] += 1.5; return x, y
class Enc(nn.Module):
    def __init__(s, pos_std, d):
        super().__init__(); s.inp = nn.Linear(F * 10, w); s.pos = nn.Parameter(torch.randn(1, E * T // 10, w) * pos_std)
        s.tr = nn.TransformerEncoder(nn.TransformerEncoderLayer(w, 4, 4 * w, 0., batch_first=True, norm_first=True), 4)
        s.q = nn.Parameter(torch.randn(1, k, w) * pos_std); s.att = nn.MultiheadAttention(w, 4, batch_first=True); s.out = nn.Linear(w, d)
    def forward(s, x):
        x = s.tr(s.inp(x.flatten(1, 2).unflatten(1, (-1, 10)).flatten(2)) + s.pos); return s.out(s.att(s.q.expand(len(x), -1, -1), x, x)[0])
def curve(step, n, every):
    a = []; out = []
    for i in range(n):
        a.append(step());
        if (i + 1) % every == 0: out.append(round(sum(a[-every:]) / every, 2))
    return out
for std in (.02, 1.):
    m = Enc(std, E).to(dev); o = torch.optim.AdamW(m.parameters(), 3e-4)
    def st():
        x, y = batch(16); l = m(x).mean(1); nn.functional.cross_entropy(l, y).backward(); nn.utils.clip_grad_norm_(m.parameters(), 1.); o.step(); o.zero_grad(); return (l.argmax(-1) == y).float().mean().item()
    t = time.time(); print("A encoder alone, position init", std, "accuracy:", curve(st, 300, 50), round(time.time() - t), "s", flush=True)
from transformers import AutoModelForCausalLM, AutoTokenizer
p = sys.argv[1]; tok = AutoTokenizer.from_pretrained(p); lm = AutoModelForCausalLM.from_pretrained(p, dtype=torch.float32, device_map={"": 0}).requires_grad_(False)
emb = lm.get_input_embeddings(); d = lm.config.hidden_size; ids = lambda s: torch.tensor([tok(s, add_special_tokens=False).input_ids], device=dev)
pre, mid = emb(ids("Telemetry: ")), emb(ids("\nWhich entity is raised? Entity")); ans = torch.tensor([ids(" " + c)[0, 0] for c in "ABCDEFGH"], device=dev)
rms = emb.weight.pow(2).mean().sqrt().item()
for lr in (1e-3, 1e-2):
    tab = nn.Parameter(torch.randn(E, k, d, device=dev) * rms); o = torch.optim.Adam([tab], lr)
    def st():
        y = torch.randint(0, E, (8,), device=dev); h = torch.cat([pre.expand(8, -1, -1), tab[y], mid.expand(8, -1, -1)], 1)
        l = lm(inputs_embeds=h, logits_to_keep=1, use_cache=False).logits[:, -1][:, ans]; nn.functional.cross_entropy(l, y).backward(); o.step(); o.zero_grad(); return (l.argmax(-1) == y).float().mean().item()
    print("B free soft tokens through the frozen LLM, lr", lr, "rms", round(rms, 4), "accuracy:", curve(st, 80, 20), flush=True)
