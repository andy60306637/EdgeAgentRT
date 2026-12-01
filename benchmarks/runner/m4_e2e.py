#!/usr/bin/env python3
"""M4 end to end on the board: agentd.service (daemon, rule diagnosis) + edgeagent-helper.service
detect a fault in a demo unit, diagnose it, restart the unit through the helper and verify it.

Runs on the board as root (stdlib only). Units are runtime units in /run/systemd/system running
/root/m3/demo-*; faults use demo-worker's `once` mode (a fault a restart fixes) unless the
scenario is about a fault a restart does not fix. Each scenario starts from a clean state:
agentd restarted (its in-memory cooldowns cleared) and the helper's restart history removed.
That isolates scenarios; the limits themselves are exercised inside the scenarios.

The shipped policy puts the backend at "approval" (ADR-22): S5/S6 grant it with edgeagent-ctl as
root and measure the wait; A1-A4 cover deny, refusals, expiry and the re-check after a grant.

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
HOG = "edgeagent-demo-hog.service"
LLM = "edgeagent-llm.service"
BIN = "/root/m3"
CTL = "/usr/bin/edgeagent-ctl"
POLICY = "/etc/edgeagentrt/recovery-policy.json"


def sh(cmd: str, check: bool = False) -> str:
    p = subprocess.run(cmd, shell=True, capture_output=True, text=True)
    if check and p.returncode != 0:
        raise RuntimeError(f"{cmd}: {p.stderr}")
    return p.stdout


def prop(unit: str, name: str) -> str:
    return sh(f"systemctl show {unit} -p {name} --value").strip()


def write_unit(unit: str, args: str, deps: str = "", memory_max: str = "900M") -> None:
    os.makedirs(FLAGS, exist_ok=True)
    with open(f"/run/systemd/system/{unit}", "w") as f:
        f.write(f"[Unit]\nDescription=EdgeAgentRT demo ({unit})\n{deps}\n[Service]\n"
                f"ExecStart={BIN}/{args}\nRestart=no\nMemoryMax={memory_max}\n")


def flag(name: str) -> str:
    path = os.path.join(FLAGS, name)
    open(path, "w").close()
    return path


def reset() -> None:
    sh("systemctl stop agentd.service")
    for u in (WORKER, BACKEND, HOG):
        sh(f"systemctl stop {u}; systemctl reset-failed {u}")
        if os.path.exists(f"/run/systemd/system/{u}"):
            os.remove(f"/run/systemd/system/{u}")
    sh(f"systemctl stop {LLM}; systemctl reset-failed {LLM}")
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


# ---- operator approvals (ADR-22) ---------------------------------------------------------

def ctl(args: str, user: str = "root") -> dict:
    prefix = "" if user == "root" else f"systemd-run --uid={user} --pipe --wait -q "
    p = subprocess.run(f"{prefix}{CTL} --json {args}", shell=True, capture_output=True, text=True)
    lines = p.stdout.strip().splitlines()
    try:
        out = json.loads(lines[-1])
    except (ValueError, IndexError):
        out = {"raw": (p.stdout + p.stderr).strip()[-300:]}
    out["exit"] = p.returncode
    return out


def pending_approval(rs: list[dict], unit: str) -> str:
    for r in rs:
        for a in (r.get("recovery") or {}).get("actions", []):
            if a.get("unit") == unit and a.get("code") == "approval_required":
                return a.get("approval_id", "")
    return ""


def wait_pending(t0: float, unit: str, timeout: float) -> tuple[str, float]:
    rs = wait_reports(t0, lambda rs: bool(pending_approval(rs, unit)), timeout)
    return pending_approval(rs, unit), time.time()


def grant(t0: float, unit: str, timeout: float = 120) -> dict:
    """Wait for the approval request on `unit`, then approve it as root (the operator)."""
    aid, asked = wait_pending(t0, unit, timeout)
    if not aid:
        return {"approval_id": "", "reply": {}}
    time.sleep(2)  # an operator reading the request
    reply = ctl(f"approve {aid} {unit}")
    return {"approval_id": aid, "reply": reply, "asked_after_s": round(asked - t0, 1)}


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
    g = grant(t0, BACKEND)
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
          and all(v == 1 for v in restarted.values()) and BACKEND in restarted
          and g["reply"].get("code") == "granted")
    return ok, f"approval {g}; restarted {restarted}; {rec}"


def s6_dependency_cascade(t0):
    """F08 with a cascade: the worker fails at its first refused connection, before the backend
    can be restarted. Both are restarted once, the backend (root cause) first."""
    write_unit(BACKEND, f"demo-backend once {flag('b')} serve 7702 2 7 -- serve 7702 0 0")
    write_unit(WORKER, f"demo-worker once {flag('w')} client demo-backend 7702 1 5 -- client demo-backend 7702 0 0",
               deps=f"Wants={BACKEND}\nAfter={BACKEND}")
    sh(f"systemctl daemon-reload; systemctl start {BACKEND}; sleep 0.5; systemctl start {WORKER}")
    g = grant(t0, BACKEND)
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
          and sorted(order) == sorted([BACKEND, WORKER]) and order[0] == BACKEND
          and g["reply"].get("code") == "granted")
    return ok, f"approval {g}; restart order {order}; {recoveries(rs)}"


def backend_fails_once(port: int) -> None:
    write_unit(BACKEND, f"demo-backend once {flag('b')} serve {port} 2 7 -- serve {port} 0 0")
    sh(f"systemctl daemon-reload; systemctl start {BACKEND}")


def helper_calls(rs: list[dict]) -> list:
    return [(a.get("unit"), (a.get("helper") or {}).get("code")) for r in rs
            for a in (r.get("recovery") or {}).get("actions", []) if a.get("helper")]


def a1_deny(t0):
    """The operator denies: nothing is restarted, the decision is audited."""
    backend_fails_once(7711)
    aid, _ = wait_pending(t0, BACKEND, 60)
    reply = ctl(f"deny {aid} {BACKEND} --note 'e2e: leave it'")
    time.sleep(8)
    rs = reports_since(t0)
    again = ctl(f"approve {aid} {BACKEND}")
    ok = (bool(aid) and reply.get("code") == "denied" and not helper_calls(rs)
          and prop(BACKEND, "ActiveState") == "failed" and again.get("code") == "not_found")
    return ok, (f"approval {aid}; deny {reply.get('code')}; approve afterwards {again.get('code')}; "
                f"helper calls {helper_calls(rs)}; backend {prop(BACKEND, 'ActiveState')}")


def a2_refusals(t0):
    """Who and what: agentd's own user (the AI worker's) and nobody cannot decide; the unit must
    match; a grant is single use."""
    backend_fails_once(7712)
    aid, _ = wait_pending(t0, BACKEND, 60)
    as_agent = ctl(f"approve {aid} {BACKEND}", user="edgeagent")
    as_nobody = ctl("list", user="nobody")
    wrong_unit = ctl(f"approve {aid} {WORKER}")
    listed = ctl("list")
    granted = ctl(f"approve {aid} {BACKEND}")
    replay = ctl(f"approve {aid} {BACKEND}")
    rs = wait_reports(t0, lambda rs: any(r.get("outcome") == "approved_action" for r in rs), 60)
    done = [r for r in rs if r.get("outcome") == "approved_action"]
    status = (done[0].get("recovery") or {}).get("status") if done else None
    ok = (bool(aid) and as_agent.get("code") == "peer_not_allowed" and as_nobody.get("exit") == 2
          and wrong_unit.get("code") == "unit_mismatch" and len(listed.get("approvals", [])) == 1
          and granted.get("code") == "granted" and replay.get("code") in ("already_decided", "not_found")
          and status == "recovered")
    return ok, (f"as edgeagent {as_agent.get('code')}; as nobody exit {as_nobody.get('exit')} "
                f"{as_nobody.get('raw', '')[-80:]}; wrong unit {wrong_unit.get('code')}; listed "
                f"{len(listed.get('approvals', []))}; root {granted.get('code')}; replay {replay.get('code')}; "
                f"executed {status}")


def a3_expiry(t0):
    """No decision within the TTL (30 s here): dropped, audited, nothing done."""
    with open(POLICY) as f:
        original = f.read()
    try:
        p = json.loads(original)
        p["restart_service"]["approval_ttl_s"] = 30
        with open(POLICY, "w") as f:
            json.dump(p, f)
        sh("systemctl restart agentd.service", check=True)
        time.sleep(3)
        backend_fails_once(7713)
        aid, _ = wait_pending(t0, BACKEND, 60)
        time.sleep(35)
        late = ctl(f"approve {aid} {BACKEND}")
        audit = [a.get("kind") for a in audit_since(0) if a.get("approval_id") == aid]
    finally:
        with open(POLICY, "w") as f:
            f.write(original)
        sh("systemctl restart agentd.service")
    rs = reports_since(t0)
    ok = (bool(aid) and late.get("code") in ("not_found", "expired") and "approval_expired" in audit
          and not helper_calls(rs))
    return ok, f"approval {aid}; approve after 35 s {late.get('code')}; audit {audit}; helper calls {helper_calls(rs)}"


def a4_recheck(t0):
    """Granted after the backend came back by other means: the fresh check stops the restart."""
    backend_fails_once(7714)
    aid, _ = wait_pending(t0, BACKEND, 60)
    sh(f"systemctl start {BACKEND}")  # someone else fixed it
    time.sleep(2)
    granted = ctl(f"approve {aid} {BACKEND}")
    rs = wait_reports(t0, lambda rs: any(r.get("outcome") == "approved_action" for r in rs), 60)
    done = [r for r in rs if r.get("outcome") == "approved_action"]
    acts = (done[0].get("recovery") or {}).get("actions", []) if done else []
    code = acts[0].get("code") if acts else None
    ok = granted.get("code") == "granted" and code == "condition_cleared" and not helper_calls(rs)
    return ok, f"granted {granted.get('code')}; executed: {code} ({acts[0].get('detail') if acts else ''})"


# ---- T06: the model on demand ------------------------------------------------------------

def inject(event: dict) -> None:
    with open(FIFO, "w") as f:
        f.write(json.dumps(event) + "\n")


def app_degraded() -> dict:
    return {"type": "app_degraded", "source": "health_monitor", "severity": "warning", "resource_id": WORKER,
            "data": {"symptom": "health probe failed 3 of the last 10 checks"}}


def agentd_trace(since: str, kinds: tuple) -> list[dict]:
    out = []
    for line in sh(f"journalctl -u agentd --no-pager -o cat --since '{since}'").splitlines():
        if line.startswith("{"):
            try:
                r = json.loads(line)
            except ValueError:
                continue
            if r.get("kind") in kinds:
                out.append(r)
    return out


def t1_model_on_demand(t0):
    """A rule-incomplete event: the model is started (admission ok), used, then stopped when idle."""
    since = time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(t0))
    write_unit(HOG, "demo-hog cpu 2")
    write_unit(WORKER, "demo-worker idle")
    sh(f"systemctl daemon-reload; systemctl start {HOG} {WORKER}")
    time.sleep(3)
    inject(app_degraded())
    rs = wait_reports(t0, lambda rs: len(rs) >= 1, 120)
    model = (rs[0].get("model") or {}) if rs else {}
    up = prop(LLM, "ActiveState")
    time.sleep(70)  # keep-alive 60 s
    down = prop(LLM, "ActiveState")
    unloads = [r.get("why") for r in agentd_trace(since, ("model_unloaded",))]
    h = (rs[0].get("hypotheses") or [{}])[0] if rs else {}
    ok = model.get("action") == "started" and up == "active" and down == "inactive" and "idle" in unloads
    return ok, (f"model {model.get('action')} in {model.get('ms')} ms (MemAvailable {model.get('mem_available_mib')}); "
                f"source {rs[0].get('diagnosis_source') if rs else None}, culprit {h.get('culprit')}; "
                f"recovery {(rs[0].get('recovery') or {}).get('status') if rs else None}; "
                f"llm after task {up}, after 70 s {down}; unloads {unloads}")


def t2_memory_pressure_unloads(t0):
    """The model is warm; a memory_pressure event stops it before anything else."""
    write_unit(HOG, "demo-hog cpu 2")
    write_unit(WORKER, "demo-worker idle")
    sh(f"systemctl daemon-reload; systemctl start {HOG} {WORKER}")
    time.sleep(3)
    inject(app_degraded())
    wait_reports(t0, lambda rs: len(rs) >= 1, 120)
    warm = prop(LLM, "ActiveState")
    inject({"type": "memory_pressure", "source": "external_monitor", "severity": "warning", "resource_id": "system",
            "data": {}})
    rs = wait_reports(t0, lambda rs: len(rs) >= 2, 60)
    mp = [r for r in rs if r.get("event_type") == "memory_pressure"]
    model = (mp[0].get("model") or {}) if mp else {}
    ok = warm == "active" and model.get("action") == "unloaded_for_memory_pressure" and prop(LLM, "ActiveState") == "inactive"
    return ok, f"warm {warm}; memory_pressure model {model}; llm now {prop(LLM, 'ActiveState')}"


def t3_admission_denied(t0):
    """Too little memory for the model: it is not started, the rule answers."""
    write_unit(HOG, "demo-hog mem 1700", memory_max="1900M")
    write_unit(WORKER, "demo-worker idle")
    sh(f"systemctl daemon-reload; systemctl start {HOG} {WORKER}")
    time.sleep(8)
    avail = sh("grep MemAvailable /proc/meminfo").split()[1]
    inject(app_degraded())
    rs = wait_reports(t0, lambda rs: len(rs) >= 1, 60)
    r = rs[0] if rs else {}
    model = r.get("model") or {}
    h = (r.get("hypotheses") or [{}])[0]
    ok = (model.get("action") == "admission_denied" and r.get("fallback_reason") == "model_unavailable"
          and prop(LLM, "ActiveState") == "inactive")
    return ok, (f"MemAvailable {avail} kB; model {model.get('action')}: {model.get('detail')}; "
                f"fallback {r.get('fallback_reason')}; rule culprit {h.get('culprit')}")


def t4_model_crash(t0):
    """The model server dies between tasks: the next task notices, cleans up and starts it again."""
    write_unit(HOG, "demo-hog cpu 2")
    write_unit(WORKER, "demo-worker idle")
    sh(f"systemctl daemon-reload; systemctl start {HOG} {WORKER}")
    time.sleep(3)
    inject(app_degraded())
    wait_reports(t0, lambda rs: len(rs) >= 1, 120)
    sh(f"systemctl kill -s KILL {LLM}")
    time.sleep(2)
    crashed = prop(LLM, "ActiveState")
    inject(app_degraded())
    rs = wait_reports(t0, lambda rs: len(rs) >= 2, 120)
    second = (rs[1].get("model") or {}) if len(rs) >= 2 else {}
    ok = crashed != "active" and second.get("action") == "started" and prop(LLM, "ActiveState") == "active"
    return ok, f"after kill {crashed}; second task model {second.get('action')} in {second.get('ms')} ms"


SCENARIOS = {"S1": s1_crash_once, "S2": s2_crash_loop, "S3": s3_cpu_once, "S4": s4_memory_once,
             "S5": s5_dependency_once, "S6": s6_dependency_cascade,
             "A1": a1_deny, "A2": a2_refusals, "A3": a3_expiry, "A4": a4_recheck,
             "T1": t1_model_on_demand, "T2": t2_memory_pressure_unloads, "T3": t3_admission_denied,
             "T4": t4_model_crash}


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
        sh(f"systemctl stop {LLM}")
        for u in (WORKER, BACKEND, HOG):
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
