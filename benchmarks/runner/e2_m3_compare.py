#!/usr/bin/env python3
"""Compare two e2_m3_eval.py runs of the same case set (e.g. two models): accuracy per fault and condition,
accepted-but-wrong answers, fallbacks, cause-sentence direction on model-written answers, the F11 hog
cases in ReAct, and latency, including a view under a product deadline.

  e2_m3_compare.py A.jsonl B.jsonl --labels 1.5B,3B [--deadline-ms 120000]

Deadline view: an answer that took longer than the deadline is replaced by what the fallback would have
given, which is the rule diagnosis. That is approximated by the rule condition's score on the same case.
"""

from __future__ import annotations

import argparse
import json
import statistics
from collections import defaultdict

FAULTS = ["F08", "F09", "F10", "F11", "F01", "F02", "F03", "F12"]
CONDS = ["rule", "model", "fixed"]
HOG_VARIANTS = ("cpu_hog", "mem_hog")


def load(path: str) -> list[dict]:
    return [json.loads(line) for line in open(path, encoding="utf-8") if line.strip()]


def authoritative(r: dict) -> bool:
    return "rule_authoritative" in (r.get("policy_rules") or [])


def p90(xs: list[float]) -> float:
    xs = sorted(xs)
    return xs[min(len(xs) - 1, int(round(0.9 * (len(xs) - 1))))] if xs else 0.0


def summarize(rows: list[dict], deadline_ms: int) -> dict:
    by = defaultdict(list)
    for r in rows:
        by[(r["fault"], r["condition"])].append(r)
    rule_ok = {r["case"]: r["correct"] for r in rows if r["condition"] == "rule"}
    s: dict = {"acc": {}, "new": {}, "p0": {}, "deadline": {}, "fallbacks": {}, "model_written": {},
               "latency": {}, "awrong": {}, "hog": {}}
    for c in CONDS:
        new = [0, 0]
        p0 = [0, 0]
        dl = [0, 0]
        for f in FAULTS:
            rs = by.get((f, c), [])
            ok = sum(r["correct"] for r in rs)
            s["acc"][(f, c)] = (ok, len(rs))
            tgt = new if f in ("F08", "F09", "F10", "F11") else p0
            tgt[0] += ok
            tgt[1] += len(rs)
            if f in ("F08", "F09", "F10", "F11"):
                for r in rs:
                    late = (r.get("duration_ms") or 0) > deadline_ms
                    dl[0] += rule_ok.get(r["case"], False) if late else r["correct"]
                    dl[1] += 1
        s["new"][c], s["p0"][c], s["deadline"][c] = tuple(new), tuple(p0), tuple(dl)
        rs = [r for r in rows if r["condition"] == c]
        fb = defaultdict(int)
        for r in rs:
            if r.get("fallback_reason"):
                fb[r["fallback_reason"]] += 1
        s["fallbacks"][c] = dict(fb)
        mw = [r for r in rs if r["diagnosis_source"] == "model"]
        s["awrong"][c] = sum(1 for r in mw if not r["correct"])
        # Direction: of the model-written answers with the right culprit, how many cause sentences also
        # pass the v1 text scorer (culprit on the cause side of the connective, failure stated).
        right = [r for r in mw if r["correct"]]
        s["model_written"][c] = (len(mw), len(right), sum(1 for r in right if r.get("correct_text")))
        lat = [r["duration_ms"] or 0 for r in rs if not authoritative(r)]
        s["latency"][c] = (statistics.median(lat) if lat else 0, p90(lat), sum(1 for x in lat if x > deadline_ms),
                           len(lat))
        hog = [r for r in rs if r["fault"] == "F11" and r.get("variant") in HOG_VARIANTS]
        s["hog"][c] = (sum(r["correct"] for r in hog), len(hog),
                       sum(1 for r in hog if any(t[0] == "get_process_stats" and t[2] != "rule"
                                                 for t in r.get("tools", []))))
    return s


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("a")
    ap.add_argument("b")
    ap.add_argument("--labels", default="A,B")
    ap.add_argument("--deadline-ms", type=int, default=120000)
    a = ap.parse_args()
    la, lb = a.labels.split(",")
    sa, sb = summarize(load(a.a), a.deadline_ms), summarize(load(a.b), a.deadline_ms)

    def frac(t: tuple) -> str:
        return f"{t[0]}/{t[1]}"

    print(f"| Fault | " + " | ".join(f"{c} {la} | {c} {lb}" for c in CONDS) + " |")
    print("|---|" + "---|---|" * len(CONDS))
    for f in FAULTS:
        if sa["acc"].get((f, "rule"), (0, 0))[1] == 0:
            continue
        print(f"| {f} | " + " | ".join(f"{frac(sa['acc'][(f, c)])} | {frac(sb['acc'][(f, c)])}" for c in CONDS) + " |")
    for key, label in (("new", "**F08-F11**"), ("p0", "**P0**")):
        print(f"| {label} | " + " | ".join(f"{frac(sa[key][c])} | {frac(sb[key][c])}" for c in CONDS) + " |")
    print(f"| F08-F11 under {a.deadline_ms // 1000} s deadline | "
          + " | ".join(f"{frac(sa['deadline'][c])} | {frac(sb['deadline'][c])}" for c in CONDS) + " |")

    for c in ("model", "fixed"):
        print(f"\n[{c}]")
        for lab, s in ((la, sa), (lb, sb)):
            n, right, direction = s["model_written"][c]
            med, p, over, nl = s["latency"][c]
            hog_ok, hog_n, hog_ps = s["hog"][c]
            print(f"  {lab:5s} model-written {n}, right culprit {right}, accepted-but-wrong {s['awrong'][c]}, "
                  f"sentence also right (v1 text) {direction}/{right}")
            print(f"        fallbacks {s['fallbacks'][c]}")
            print(f"        latency (non-authoritative, n={nl}): median {med / 1000:.1f} s, p90 {p / 1000:.1f} s, "
                  f"over {a.deadline_ms // 1000} s: {over}")
            print(f"        F11 hog cases {hog_ok}/{hog_n}; model requested get_process_stats in {hog_ps}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
