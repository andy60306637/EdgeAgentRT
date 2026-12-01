#!/usr/bin/env python3
"""M4 end to end on the board: agentd.service (daemon, rule diagnosis) + edgeagent-helper.service
detect a fault in a demo unit, diagnose it, restart the unit through the helper and verify it.

Runs on the board as root (stdlib only). Units are runtime units in /run/systemd/system running
/root/m3/demo-*; faults use demo-worker's `once` mode (a fault a restart fixes) unless the
scenario is about a fault a restart does not fix. Each scenario starts from a clean state:
agentd restarted (its in-memory cooldowns cleared) and the helper's restart history removed.
That isolates scenarios; the limits themselves are exercised inside the scenarios.

  m4_e2e.py --out DIR [--only S1,S2]
"""

from __future__ import annotations

import argparse
import glob
import json
import os
import subprocess
import sys
import time

REPORTS = "/var/lib/edgeagent"
AUDIT = "/var/lib/edgeagent/audit.jsonl"
FIFO = "/run/edgeagent/events.fifo"
HELPER_STATE = "/var/lib/edgeagent-helper/state.json"
FLAGS = "/run/edgeagent-demo"
WORKER = "edgeagent-demo-worker.service"
BACKEND = "edgeagent-demo-backend.service"
BIN = "/root/m3"


def sh(cmd: str, check: bool = False) -> str:
    p = subprocess.run(cmd, shell=True, capture_output=True, text=True)
    if check and p.returncode != 0:
        raise RuntimeError(f"{cmd}: {p.stderr}")
    return p.stdout


def prop(unit: str, name: str) -> str:
    return sh(f"systemctl show {unit} -p {name} --value").strip()


def write_unit(unit: str, args: str, deps: str = "") -> None:
    os.makedirs(FLAGS, exist_ok=True)
    with open(f"/run/systemd/system/{unit}", "w") as f:
        f.write(f"[Unit]\nDescription=EdgeAgentRT demo ({unit})\n{deps}\n[Service]\n"
                f"ExecStart={BIN}/{args}\nRestart=no\nMemoryMax=900M\n")


def flag(name: str) -> str:
    path = os.path.join(FLAGS, name)
    open(path, "w").close()
    return path


def reset() -> None:
    sh("systemctl stop agentd.service")
    for u in (WORKER, BACKEND):
        sh(f"systemctl stop {u}; systemctl reset-failed {u}")
        if os.path.exists(f"/run/systemd/system/{u}"):
            os.remove(f"/run/systemd/system/{u}")
    sh("systemctl daemon-reload")
    sh("systemctl stop edgeagent-helper.service")
    if os.path.exists(HELPER_STATE):
        os.remove(HELPER_STATE)
    # The harness restarts both units for every scenario; that is not a crash loop, so clear
    # their start-rate counters (StartLimitBurst=5 per 300 s) first.
    sh("systemctl reset-failed edgeagent-helper.service agentd.service")
    sh("systemctl start edgeagent-helper.service", check=True)
    sh("systemctl start agentd.service", check=True)
    time.sleep(3)  # monitors take their baseline


def reports_since(t0: float) -> list[dict]:
    out = []
    for path in glob.glob(os.path.join(REPORTS, "task-*.json")):
        if os.path.getmtime(path) >= t0:
            with open(path) as f:
                out.append(json.load(f))
    return sorted(out, key=lambda r: r.get("started_at") or r.get("task_id"))


def wait_reports(t0: float, pred, timeout: float) -> list[dict]:
    end = time.time() + timeout
    while time.time() < end:
        rs = reports_since(t0)
        if pred(rs):
            return rs
        time.sleep(1)
    return reports_since(t0)


def recoveries(rs: list[dict]) -> list[tuple]:
    out = []
    for r in rs:
        rec = r.get("recovery") or {}
        acts = [(a.get("unit"), a.get("status"), a.get("code"), (a.get("helper") or {}).get("code"),
                 (a.get("verification") or {}).get("status")) for a in rec.get("actions", [])]
        out.append((r.get("event_type"), r.get("resource_id"), rec.get("status"), acts))
    return out


def helper_restarts(t0_mono_text: str = "") -> list[dict]:
    lines = sh("journalctl -u edgeagent-helper --no-pager -o cat --since '-10min'").splitlines()
    out = []
    for line in lines:
        if line.startswith("{") and '"helper_decision"' in line:
            out.append(json.loads(line)["result"])
    return out


