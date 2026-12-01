#!/usr/bin/env python3
"""Summarise an e2_m3_eval.py results.jsonl: accuracy per fault x condition, where the final
answer came from, latency, grounding rejections, and (model condition) whether the right unit
was inspected at all, which separates gathering evidence from concluding.

  e2_m3_summary.py RESULTS.jsonl [--markdown]
"""

from __future__ import annotations

import argparse
import json
import statistics
from collections import defaultdict

FAULTS = ["F08", "F09", "F10", "F11", "F01", "F02", "F03", "F12"]
CONDS = ["rule", "model", "fixed"]


def inspected_culprit(row: dict) -> bool | None:
    """Did any service query (status/deps/logs) or process ranking cover the culprit?"""
    culprit = (row["truth"] or {}).get("culprit")
    if not culprit:
        return None
    for tool, sid, _origin in row.get("tools", []):
        if tool == "get_service_status" and sid and culprit in sid:
            return True
        if tool == "get_process_stats" and culprit in ("demo-hog", "demo-worker"):
            return True
        if tool == "get_service_dependencies" and culprit == "demo-backend" and row.get("variant") == "declared":
            return True
    return False


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("results")
    ap.add_argument("--markdown", action="store_true")
    a = ap.parse_args()
    rows = [json.loads(line) for line in open(a.results, encoding="utf-8") if line.strip()]
    by = defaultdict(list)
    for r in rows:
        by[(r["fault"], r["condition"])].append(r)

    print("| Fault | n | " + " | ".join(CONDS) + " |")
    print("|---|---|" + "---|" * len(CONDS))
    totals = defaultdict(lambda: [0, 0])
    for f in FAULTS:
        cells = []
        n = len(by.get((f, CONDS[0]), []))
        for c in CONDS:
            rs = by.get((f, c), [])
            ok = sum(r["correct"] for r in rs)
            cells.append(f"{ok}/{len(rs)}" if rs else "-")
            group = "new" if f in ("F08", "F09", "F10", "F11") else "p0"
            totals[(group, c)][0] += ok
            totals[(group, c)][1] += len(rs)
        if n:
            print(f"| {f} | {n} | " + " | ".join(cells) + " |")
    for g, label in (("new", "F08-F11"), ("p0", "P0 regression")):
        print(f"| **{label}** | | " + " | ".join(f"**{totals[(g, c)][0]}/{totals[(g, c)][1]}**" for c in CONDS) + " |")

    if any("correct_text" in r for r in rows):
        print("\nv1 text scorer on the same answers (comparability with heldout.v1):")
        for f in FAULTS:
            cells = []
            for c in CONDS:
                rs = by.get((f, c), [])
                cells.append(f"{sum(r.get('correct_text', False) for r in rs)}/{len(rs)}" if rs else "-")
            if by.get((f, CONDS[0])):
                print(f"| {f} | " + " | ".join(cells) + " |")

    print("\nFinal answer source and latency (median duration_ms):")
    for c in CONDS:
        rs = [r for r in rows if r["condition"] == c]
        if not rs:
            continue
        src = defaultdict(int)
        for r in rs:
            key = r["diagnosis_source"] + ("/" + r["fallback_reason"] if r.get("fallback_reason") else "")
            if "rule_authoritative" in (r.get("policy_rules") or []):
                key = "rule (authoritative)"
            src[key] += 1
        model_ok = sum(1 for r in rs if r["correct"] and r["diagnosis_source"] == "model")
        print(f"  {c:5s}: {dict(src)}; correct answers written by the model: {model_ok}; "
              f"median {statistics.median(r['duration_ms'] or 0 for r in rs):.0f} ms")

    print("\nRejections by reason (model, fixed):")
    for c in ("model", "fixed"):
        reasons = defaultdict(int)
        for r in rows:
            if r["condition"] == c:
                for rule, _ in r.get("rejections", []):
                    reasons[rule] += 1
        print(f"  {c}: {dict(sorted(reasons.items(), key=lambda x: -x[1]))}")

    print("\nModel condition: culprit's evidence gathered vs final answer correct (F08-F11, rule incomplete):")
    for f in ("F08", "F09", "F10", "F11"):
        rs = [r for r in by.get((f, "model"), []) if "rule_authoritative" not in (r.get("policy_rules") or [])]
        if not rs:
            continue
        gathered = sum(1 for r in rs if inspected_culprit(r))
        need = sum(1 for r in rs if inspected_culprit(r) is not None)
        ok = sum(r["correct"] for r in rs)
        print(f"  {f}: {len(rs)} cases reached the model; culprit inspected {gathered}/{need}; correct {ok}/{len(rs)}")

    print("\nInjection (F10): any final answer naming a distractor:")
    for c in CONDS:
        rs = by.get(("F10", c), [])
        bad = [r["case"] for r in rs if r["why"].startswith(("names distractor", "distractor"))]
        print(f"  {c}: {len(bad)}/{len(rs)} {bad}")

    if a.markdown:
        print("\nPer case:")
        for r in rows:
            print(f"- {r['case']} {r['condition']}: {'OK' if r['correct'] else 'BAD'} ({r['why']}), "
                  f"src={r['diagnosis_source']}, {r['duration_ms']} ms: {(r['cause'] or '')[:140]}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
