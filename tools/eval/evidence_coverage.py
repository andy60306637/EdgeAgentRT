#!/usr/bin/env python3
"""Evidence coverage: are the facts an engineer needs in a report's evidence? (P1, docs/design/unit-config.md)

    evidence_coverage.py --run RUN --checklist FILE [--json]

RUN is a c2_eval.py run directory (tasks.jsonl, reports/). The checklist stays outside the repository
with the fault labels; its SHA-256 is printed and committed. Each fact has a pattern; it is found when the
pattern matches the text of one observation the fixed workflow made (origin "rule"): what the product
gathers, not what the model asked for in the open mode, and not what the assessment says.

A fault is covered when all its required facts are found, partly when some are, missing when none is.
"""

import argparse
import hashlib
import json
import pathlib
import re
import sys


def observation_texts(report):
    return [f"{o['tool']} " + json.dumps(o.get("data", o.get("error")), ensure_ascii=False)
            for o in report.get("observations", []) if o.get("origin", "rule") == "rule"]


def find(facts, texts):
    return {f["id"]: any(re.search(p, t) for p in f["any"] for t in texts) for f in facts}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--run", required=True)
    ap.add_argument("--checklist", required=True)
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args()
    raw = pathlib.Path(a.checklist).read_bytes()
    checklist = json.loads(raw)["faults"]
    run = pathlib.Path(a.run)
    rows = []
    for line in (run / "tasks.jsonl").read_text().splitlines():
        t = json.loads(line)
        if t.get("kind") != "fault":
            continue
        entry = checklist[t["fault"]]
        path = run / "reports" / f"{t.get('report')}.json"
        if not t.get("report") or not path.exists():
            sys.exit(f"{t['id']}: no report")
        texts = observation_texts(json.loads(path.read_text()))
        req, sup = find(entry["required"], texts), find(entry["supporting"], texts)
        level = "covered" if all(req.values()) else "partly" if any(req.values()) else "missing"
        rows.append({"id": t["id"], "fault": t["fault"], "detected": t.get("detected"), "level": level,
                     "required": req, "supporting": sup})
    rows.sort(key=lambda r: r["id"])
    out = {"checklist_sha256": hashlib.sha256(raw).hexdigest(), "tasks": rows,
           "totals": {k: sum(r["level"] == k for r in rows) for k in ("covered", "partly", "missing")},
           "facts": [sum(sum(r["required"].values()) for r in rows), sum(len(r["required"]) for r in rows)]}
    if a.json:
        print(json.dumps(out, ensure_ascii=False, indent=1))
        return
    print("checklist", out["checklist_sha256"])
    for r in rows:
        marks = " ".join(f"{k}{'+' if v else '-'}" for k, v in r["required"].items())
        extra = " ".join(f"{k}{'+' if v else '-'}" for k, v in r["supporting"].items())
        print(f"{r['id']:8} {r['level']:8} {marks:16} {'(' + extra + ')' if extra else ''}")
    print(out["totals"], "required facts found: %d/%d" % tuple(out["facts"]))


if __name__ == "__main__":
    main()