def audit_since(offset: int) -> list[dict]:
    if not os.path.exists(AUDIT):
        return []
    with open(AUDIT) as f:
        f.seek(offset)
        return [json.loads(line) for line in f if line.strip()]


def run(name: str, fn, out_dir: str) -> dict:
    reset()
    t0 = time.time() - 0.5
    audit_off = os.path.getsize(AUDIT) if os.path.exists(AUDIT) else 0
    journal_since = time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(t0))
    ok, detail = fn(t0)
    rs = reports_since(t0)
    helper = [json.loads(line)["result"] for line in
              sh(f"journalctl -u edgeagent-helper --no-pager -o cat --since '{journal_since}'").splitlines()
              if line.startswith("{") and '"helper_decision"' in line]
    row = {"scenario": name, "ok": ok, "detail": detail, "recoveries": recoveries(rs),
           "helper": [(h.get("status"), h.get("code")) for h in helper],
           "audit": [(a.get("kind"), a.get("unit"), a.get("status")) for a in audit_since(audit_off)],
           "durations_ms": [r.get("duration_ms") for r in rs]}
    with open(os.path.join(out_dir, f"{name}.reports.json"), "w") as f:
        json.dump(rs, f, indent=1)
    print(json.dumps(row), flush=True)
    return row


# ---- scenarios ---------------------------------------------------------------------------

def s1_crash_once(t0):
    """F03: the worker crashes once; restarted, it stays up."""
    write_unit(WORKER, f"demo-worker once {flag('w')} crash 3 2 -- idle")
    sh("systemctl daemon-reload; systemctl start " + WORKER)
    rs = wait_reports(t0, lambda rs: any((r.get("recovery") or {}).get("status") == "recovered" for r in rs), 90)
    up = prop(WORKER, "ActiveState") == "active"
    rec = recoveries(rs)
    return (up and any(x[2] == "recovered" for x in rec)), f"worker {prop(WORKER, 'ActiveState')}; {rec}"


def s2_crash_loop(t0):
    """F03, a fault a restart does not fix: one restart, verification fails, then no restart loop."""
    write_unit(WORKER, "demo-worker crash 3 2")
    sh("systemctl daemon-reload; systemctl start " + WORKER)
    time.sleep(45)  # several failures of the unit in this window
    rs = reports_since(t0)
    rec = recoveries(rs)
    restarts = [a for r in rs for a in (r.get("recovery") or {}).get("actions", []) if a.get("helper")]
    statuses = [x[2] for x in rec]
    # Later failures of the unit are either refused (cooldown) or coalesced into the first event;
    # what must hold is a single restart and an honest "not_recovered".
    ok = len(restarts) == 1 and "not_recovered" in statuses
    return ok, f"helper calls {len(restarts)}; {rec}"


def s3_cpu_once(t0):
    """F01: the worker burns every core once; the CPU monitor fires, the helper confirms via cgroup."""
    write_unit(WORKER, f"demo-worker once {flag('w')} cpu 6 -- idle")
    sh("systemctl daemon-reload; systemctl start " + WORKER)
    rs = wait_reports(t0, lambda rs: any((r.get("recovery") or {}).get("status") == "recovered" for r in rs), 90)
    rec = recoveries(rs)
    reason = [a.get("reason") for r in rs for a in (r.get("recovery") or {}).get("actions", [])]
    return any(x[2] == "recovered" for x in rec) and "cpu" in reason, f"reasons {reason}; {rec}"


def s4_memory_once(t0):
    """F02: the worker holds 700 MiB once; a memory_pressure event arrives through the FIFO."""
    write_unit(WORKER, f"demo-worker once {flag('w')} mem 700 -- idle")
    sh("systemctl daemon-reload; systemctl start " + WORKER)
    time.sleep(6)
    with open(FIFO, "w") as f:
        f.write(json.dumps({"type": "memory_pressure", "source": "external_monitor", "severity": "warning",
                            "resource_id": "system", "data": {"note": "M4 e2e"}}) + "\n")
    rs = wait_reports(t0, lambda rs: any((r.get("recovery") or {}).get("status") == "recovered" for r in rs), 90)
    rec = recoveries(rs)
    reason = [a.get("reason") for r in rs for a in (r.get("recovery") or {}).get("actions", [])]
    rss = sh(f"ps -o pid,rss,comm | grep demo-worker").strip()
    return any(x[2] == "recovered" for x in rec) and "memory" in reason, f"reasons {reason}; now: {rss}; {rec}"


