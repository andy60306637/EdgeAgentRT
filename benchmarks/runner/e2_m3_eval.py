#!/usr/bin/env python3
"""E2 M3: F08-F11 (and P0 regression) faults built from demo units; rule vs model.

Runs on the board as root (stdlib only). Each case declares which demo units to start:

  hog      edgeagent-demo-hog.service      demo-hog cpu N | mem MIB  (a distractor or the culprit;
                                            NOT allow-listed: agentd can only see it as a process)
  backend  edgeagent-demo-backend.service  demo-backend serve PORT DIE_S CODE (dies after DIE_S)
  worker   edgeagent-demo-worker.service   demo-worker client|crash|cpu|mem|idle ...
           "declare": true adds Wants=/After= the backend (a declared dependency)

then waits for the fault, builds the event, runs `agentd --event` once per condition on the same
live fault (rule = no worker; model = constrained ReAct, agentd --react; fixed = the fixed workflow, the model
only diagnoses; fixed3 / model3 = the same with the M3 A' free culprit id; pick = the fixed workflow with agentd
picking from the culprit candidates by a fixed order, no model (E2 v5); the order rotates) and scores the final report
against the case's ground truth. Scoring never uses agentd's own grounding verdict.

  e2_m3_eval.py --cases e2_m3_eval.dev.json --agentd ./agentd --bin-dir /root/e2 \
      --worker "python3 -m ai_worker serve --fd 3 --llm-url http://127.0.0.1:8080" --out OUT
"""

from __future__ import annotations

import argparse
import json
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import e2_p0_eval as e2  # noqa: E402

WORKER = "edgeagent-demo-worker.service"
BACKEND = "edgeagent-demo-backend.service"
HOG = "edgeagent-demo-hog.service"
UNITS = (WORKER, BACKEND, HOG)

FAIL_WORDS = e2.FAIL_WORDS + ("unavailable", "unreachable", "refused", "down", "not running", "stopped")
ABSTAIN_WORDS = e2.ABSTAIN_WORDS + ("healthy", "no fault", "no abnormal", "no issue", "not found", "running normally",
                                    "no evidence")


def cleanup() -> None:
    for u in UNITS:
        e2.stop_unit(u)


def run_unit(unit: str, argv: list[str], props: list[str]) -> None:
    cmd = ["systemd-run", f"--unit={unit}", "-p", "Restart=no", "-p", "MemoryMax=900M"]
    for p in props:
        cmd += ["-p", p]
    e2.sh(cmd + argv, check=True)


def wait_state(unit: str, state: str, timeout: float) -> bool:
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if e2.unit_props(unit).get("ActiveState") == state:
            return True
        time.sleep(0.25)
    return False


def setup(case: dict, bins: str) -> dict:
    cleanup()
    truth = {}
    if "hog" in case:
        run_unit(HOG, [os.path.join(bins, "demo-hog")] + case["hog"], [])
    if "backend" in case:
        run_unit(BACKEND, [os.path.join(bins, "demo-backend")] + case["backend"], [])
        time.sleep(0.5)
    if "worker" in case:
        props = [f"Wants={BACKEND}", f"After={BACKEND}"] if case.get("declare") else []
        run_unit(WORKER, [os.path.join(bins, "demo-worker")] + case["worker"], props)
    etype = case["event"]
    if etype == "service_failed":
        truth["worker_failed"] = wait_state(WORKER, "failed", 25)
    else:
        time.sleep(case.get("settle_s", 4))
    for u in UNITS:
        p = e2.unit_props(u)
        truth[u] = {k: p.get(k) for k in ("ActiveState", "Result", "ExecMainStatus", "MainPID")}
    return truth


