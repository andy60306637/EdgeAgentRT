#!/usr/bin/env python3
"""T04/T09 on the device: agentd as a systemd service (deploy/systemd/agentd.service).

Phases (run as root on the Jetson, agentd.service installed, rule-only):
  start        start the unit; READY accepted (Type=notify), watchdog interval, user;
               no notification from any child in the journal
  idle         --idle-s seconds: cgroup CPU (CPUUsageNSec, includes the service monitor's
               systemctl children), agentd's own CPU and RSS, cgroup memory
  f03          real crashes of edgeagent-demo-worker.service (Restart=no), detected by the
               service monitor itself: crash -> event -> report latency, diagnosis
  crashloop    the same unit with Restart=on-failure crashing repeatedly: restarted events
  watchdog     SIGSTOP the whole agentd: systemd's WatchdogSec must kill and restart it
  crash        SIGSEGV: Restart=on-failure brings it back
  stop         systemctl stop: clean exit and duration

  python3 t09_agentd_service_on_device.py --demo-worker /root/e2/demo-worker --out OUT
"""

from __future__ import annotations

import argparse
import glob
import json
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import e2_p0_eval as e2  # noqa: E402

UNIT = "agentd.service"
DEMO = "edgeagent-demo-worker.service"
REPORTS = "/var/lib/edgeagent"
CLK_TCK = os.sysconf("SC_CLK_TCK")


def sh(cmd: list[str], timeout: float = 60) -> str:
    return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout).stdout


def props(unit: str, *names: str) -> dict:
    out = sh(["systemctl", "show", unit, "--no-pager"] + [x for n in names for x in ("-p", n)])
    return dict(line.split("=", 1) for line in out.splitlines() if "=" in line)


def main_pid() -> int:
    return int(props(UNIT, "MainPID").get("MainPID", "0") or 0)


def journal(since_cursor: str | None = None) -> tuple[list[str], str]:
    cmd = ["journalctl", "-u", UNIT, "--no-pager", "-o", "cat", "--show-cursor"]
    if since_cursor:
        cmd += ["--after-cursor", since_cursor]
    else:
        cmd += ["-b"]
    lines = sh(cmd).splitlines()
    cursor = since_cursor or ""
    if lines and lines[-1].startswith("-- cursor: "):
        cursor = lines.pop()[len("-- cursor: "):]
    return lines, cursor


def trace_records(lines: list[str]) -> list[dict]:
    out = []
    for line in lines:
        if line.startswith("{"):
            try:
                out.append(json.loads(line))
            except json.JSONDecodeError:
                pass
    return out


def proc_ticks(pid: int) -> int:
    with open(f"/proc/{pid}/stat") as f:
        fields = f.read().rsplit(")", 1)[1].split()
    return int(fields[11]) + int(fields[12])


def proc_rss_kib(pid: int) -> int:
    with open(f"/proc/{pid}/status") as f:
        for line in f:
            if line.startswith("VmRSS:"):
                return int(line.split()[1])
    return -1


def wait_active(timeout: float) -> bool:
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if props(UNIT, "ActiveState").get("ActiveState") == "active":
            return True
        time.sleep(0.1)
    return False


def phase_start(a) -> dict:
    sh(["systemctl", "stop", UNIT])
    sh(["systemctl", "reset-failed", UNIT])
    t0 = time.monotonic()
    rc = subprocess.run(["systemctl", "start", UNIT], timeout=60).returncode
    start_ms = int((time.monotonic() - t0) * 1000)
    time.sleep(8)  # several service polls
    lines, _ = journal()
    p = props(UNIT, "ActiveState", "SubState", "Type", "WatchdogUSec", "User", "StatusText", "NRestarts", "MainPID")
    return {"systemctl_start_rc": rc, "systemctl_start_ms": start_ms, "props": p,
            "child_notifications": [x for x in lines if "reception only permitted for main PID" in x],
            "agentd_started": [r for r in trace_records(lines) if r.get("kind") == "agentd_started"][-1:]}


def phase_idle(a) -> dict:
    pid = main_pid()
    c0 = int(props(UNIT, "CPUUsageNSec").get("CPUUsageNSec", "0") or 0)
    p0 = proc_ticks(pid)
    t0 = time.monotonic()
    time.sleep(a.idle_s)
    el = time.monotonic() - t0
    c1 = int(props(UNIT, "CPUUsageNSec").get("CPUUsageNSec", "0") or 0)
    p1 = proc_ticks(pid)
    mem = props(UNIT, "MemoryCurrent").get("MemoryCurrent")
    lines, _ = journal()
    health = [r for r in trace_records(lines) if r.get("kind") == "health"]
    last = health[-1] if health else {}
    return {"elapsed_s": round(el, 1),
            "cgroup_cpu_pct_single_core": round(100.0 * (c1 - c0) / 1e9 / el, 3),
            "agentd_cpu_pct_single_core": round(100.0 * (p1 - p0) / CLK_TCK / el, 3),
            "agentd_rss_kib": proc_rss_kib(pid), "cgroup_memory_current": mem,
            "health_status": last.get("status"), "watchdog": last.get("watchdog"),
            "service_poll_errors": last.get("service_poll_errors"), "tasks_run": last.get("tasks_run")}


def new_reports(before: set[str]) -> list[str]:
    return sorted(set(glob.glob(os.path.join(REPORTS, "task-*.json"))) - before,
                  key=lambda p: int(p.rsplit("-", 1)[1].split(".")[0]))


