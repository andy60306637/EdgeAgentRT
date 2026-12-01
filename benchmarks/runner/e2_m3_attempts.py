#!/usr/bin/env python3
"""Classify every model diagnosis attempt in a run's traces, not only the final answer.

For each attempt it checks two things on F08-F11: is the structured culprit field right (scoring v2), and is
the cause sentence right (the v1 text scorer, which includes the direction check). This separates how the
answer is filled in from how the model reasons.

  e2_m3_attempts.py CASES.json LABEL=TRACE_DIR [LABEL=TRACE_DIR ...]
"""

from __future__ import annotations

import collections
import glob
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import e2_m3_eval as ev  # noqa: E402

NEW = ("F08", "F09", "F10", "F11")


def main() -> int:
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    cases = {c["id"]: c for c in json.load(open(sys.argv[1], encoding="utf-8"))["cases"]}
    for arg in sys.argv[2:]:
        label, tdir = arg.split("=", 1)
        total = collections.Counter()
        per = collections.Counter()
        for path in sorted(glob.glob(os.path.join(tdir, "*.jsonl"))):
            cid, cond = os.path.basename(path).split(".")[:2]
            if cond == "rule" or cid not in cases or cases[cid]["fault"] not in NEW:
                continue
            for line in open(path, encoding="utf-8"):
                r = json.loads(line)
                rep = r.get("reply") or {}
                if r.get("kind") != "reply" or rep.get("type") != "diagnosis":
                    continue
                fake = {"hypotheses": rep["hypotheses"]}
                key = ("culprit ok" if ev.score_culprit(cases[cid], fake)[0] else "culprit wrong") + ", " + \
                      ("sentence ok" if ev.score_text(cases[cid], fake)[0] else "sentence wrong")
                total[(cond, key)] += 1
                per[(cond, cases[cid]["fault"], key)] += 1
        print(f"== {label}")
        for cond in ("model", "fixed"):
            n = sum(v for (c, _), v in total.items() if c == cond)
            print(f"  {cond} ({n} attempts): " +
                  "; ".join(f"{k}: {v}" for (c, k), v in sorted(total.items()) if c == cond))
            for f in NEW:
                items = {k: v for (c, ff, k), v in per.items() if c == cond and ff == f}
                if items:
                    print(f"    {f}: {items}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
