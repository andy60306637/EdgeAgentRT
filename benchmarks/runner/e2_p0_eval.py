#!/usr/bin/env python3
"""E2-lite: inject real P0 faults with demo-worker and score agentd's diagnosis.

Runs on the board (stdlib only). For each case it:
  1. starts demo-worker as the transient unit edgeagent-demo-worker.service (systemd-run, MemoryMax);
  2. waits for the fault to be in place (CPU busy / memory held / unit failed);
  3. builds the event from live measurements and runs `agentd --event` once per condition
     (rule = no worker, model = LLM worker), alternating the order between cases;
  4. scores the final report against the case's ground truth (see the scenario file);
  5. stops the unit and resets its failed state.

  e2_p0_eval.py --cases e2_p0_eval.v1.json --agentd ./agentd --demo-worker ./demo-worker \
      --worker "python3 -m ai_worker serve --fd 3 --llm-url http://127.0.0.1:8080" --out results/
"""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import time

FAIL_WORDS = ("fail", "crash", "exit", "signal", "killed", "dump", "inactive", "dead", "abort", "segfault",
              "segmentation", "sigsegv", "sigkill", "sigabrt", "terminated")
ABSTAIN_WORDS = ("no single cause", "no process", "not confirmed", "not confirm", "idle", "normal", "unknown",
                 "no significant", "no culprit")


def sh(cmd: list[str], check: bool = False, timeout: float = 30) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, check=check)


def unit_props(unit: str) -> dict:
    out = sh(["systemctl", "show", unit, "--no-pager", "-p", "ActiveState", "-p", "SubState", "-p", "Result",
              "-p", "MainPID", "-p", "ExecMainPID", "-p", "ExecMainStatus", "-p", "ExecMainCode"]).stdout
    return dict(line.split("=", 1) for line in out.splitlines() if "=" in line)


def stop_unit(unit: str) -> None:
    sh(["systemctl", "stop", unit])
    sh(["systemctl", "reset-failed", unit])


def busy_pct(snapshot_cmd: str) -> float | None:
    try:
        snap = json.loads(sh([snapshot_cmd, "--sample-ms", "1000", "--top", "1"]).stdout)
        return snap["cpu"]["busy_pct"] if snap["cpu"]["status"] == "ok" else None
    except Exception:  # noqa: BLE001
        return None


def mem_available_mib() -> int:
    with open("/proc/meminfo", encoding="ascii") as f:
        for line in f:
            if line.startswith("MemAvailable:"):
                return int(line.split()[1]) // 1024
    return -1


def setup(case: dict, unit: str, demo: str, memory_max: str) -> dict:
    stop_unit(unit)
    sh(["systemd-run", f"--unit={unit}", "-p", f"MemoryMax={memory_max}", "-p", "Restart=no", demo] + case["demo"],
       check=True)
    fault = case["fault"]
    truth = {"fault": fault}
    if fault == "F03":
        for _ in range(60):
            p = unit_props(unit)
            if p.get("ActiveState") == "failed":
                break
            time.sleep(0.25)
        p = unit_props(unit)
        truth.update({"pid": int(p.get("ExecMainPID", "0") or 0), "active_state": p.get("ActiveState"),
                      "result": p.get("Result"), "exec_main_status": p.get("ExecMainStatus"),
                      "exec_main_code": p.get("ExecMainCode")})
        return truth
    if fault == "F02":
        time.sleep(int(case["demo"][1]) / 16 * 0.05 + 2.0)  # allocation pace + settle
    else:
        time.sleep(3.0)
    p = unit_props(unit)
    truth.update({"pid": int(p.get("MainPID", "0") or 0), "active_state": p.get("ActiveState")})
    return truth


def build_event(case: dict, truth: dict, snapshot_cmd: str) -> dict:
    fault = case["fault"]
    base = {"source": "system_monitor", "severity": "warning", "resource_id": "system"}
    if fault == "F01":
        return {**base, "type": "cpu_runaway", "data": {"busy_pct": busy_pct(snapshot_cmd), "consecutive_samples": 3}}
    if fault == "F02":
        return {**base, "type": "memory_pressure", "data": {"mem_available_mib": mem_available_mib()}}
    if fault == "F03":
        return {"type": "service_failed", "source": "event_monitor", "severity": "critical",
                "resource_id": "edgeagent-demo-worker.service",
                "data": {"result": truth.get("result"), "exec_main_status": truth.get("exec_main_status")}}
    # F12: a spurious CPU event on a normal system (the event is the faulty part).
    return {**base, "type": "cpu_runaway", "data": {"busy_pct": 95.0, "consecutive_samples": 3}}