def phase_f03(a) -> dict:
    rows = []
    for rep in range(1, a.reps + 1):
        e2.stop_unit(DEMO)
        time.sleep(3)
        before = set(glob.glob(os.path.join(REPORTS, "task-*.json")))
        _, cursor = journal()
        t_fault = time.monotonic()
        truth = e2.setup({"fault": "F03", "demo": ["crash", "3", "1"]}, DEMO, a.demo_worker, "900M")
        report = None
        end = time.monotonic() + 30
        while time.monotonic() < end and report is None:
            for path in new_reports(before):
                with open(path, encoding="utf-8") as f:
                    r = json.load(f)
                if r.get("event_type") == "service_failed" and r.get("resource_id") == DEMO:
                    report = r
                    break
            time.sleep(0.2)
        t_report = time.monotonic()
        lines, _ = journal(cursor)
        started = [x for x in trace_records(lines) if x.get("kind") == "task_started"]
        ev = started[0]["event"] if started else {}
        row = {"rep": rep, "truth": truth}
        if report:
            ok, why = e2.score("F03", report, truth)
            row.update({"ok": ok, "why": why, "source": ev.get("source"), "trigger": (ev.get("data") or {}).get("trigger"),
                        "detect_ms": int(ev.get("monotonic_ms", 0) - t_fault * 1000) if ev else None,
                        "report_ms": int((t_report - t_fault) * 1000), "outcome": report.get("outcome"),
                        "cause": report["hypotheses"][0]["cause"]})
        else:
            row.update({"ok": False, "why": "no report within 30 s"})
        print("f03", row.get("ok"), row.get("detect_ms"), row.get("report_ms"), str(row.get("cause"))[:100], flush=True)
        rows.append(row)
    e2.stop_unit(DEMO)
    return {"rows": rows}


def phase_crashloop(a) -> dict:
    e2.stop_unit(DEMO)
    time.sleep(3)
    _, cursor = journal()
    sh(["systemd-run", f"--unit={DEMO}", "-p", "Restart=on-failure", "-p", "RestartSec=2", "-p", "MemoryMax=900M",
        a.demo_worker, "crash", "3", "1"])
    time.sleep(a.crashloop_s)
    restarts = int(props(DEMO, "NRestarts").get("NRestarts", "0") or 0)
    e2.stop_unit(DEMO)
    time.sleep(3)
    lines, _ = journal(cursor)
    recs = trace_records(lines)
    evs = [r["event"] for r in recs if r.get("kind") == "task_started"]
    return {"window_s": a.crashloop_s, "unit_nrestarts": restarts,
            "events": [(e.get("data") or {}).get("trigger") for e in evs if e.get("resource_id") == DEMO],
            "tasks": sum(1 for r in recs if r.get("kind") == "task_finished")}


def phase_watchdog(a) -> dict:
    pid = main_pid()
    n0 = int(props(UNIT, "NRestarts").get("NRestarts", "0") or 0)
    _, cursor = journal()
    t0 = time.monotonic()
    os.kill(pid, 19)  # SIGSTOP: every thread frozen, no WATCHDOG=1
    new_pid, t_new = 0, None
    end = time.monotonic() + 90
    while time.monotonic() < end:
        p = props(UNIT, "MainPID", "ActiveState", "NRestarts")
        mp = int(p.get("MainPID", "0") or 0)
        if mp and mp != pid and p.get("ActiveState") == "active":
            new_pid, t_new = mp, time.monotonic()
            break
        time.sleep(0.25)
    lines, _ = journal(cursor)
    return {"stopped_pid": pid, "new_pid": new_pid,
            "stop_to_active_again_s": round(t_new - t0, 1) if t_new else None,
            "nrestarts_delta": int(props(UNIT, "NRestarts").get("NRestarts", "0") or 0) - n0,
            "journal": [x for x in lines if not x.startswith("{")][:12]}


def phase_crash(a) -> dict:
    pid = main_pid()
    n0 = int(props(UNIT, "NRestarts").get("NRestarts", "0") or 0)
    t0 = time.monotonic()
    os.kill(pid, 11)  # SIGSEGV
    time.sleep(1)
    ok = wait_active(30)
    return {"crashed_pid": pid, "active_again": ok, "new_pid": main_pid(),
            "crash_to_active_s": round(time.monotonic() - t0, 1),
            "nrestarts_delta": int(props(UNIT, "NRestarts").get("NRestarts", "0") or 0) - n0}


def phase_stop(a) -> dict:
    _, cursor = journal()
    t0 = time.monotonic()
    rc = subprocess.run(["systemctl", "stop", UNIT], timeout=60).returncode
    ms = int((time.monotonic() - t0) * 1000)
    lines, _ = journal(cursor)
    recs = trace_records(lines)
    stopping = next((r for r in recs if r.get("kind") == "agentd_stopping"), {})
    p = props(UNIT, "ActiveState", "Result", "ExecMainStatus")
    return {"rc": rc, "systemctl_stop_ms": ms, "shutdown_ms": stopping.get("shutdown_ms"),
            "reason": stopping.get("reason"), "props": p}


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--demo-worker", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--idle-s", type=int, default=300)
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--crashloop-s", type=int, default=20)
    ap.add_argument("--phases", default="start,idle,f03,crashloop,watchdog,crash,stop")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    phases = {"start": phase_start, "idle": phase_idle, "f03": phase_f03, "crashloop": phase_crashloop,
              "watchdog": phase_watchdog, "crash": phase_crash, "stop": phase_stop}
    summary = {}
    for name in a.phases.split(","):
        print(f"=== T09 {name} start", flush=True)
        summary[name] = phases[name](a)
        with open(os.path.join(a.out, "summary.json"), "w", encoding="utf-8") as f:
            json.dump(summary, f, indent=1)
        print(f"=== T09 {name} done: {json.dumps(summary[name])[:300]}", flush=True)
    with open(os.path.join(a.out, "journal.txt"), "w", encoding="utf-8") as f:
        f.write("\n".join(journal()[0]))
    print("=== T09 ALL DONE", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
