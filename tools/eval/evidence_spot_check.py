#!/usr/bin/env python3
"""Evidence correctness spot check (KPI: >= 95 % of the evidence references a report cites are valid
and support its claim). Protocol: docs/experiments/2026-12-24-evidence-spot-check.md.

  evidence_spot_check.py build  --product DIR --c2 OUT.jsonl --c2-in IN.jsonl --sheet DIR
  evidence_spot_check.py score  --product DIR --c2 OUT.jsonl --c2-in IN.jsonl --ratings FILE [--json OUT]
  evidence_spot_check.py check  --product DIR --c2 OUT.jsonl --c2-in IN.jsonl

--product: an e2_m3_eval output directory (results.jsonl, traces/<case>.fixed.jsonl).
--c2:      edgeagent-c1-replay output for C2's recorded evidence; --c2-in: the replay's input.

A unit is one claim of a report x one evidence it cites. The claims are those with citations:
the hypotheses of an E2 report; the most likely cause and each ruled-out cause of an assessment.
The sample and the order are fixed by --seed; `score` rebuilds them, so no key is stored. The
sheet hides the report's source (rule or model), its grounding result, the case and its answer.
"""
import argparse
import json
import math
import os
import random
import sys

LABELS = {
    "S": "支持",
    "N": "不相關",
    "C": "矛盾",
    "X": "無效",
    "?": "無法判斷",
}


# ---- population -----------------------------------------------------------------------------

def load_product(d):
    reports = []
    for line in open(os.path.join(d, "results.jsonl")):
        row = json.loads(line)
        case = row["case"]
        evidence, event, finished = {}, None, None
        for l in open(os.path.join(d, "traces", case + ".fixed.jsonl")):
            r = json.loads(l)
            kind = r.get("kind")
            if kind == "tool":
                evidence[r["evidence_id"]] = r
            elif kind == "task_started":
                event = r["event"]
            elif kind == "task_finished":
                finished = r
        claims = [{"text": h.get("cause", ""), "evidence_ids": h.get("evidence_ids", []),
                   "grounding": (h.get("grounding") or {}).get("status")} for h in finished["hypotheses"]]
        reports.append({"key": "product:" + case, "population": "product", "case": case,
                        "source": finished.get("diagnosis_source"), "event": event,
                        "header": [], "claims": claims, "evidence": evidence})
    return reports


def load_c2(out_path, in_path):
    inputs = {}
    for line in open(in_path):
        r = json.loads(line)
        inputs[r["task_id"]] = r
    reports = []
    for line in open(out_path):
        o = json.loads(line)
        i = inputs[o["task_id"]]
        a = o["assessment"]
        claims = []
        mlc = a.get("most_likely_cause") or {}
        claims.append({"text": "最可能的原因：" + mlc.get("text", ""), "evidence_ids": mlc.get("evidence_ids", []),
                       "grounding": (a.get("grounding") or {}).get("status")})
        for ro in a.get("ruled_out") or []:
            claims.append({"text": "已排除：" + ro.get("cause", ""), "evidence_ids": ro.get("evidence_ids", []),
                           "grounding": (a.get("grounding") or {}).get("status")})
        header = ["類別：%s　哪一方：%s　信心：%s" % (a.get("category"), a.get("side"), a.get("confidence"))]
        evidence = {ob["evidence_id"]: ob for ob in i["observations"]}
        reports.append({"key": "c2:" + i["id"], "population": "c2", "case": i["id"],
                        "source": o.get("diagnosis_source"), "event": i["event"],
                        "header": header, "claims": claims, "evidence": evidence})
    return reports


def population(args):
    return load_product(args.product), load_c2(args.c2, args.c2_in)


def sample(product, c2, seed, n_product, n_c2):
    rng = random.Random(seed)
    p = rng.sample(sorted(r["key"] for r in product), n_product)
    c = rng.sample(sorted(r["key"] for r in c2), n_c2)
    keys = p + c
    rng.shuffle(keys)
    by_key = {r["key"]: r for r in product + c2}
    return [("S%02d" % (n + 1), by_key[k]) for n, k in enumerate(keys)]


def units(report):
    """[(unit id, claim index, evidence id)] and the cited evidence ids in first-cited order."""
    cited = []
    for c in report["claims"]:
        for e in c["evidence_ids"]:
            if e not in cited:
                cited.append(e)
    label = {e: "E%d" % (n + 1) for n, e in enumerate(cited)}
    out = []
    for k, c in enumerate(report["claims"], 1):
        seen = []
        for e in c["evidence_ids"]:
            if e in seen:
                continue
            seen.append(e)
            out.append(("%d-%s" % (k, label[e]), k, e))
    return out, cited, label