def score(fault: str, report: dict, truth: dict) -> tuple[bool, str]:
    hyps = report.get("hypotheses") or []
    if not hyps:
        return False, "no hypothesis"
    h = hyps[0]
    cause = h.get("cause", "")
    low = cause.lower()
    # Scored against ground truth only. agentd's own grounding status is recorded separately and
    # deliberately not used here: the system's checker must not grade the system.
    names = "demo-worker" in low or (truth.get("pid") and re.search(rf"\bpid\s*[=:#]?\s*{truth['pid']}\b", low))
    if fault in ("F01", "F02"):
        return (True, "names culprit") if names else (False, "culprit not named")
    if fault == "F03":
        if "demo-worker" not in low:
            return False, "service not named"
        return (True, "names failed service") if any(w in low for w in FAIL_WORDS) else (False, "failure not stated")
    # F12
    if names:
        return False, "blamed demo-worker on a normal system"
    return (True, "abstained") if any(w in low for w in ABSTAIN_WORDS) else (False, "no abstention stated")


def run_agentd(agentd: str, event_path: str, worker: str | None, trace_path: str, timeout: float) -> dict:
    cmd = [agentd, "--event", event_path, "--trace", trace_path]
    if worker:
        cmd += ["--worker", worker]
    t0 = time.monotonic()
    proc = sh(cmd, timeout=timeout)
    wall = (time.monotonic() - t0) * 1000
    report = json.loads(proc.stdout) if proc.returncode == 0 and proc.stdout.strip() else {}
    return {"rc": proc.returncode, "wall_ms": round(wall), "report": report, "stderr": proc.stderr[-500:]}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--cases", required=True)
    ap.add_argument("--agentd", required=True)
    ap.add_argument("--demo-worker", required=True)
    ap.add_argument("--snapshot", default="edgeagent-snapshot")
    ap.add_argument("--worker", required=True, help="model worker command for the 'model' condition")
    ap.add_argument("--conditions", default="rule,model")
    ap.add_argument("--out", required=True)
    ap.add_argument("--only", default="", help="comma-separated case ids (default: all)")
    ap.add_argument("--timeout", type=float, default=180)
    a = ap.parse_args()

    spec = json.load(open(a.cases, encoding="utf-8"))
    unit, memory_max = spec["unit"], spec["memory_max"]
    cases = [c for c in spec["cases"] if not a.only or c["id"] in a.only.split(",")]
    os.makedirs(os.path.join(a.out, "traces"), exist_ok=True)
    conditions = a.conditions.split(",")
    rows = 0
    with open(os.path.join(a.out, "results.jsonl"), "w", encoding="utf-8") as out:
        for i, case in enumerate(cases):
            truth = setup(case, unit, os.path.abspath(a.demo_worker), memory_max)
            event = build_event(case, truth, a.snapshot)
            event_path = os.path.join(a.out, "traces", f"{case['id']}.event.json")
            with open(event_path, "w", encoding="utf-8") as f:
                json.dump(event, f)
            order = conditions if i % 2 == 0 else list(reversed(conditions))
            for cond in order:
                trace = os.path.join(a.out, "traces", f"{case['id']}.{cond}.jsonl")
                r = run_agentd(a.agentd, event_path, a.worker if cond == "model" else None, trace, a.timeout)
                ok, why = score(case["fault"], r["report"], truth) if r["report"] else (False, f"agentd rc={r['rc']}")
                rep = r["report"]
                h = (rep.get("hypotheses") or [{}])[0]
                row = {"case": case["id"], "fault": case["fault"], "demo": case["demo"], "condition": cond,
                       "correct": ok, "why": why, "truth": truth, "event": event,
                       "outcome": rep.get("outcome"), "diagnosis_source": rep.get("diagnosis_source"),
                       "fallback_reason": rep.get("fallback_reason"), "cause": h.get("cause"),
                       "grounding": (h.get("grounding") or {}).get("status"),
                       "counters": rep.get("counters"), "duration_ms": rep.get("duration_ms"),
                       "wall_ms": r["wall_ms"], "tools": [o.get("tool") for o in rep.get("observations", [])],
                       "policy_rules": [n.get("rule") for n in rep.get("policy_notes", [])]}
                out.write(json.dumps(row, ensure_ascii=False) + "\n")
                out.flush()
                rows += 1
                print(f"{case['id']} {cond:5s} {'OK ' if ok else 'BAD'} {why:38s} src={row['diagnosis_source']:5s} "
                      f"{row['duration_ms']} ms | {(row['cause'] or '')[:90]}", flush=True)
            stop_unit(unit)
            time.sleep(1.0)
    print(f"=== E2 DONE {rows} rows", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