def s5_dependency_once(t0):
    """F08: the backend dies once, the worker fails on it; both end up running again."""
    write_unit(BACKEND, f"demo-backend once {flag('b')} serve 7701 2 7 -- serve 7701 0 0")
    write_unit(WORKER, f"demo-worker once {flag('w')} client demo-backend 7701 4 5 -- client demo-backend 7701 0 0",
               deps=f"Wants={BACKEND}\nAfter={BACKEND}")
    sh(f"systemctl daemon-reload; systemctl start {BACKEND}; sleep 0.5; systemctl start {WORKER}")
    def both_up(rs):
        return (prop(WORKER, "ActiveState") == "active" and prop(BACKEND, "ActiveState") == "active"
                and len(rs) >= 1 and not os.path.exists(os.path.join(FLAGS, "b")))
    rs = wait_reports(t0, both_up, 120)
    time.sleep(12)  # let any queued event finish
    rs = reports_since(t0)
    rec = recoveries(rs)
    restarted = {}
    for r in rs:
        for a in (r.get("recovery") or {}).get("actions", []):
            if (a.get("helper") or {}).get("status") == "done":
                restarted[a["unit"]] = restarted.get(a["unit"], 0) + 1
    ok = (prop(WORKER, "ActiveState") == "active" and prop(BACKEND, "ActiveState") == "active"
          and all(v == 1 for v in restarted.values()) and BACKEND in restarted)
    return ok, f"restarted {restarted}; {rec}"


def s6_dependency_cascade(t0):
    """F08 with a cascade: the worker fails at its first refused connection, before the backend
    can be restarted. Both are restarted once, the backend (root cause) first."""
    write_unit(BACKEND, f"demo-backend once {flag('b')} serve 7702 2 7 -- serve 7702 0 0")
    write_unit(WORKER, f"demo-worker once {flag('w')} client demo-backend 7702 1 5 -- client demo-backend 7702 0 0",
               deps=f"Wants={BACKEND}\nAfter={BACKEND}")
    sh(f"systemctl daemon-reload; systemctl start {BACKEND}; sleep 0.5; systemctl start {WORKER}")
    def both_up(rs):
        return (prop(WORKER, "ActiveState") == "active" and prop(BACKEND, "ActiveState") == "active"
                and len(rs) >= 1 and not os.path.exists(os.path.join(FLAGS, "w")))
    wait_reports(t0, both_up, 120)
    time.sleep(12)
    rs = reports_since(t0)
    order = []
    for r in rs:
        for a in (r.get("recovery") or {}).get("actions", []):
            if (a.get("helper") or {}).get("status") == "done":
                order.append(a["unit"])
    ok = (prop(WORKER, "ActiveState") == "active" and prop(BACKEND, "ActiveState") == "active"
          and sorted(order) == sorted([BACKEND, WORKER]) and order[0] == BACKEND)
    return ok, f"restart order {order}; {recoveries(rs)}"


SCENARIOS = {"S1": s1_crash_once, "S2": s2_crash_loop, "S3": s3_cpu_once, "S4": s4_memory_once,
             "S5": s5_dependency_once, "S6": s6_dependency_cascade}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    ap.add_argument("--only", default="")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    rows = []
    try:
        for name, fn in SCENARIOS.items():
            if a.only and name not in a.only.split(","):
                continue
            rows.append(run(name, fn, a.out))
    finally:
        sh("systemctl stop agentd.service")
        for u in (WORKER, BACKEND):
            sh(f"systemctl stop {u}; systemctl reset-failed {u}")
            if os.path.exists(f"/run/systemd/system/{u}"):
                os.remove(f"/run/systemd/system/{u}")
        sh("systemctl daemon-reload")
    with open(os.path.join(a.out, "results.jsonl"), "w") as f:
        for r in rows:
            f.write(json.dumps(r) + "\n")
    print(f"=== M4 E2E DONE {sum(r['ok'] for r in rows)}/{len(rows)} passed", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