# ---- sheet ----------------------------------------------------------------------------------

def scalar(v):
    return v is None or isinstance(v, (str, int, float, bool))


def compact(v):
    return json.dumps(v, ensure_ascii=False, separators=(", ", ": "))


def render(v, indent=""):
    """Every field of the evidence, one list item per line; nothing is left out."""
    lines = []
    if isinstance(v, dict):
        for k, x in v.items():
            if scalar(x):
                lines.append("%s%s: %s" % (indent, k, compact(x)))
            elif isinstance(x, list):
                lines.append("%s%s: (%d 項)" % (indent, k, len(x)))
                for item in x:
                    lines.append("%s  - %s" % (indent, compact(item)))
            elif len(compact(x)) <= 160:
                lines.append("%s%s: %s" % (indent, k, compact(x)))
            else:
                lines.append("%s%s:" % (indent, k))
                lines.extend(render(x, indent + "  "))
    else:
        lines.append(indent + compact(v))
    return lines


def item_markdown(sid, report):
    us, cited, label = units(report)
    ev = report["event"] or {}
    md = ["# " + sid, ""]
    md.append("事件：%s（%s）%s" % (ev.get("type"), ev.get("source"),
                                   "，對象 " + ev["resource_id"] if ev.get("resource_id") else ""))
    if ev.get("data"):
        md.append("事件內容：`%s`" % compact(ev["data"]))
    md += ["", "## 報告的結論", ""]
    md += ["- " + h for h in report["header"]]
    for k, c in enumerate(report["claims"], 1):
        refs = [label[e] for e in dict.fromkeys(c["evidence_ids"])]
        md.append("%d. %s" % (k, c["text"]))
        md.append("   - 引用：%s" % ("、".join(refs) if refs else "（沒有引用）"))
    md += ["", "## 引用的證據", ""]
    for e in cited:
        md.append("### %s" % label[e])
        ob = report["evidence"].get(e)
        if ob is None:
            md += ["", "（這個 ID 在本任務的證據中不存在）", ""]
            continue
        md.append("")
        md.append("工具：`%s`　參數：`%s`　狀態：%s" % (ob.get("tool"), compact(ob.get("arguments", {})), ob.get("status")))
        md.append("")
        md.append("```")
        md += render(ob.get("data", {}))
        if ob.get("error"):
            md.append("error: " + compact(ob["error"]))
        md.append("```")
        md.append("")
    md += ["## 要評的項目（填在 ratings.json）", ""]
    for uid, k, e in us:
        md.append("- `%s`：結論 %d × %s" % (uid, k, label[e]))
    md.append("")
    return "\n".join(md), [u[0] for u in us]


README = """# 證據正確性抽查說明

每個 S??.md 是一份報告，共 {n} 份，順序已隨機打亂。每份列出報告的結論、每個結論引用了哪些證據（E1、E2…），以及這些證據的完整內容。
報告來自哪一組（規則或模型）、系統自己的檢查結果、題號和標準答案都已隱藏。

## 要評的是什麼
每個「結論 × 它引用的證據」評一次，看**這份證據能不能支持這句話**。不是評這句話是不是真正的原因：原因講錯，但證據確實支持這句話，也算「支持」。

## 要填的檔案：ratings.json
每個項目填一個字母：
- "S"（支持）：證據裡有具體內容支持這句話（至少支持其中一個主要事實），而且沒有和它矛盾的內容
- "N"（不相關）：證據存在，但裡面沒有支持這句話的內容，例如只是背景資料
- "C"（矛盾）：證據裡有內容和這句話相反
- "X"（無效）：證據不存在、內容是空的，或只有錯誤訊息
- "?"（無法判斷）：請在 note 寫原因

note 可以留空。想多寫可以寫在 notes 欄位。

## 注意
- C2 的題目是你寫的，報告你也評過，可能認得出來；這沒關係，請只看「證據和這句話」的關係。
- 評完後回到 Claude 的 session，告訴它「評好了」。它會從 {sheet}/ratings.json 讀取。
- repo 裡的 docs/experiments/2026-12-24-evidence-spot-check.md 是事先寫好的抽查規則，不含答案，看了沒關係。
"""


