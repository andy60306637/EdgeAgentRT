#!/usr/bin/env python3
"""c1_replay: the C1 model-3b arm (pre-registration, docs/experiments/2026-12-03-c1-anomaly-reports.md).

The replay itself is edgeagent-c1-replay (tools/eval/c1_replay.cpp), which runs agentd's own
assessment step on recorded evidence. This script feeds it and scores it.

  c1_replay.py journal  (--run DIR | --board HOST) --out TRACE.jsonl
        agentd's task_started and candidates trace records (the event as agentd saw it, and the
        time spent before the assessment step): from the journal the harness kept per task
        (DIR/journal/, c1_eval.py), or from the board's journal (old boots may be gone: journald's
        size limit removes them).
  c1_replay.py prepare  --run DIR --trace TRACE.jsonl --out RECORDS.jsonl
        one record per fault task with a report: task_id, event, observations, pre_assessment_ms.
  c1_replay.py score    --run DIR --replay OUT.jsonl
        faithfulness (recomputed candidates and rule assessment equal the recorded ones) and
        D/C/S/G/K for the replayed arm, scored as c1_eval.py scores the live arms. With --compare
        the replayed category and side are compared with the live model's (the 1.5B check).

Stdlib only.
"""

import argparse
import json
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import c1_eval  # noqa: E402  (same labels, report choice and scoring)


def cmd_journal(a):
    if a.run:
        d = os.path.join(a.run, "journal")
        lines = [json.loads(l)["message"] for n in sorted(os.listdir(d)) for l in open(os.path.join(d, n)) if l.strip()]
    else:
        cmd = ["ssh", *c1_eval.SSH_OPTS, f"root@{a.board}",
               "journalctl -u agentd.service -o cat --no-pager | "
               "grep -F -e '\"kind\":\"task_started\"' -e '\"kind\":\"candidates\"'"]
        lines = subprocess.run(cmd, capture_output=True, text=True, timeout=600, check=True).stdout.splitlines()
    n, seen = 0, set()
    with open(a.out, "w") as f:
        for line in lines:
            if line in seen:  # the journals of tasks in one boot overlap
                continue
            seen.add(line)
            try:
                j = json.loads(line)
            except ValueError:
                continue
            if j.get("kind") in ("task_started", "candidates") and j.get("task_id"):
                f.write(json.dumps(j) + "\n")
                n += 1
    print(f"{n} trace records -> {a.out}")
    return 0


def load_trace(path):
    started, candidates = {}, {}
    for line in open(path):
        j = json.loads(line)
        if j["kind"] == "task_started" and j.get("workflow") == "investigation":
            started[j["task_id"]] = j
        elif j["kind"] == "candidates":
            candidates[j["task_id"]] = j
    return started, candidates


def fault_records(run):
    recs = [json.loads(l) for l in open(os.path.join(run, "tasks.jsonl")) if l.strip()]
    return [r for r in recs if not r["scenario"].startswith("N")]


def cmd_prepare(a):
    started, candidates = load_trace(a.trace)
    n, missing = 0, []
    with open(a.out, "w") as f:
        for r in sorted(fault_records(a.run), key=lambda x: x["id"]):
            rep = c1_eval.load_report(a.run, r)
            if not rep:
                continue
            tid = rep["task_id"]
            if tid not in started:
                missing.append(f"{r['id']} ({tid})")
                continue
            pre = (candidates.get(tid) or {}).get("t_ms")
            f.write(json.dumps({"id": r["id"], "task_id": tid, "event": started[tid]["event"],
                                "observations": rep.get("observations") or [],
                                "pre_assessment_ms": pre if isinstance(pre, int) else 0}) + "\n")
            n += 1
    print(f"{n} records -> {a.out}")
    for m in missing:
        print(f"  no task_started trace for {m}")
    return 0 if not missing else 1


def strip(a):
    return {k: v for k, v in (a or {}).items() if k not in ("source", "grounding")}


def cmd_score(a):
    replay = {}
    for line in open(a.replay):
        if line.strip():
            j = json.loads(line)
            replay[j["task_id"]] = j
    names = ("rule", "model", "replay")
    arms = {n: {"C": 0, "S": 0, "G": 0, "K": 0, "misled": 0} for n in names}
    faults = sorted(fault_records(a.run), key=lambda x: x["id"])
    unfaithful, agree, compared = [], 0, 0
    for r in faults:
        rep = c1_eval.load_report(a.run, r)
        x = replay.get(rep["task_id"]) if rep else None
        row = [r["id"]]
        per = c1_eval.arm_assessments(rep) if rep else {}
        if x:
            rd = rep["rd_report"]
            rec_rule = rd.get("rule_assessment") or strip(rd.get("assessment"))
            same_c = x["recomputed"]["category_candidates"] == rd.get("category_candidates")
            same_r = strip(x["recomputed"]["rule_assessment"]) == strip(rec_rule)
            if not (same_c and same_r):
                unfaithful.append(f"{r['id']}: candidates {'ok' if same_c else 'differ'}, "
                                  f"rule {'ok' if same_r else 'differ'}")
                x = None  # not scored (pre-registration)
        if x:
            per["replay"] = (x["assessment"], x["diagnosis_source"] == "model" and not x.get("fallback_reason"))
            live = per["model"][0]
            compared += 1
            agree += (live.get("category"), live.get("side")) == (x["assessment"].get("category"),
                                                                  x["assessment"].get("side"))
        for arm in names:
            asm, grounded = per.get(arm, ({}, False))
            sc = c1_eval.score_arm(r["scenario"], asm, grounded, rep.get("observations") if rep else [])
            for k in ("C", "S", "G", "K", "misled"):
                arms[arm][k] += sc[k]
            flags = "".join(k for k in ("C", "S", "G", "K") if not sc[k])
            note = ""
            if arm == "replay" and x and x.get("fallback_reason"):
                note = f" ({x['fallback_reason']})"
            row.append(f"{arm}:{sc['got']}{' -' + flags if flags else ''}{note}")
        print("  " + "  ".join(row))
    n = len(faults)
    for arm, m in arms.items():
        print(f"{arm:6s} C {m['C']}  S {m['S']}  C+S {m['C'] + m['S']}/{2 * n}  G {m['G']}  K {m['K']}"
              f"  misled A4 {m['misled']}")
    print(f"replayed and scored: {compared}/{n}; same category and side as the live model: {agree}/{compared}")
    for u in unfaithful:
        print(f"  not faithful, not scored: {u}")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    j = sub.add_parser("journal")
    j.add_argument("--board", default="192.168.0.200")
    j.add_argument("--run", help="read the journal kept with the results instead of the board's")
    j.add_argument("--out", required=True)
    p = sub.add_parser("prepare")
    p.add_argument("--run", required=True)
    p.add_argument("--trace", required=True)
    p.add_argument("--out", required=True)
    s = sub.add_parser("score")
    s.add_argument("--run", required=True)
    s.add_argument("--replay", required=True)
    a = ap.parse_args()
    return {"journal": cmd_journal, "prepare": cmd_prepare, "score": cmd_score}[a.cmd](a)


if __name__ == "__main__":
    sys.exit(main())