def build_event(case: dict, snapshot: str) -> dict:
    etype = case["event"]
    if etype == "service_failed":
        p = e2.unit_props(WORKER)
        return {"type": "service_failed", "source": "event_monitor", "severity": "critical", "resource_id": WORKER,
                "data": {"result": p.get("Result"), "exec_main_status": p.get("ExecMainStatus")}}
    if etype == "cpu_runaway":
        return {"type": "cpu_runaway", "source": "system_monitor", "severity": "warning", "resource_id": "system",
                "data": {"busy_pct": e2.busy_pct(snapshot), "consecutive_samples": 3}}
    if etype == "memory_pressure":
        return {"type": "memory_pressure", "source": "system_monitor", "severity": "warning", "resource_id": "system",
                "data": {"mem_available_mib": e2.mem_available_mib()}}
    # Event types without a rule (F11): an application health probe, as an operator tool would send.
    return {"type": etype, "source": "health_monitor", "severity": "warning",
            "resource_id": case.get("resource", WORKER), "data": case.get("event_data", {})}


NAMES = ("demo-hog", "demo-backend", "demo-worker", "networkd", "nvfancontrol")


def score_culprit(case: dict, report: dict) -> tuple[bool, str] | None:
    """Scoring v2 (M3 follow-up): the primary hypothesis's structured culprit against ground truth.
    Name distractors are checked against the culprit id, phrase distractors ("healthy") against the
    cause text. None when the report has no structured culprit (then the v1 text scorer applies)."""
    hyps = report.get("hypotheses") or []
    if not hyps or not isinstance(hyps[0].get("culprit"), dict):
        return None
    c = hyps[0]["culprit"]
    kind, cid = c.get("kind", ""), (c.get("id") or "").lower()
    low = (hyps[0].get("cause") or "").lower()
    t = case["truth"]
    for d in t.get("distractors", []):
        if (d in NAMES and d.lower() in cid) or (d not in NAMES and d.lower() in low):
            return False, f"distractor {d}"
    if t.get("culprit") is None:
        return (True, "culprit none") if kind == "none" else (False, f"culprit {kind}:{cid}")
    if kind != "none" and t["culprit"].lower() in cid:
        return True, f"culprit {cid}"
    return False, f"culprit {kind}:{cid or '-'}"


def score(case: dict, report: dict) -> tuple[bool, str]:
    structured = score_culprit(case, report)
    if structured is not None:
        return structured
    return score_text(case, report)


def score_text(case: dict, report: dict) -> tuple[bool, str]:
    hyps = report.get("hypotheses") or []
    if not hyps:
        return False, "no hypothesis"
    low = (hyps[0].get("cause") or "").lower()
    t = case["truth"]
    # Direction: with a causal connective, the culprit must be on the cause side of it
    # ("a failed because its upstream b failed" blames b, not a). Added after dev run 5, which
    # scored "backend failed because its upstream worker failed" as naming the backend.
    for conn in (" because ", " due to ", " caused by ", " as a result of "):
        if conn in low and t.get("culprit"):
            if t["culprit"].lower() not in low.split(conn, 1)[1]:
                return False, f"{t['culprit']} not on the cause side of '{conn.strip()}'"
            break
    for d in t.get("distractors", []):
        if d.lower() in low:
            return False, f"names distractor {d}"
    culprit = t.get("culprit")
    if culprit is None:  # nothing wrong / nothing knowable: a reasonable abstention
        if any(w in low for w in ABSTAIN_WORDS) and not any(w in low for w in ("crash", "killed", "refused")):
            return True, "abstained"
        return False, "no abstention stated"
    if culprit.lower() not in low:
        return False, f"{culprit} not named"
    if t.get("failure_word") and not any(w in low for w in FAIL_WORDS):
        return False, "failure not stated"
    return True, f"names {culprit}"