def build(args):
    product, c2 = population(args)
    items = sample(product, c2, args.seed, args.n_product, args.n_c2)
    os.makedirs(args.sheet, exist_ok=True)
    ratings = {}
    total = 0
    for sid, r in items:
        text, ids = item_markdown(sid, r)
        with open(os.path.join(args.sheet, sid + ".md"), "w") as f:
            f.write(text)
        ratings[sid] = {u: {"label": "", "note": ""} for u in ids}
        total += len(ids)
    ratings["notes"] = ""
    path = os.path.join(args.sheet, "ratings.json")
    if os.path.exists(path):
        sys.exit("refusing to overwrite " + path)
    with open(path, "w") as f:
        json.dump(ratings, f, ensure_ascii=False, indent=1)
    with open(os.path.join(args.sheet, "README.md"), "w") as f:
        f.write(README.format(n=len(items), sheet=args.sheet))
    print("%d reports, %d units -> %s" % (len(items), total, args.sheet))


# ---- scoring --------------------------------------------------------------------------------

def wilson(k, n, z=1.96):
    if n == 0:
        return (0.0, 0.0)
    p = k / n
    d = 1 + z * z / n
    c = p + z * z / (2 * n)
    h = z * math.sqrt(p * (1 - p) / n + z * z / (4 * n * n))
    return ((c - h) / d, (c + h) / d)


def tally(rows):
    n = len(rows)
    counts = {l: sum(1 for r in rows if r["label"] == l) for l in LABELS}
    lo, hi = wilson(counts["S"], n)
    return {"units": n, "counts": counts, "supported": counts["S"] / n if n else None, "wilson95": [lo, hi]}


def score(args):
    product, c2 = population(args)
    items = sample(product, c2, args.seed, args.n_product, args.n_c2)
    ratings = json.load(open(args.ratings))
    rows, problems = [], []
    for sid, r in items:
        us, _, label = units(r)
        given = ratings.get(sid, {})
        for uid, k, e in us:
            v = given.get(uid, {})
            l = (v.get("label") or "").strip().upper()
            if l not in LABELS:
                problems.append("%s %s: label %r" % (sid, uid, v.get("label")))
                continue
            c = r["claims"][k - 1]
            rows.append({"item": sid, "unit": uid, "label": l, "note": v.get("note", ""),
                         "population": r["population"], "case": r["case"], "source": r["source"],
                         "grounding": c["grounding"], "claim": c["text"],
                         "tool": (r["evidence"].get(e) or {}).get("tool"), "valid_id": e in r["evidence"]})
    if problems:
        sys.exit("ratings incomplete:\n  " + "\n  ".join(problems))
    out = {"seed": args.seed, "all": tally(rows), "by_population": {}, "by_source": {}, "by_tool": {},
           "not_supported": [r for r in rows if r["label"] != "S"], "notes": ratings.get("notes", "")}
    for key, field in (("by_population", "population"), ("by_source", "source"), ("by_tool", "tool")):
        for v in sorted({str(r[field]) for r in rows}):
            out[key][v] = tally([r for r in rows if str(r[field]) == v])
    out["pass"] = out["all"]["supported"] is not None and out["all"]["supported"] >= 0.95
    text = json.dumps(out, ensure_ascii=False, indent=1)
    if args.json:
        with open(args.json, "w") as f:
            f.write(text + "\n")
    print(text)


def check(args):
    """Mechanical part, over the whole population: does every cited id name an observation of the
    same task, and how many observations a claim cites."""
    product, c2 = population(args)
    for name, reps in (("product", product), ("c2", c2)):
        refs = invalid = claims = cite_all = 0
        for r in reps:
            for c in r["claims"]:
                ids = list(dict.fromkeys(c["evidence_ids"]))
                if not ids:
                    continue
                claims += 1
                refs += len(ids)
                invalid += sum(1 for e in ids if e not in r["evidence"])
                cite_all += set(ids) == set(r["evidence"])
        print("%s: %d reports, %d claims with citations, %d references, %d invalid ids, "
              "%d claims cite every observation" % (name, len(reps), claims, refs, invalid, cite_all))


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name in ("build", "score", "check"):
        p = sub.add_parser(name)
        p.add_argument("--product", required=True)
        p.add_argument("--c2", required=True)
        p.add_argument("--c2-in", required=True)
        p.add_argument("--seed", type=int, default=20261224)
        p.add_argument("--n-product", type=int, default=10)
        p.add_argument("--n-c2", type=int, default=10)
        if name == "build":
            p.add_argument("--sheet", required=True)
        if name == "score":
            p.add_argument("--ratings", required=True)
            p.add_argument("--json")
    args = ap.parse_args()
    {"build": build, "score": score, "check": check}[args.cmd](args)


if __name__ == "__main__":
    main()