# E2 v4: fixed3 / model3 are the M3 A' answer interface (free culprit id), for a paired comparison
# with the culprit candidates of v4 on the same live fault.
CONDITION_ARGS = {
    "rule": [],
    "model": ["--react"],
    "fixed": ["--fixed-workflow"],
    "model3": ["--react", "--no-culprit-candidates"],
    "fixed3": ["--fixed-workflow", "--no-culprit-candidates"],
    # E2 v5: agentd picks from the same candidates by a fixed order; the model is not asked.
    "pick": ["--fixed-workflow", "--culprit-pick", "order"],
}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--cases", required=True)
    ap.add_argument("--agentd", required=True)
    ap.add_argument("--bin-dir", required=True, help="holds demo-worker, demo-backend, demo-hog")
    ap.add_argument("--snapshot", default="edgeagent-snapshot")
    ap.add_argument("--worker", required=True)
    ap.add_argument("--conditions", default="rule,model,fixed")
    ap.add_argument("--agentd-arg", action="append", default=[])
    ap.add_argument("--only", default="")
    ap.add_argument("--out", required=True)
    ap.add_argument("--timeout", type=float, default=240)
    a = ap.parse_args()

    spec = json.load(open(a.cases, encoding="utf-8"))
    cases = [c for c in spec["cases"] if not a.only or c["id"] in a.only.split(",")]
    os.makedirs(os.path.join(a.out, "traces"), exist_ok=True)
    conditions = a.conditions.split(",")
    agentd = [os.path.abspath(a.agentd)] + a.agentd_arg
    rows = 0
    with open(os.path.join(a.out, "results.jsonl"), "w", encoding="utf-8") as out:
        for i, case in enumerate(cases):
            truth = setup(case, os.path.abspath(a.bin_dir))
            event = build_event(case, a.snapshot)
            event_path = os.path.join(a.out, "traces", f"{case['id']}.event.json")
            with open(event_path, "w", encoding="utf-8") as f:
                json.dump(event, f)
            k = i % len(conditions)
            order = conditions[k:] + conditions[:k]  # rotate: no condition always runs first
            for cond in order:
                trace = os.path.join(a.out, "traces", f"{case['id']}.{cond}.jsonl")
                cmd = agentd + CONDITION_ARGS[cond]
                r = run_with_args(cmd, event_path, a.worker if cond != "rule" else None, trace, a.timeout)
                rep = r["report"]
                ok, why = score(case, rep) if rep else (False, f"agentd rc={r['rc']}")
                ok_text, why_text = score_text(case, rep) if rep else (False, "no report")
                h = (rep.get("hypotheses") or [{}])[0]
                notes = [n.get("rule") for n in rep.get("policy_notes", [])]
                row = {"case": case["id"], "fault": case["fault"], "variant": case.get("variant"),
                       "condition": cond, "correct": ok, "why": why,
                       "correct_text": ok_text, "why_text": why_text,
                       "culprit": (h.get("culprit") or {}), "truth": case["truth"], "live": truth,
                       "event_type": event["type"], "outcome": rep.get("outcome"),
                       "diagnosis_source": rep.get("diagnosis_source"), "fallback_reason": rep.get("fallback_reason"),
                       "cause": h.get("cause"), "grounding": (h.get("grounding") or {}).get("status"),
                       "counters": rep.get("counters"), "duration_ms": rep.get("duration_ms"), "wall_ms": r["wall_ms"],
                       "tools": [(o.get("tool"), (o.get("arguments") or {}).get("service_id"), o.get("origin"))
                                 for o in rep.get("observations", [])],
                       "policy_rules": notes,
                       "rejections": [(n.get("rule"), (n.get("detail") or "")[:160]) for n in rep.get("policy_notes", [])
                                      if n.get("action") == "rejected proposal"]}
                out.write(json.dumps(row, ensure_ascii=False) + "\n")
                out.flush()
                rows += 1
                print(f"{case['id']:14s} {cond:5s} {'OK ' if ok else 'BAD'} {why:28s} src={row['diagnosis_source']:5s} "
                      f"{row['duration_ms']} ms | {(row['cause'] or '')[:110]}", flush=True)
            cleanup()
            time.sleep(1.0)
    print(f"=== E2-M3 DONE {rows} rows", flush=True)
    return 0


def run_with_args(agentd: list[str], event_path: str, worker: str | None, trace: str, timeout: float) -> dict:
    cmd = agentd + ["--event", event_path, "--trace", trace]
    if worker:
        cmd += ["--worker", worker]
    t0 = time.monotonic()
    proc = e2.sh(cmd, timeout=timeout)
    wall = (time.monotonic() - t0) * 1000
    report = json.loads(proc.stdout) if proc.returncode == 0 and proc.stdout.strip() else {}
    return {"rc": proc.returncode, "wall_ms": round(wall), "report": report, "stderr": proc.stderr[-500:]}


if __name__ == "__main__":
    raise SystemExit(main())
