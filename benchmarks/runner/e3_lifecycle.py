#!/usr/bin/env python3
"""E3 (H3) on the board: the model server resident vs on demand, replaying frozen event traces.
Pre-registrations: docs/experiments/2026-12-01-e3-lifecycle-baselines.md (fixed keep-alive baselines) and
docs/experiments/2026-12-02-e3b-adaptive-lifecycle.md (T07: arms A and Q0, and event_dequeued in the trace).

Runs on the board as root (stdlib only). For each (trace, arm):
  1. clean state: agentd, helper and the model server stopped; helper history cleared; page cache dropped;
     demo worker and backend running idle (the events' resources);
  2. agentd started with the arm's flags through a runtime drop-in (monitors and recovery off: only the
     replayed events, and nothing restarted, so every arm sees the same work);
     arm R starts edgeagent-llm itself before t0 and runs agentd unmanaged;
  3. events from benchmarks/scenarios/e3_traces.json are written to the FIFO at their offsets, while a
     1 Hz sampler records the model unit's cgroup memory, MemAvailable, VDD_IN power and the unit state;
  4. after the trace (plus a drain), reports, samples and agentd's model trace are saved.

  e3_lifecycle.py --traces e3_traces.json --out DIR [--only low:D60,high:R] [--arms R,D0,D60,D300]
"""

from __future__ import annotations

import argparse
import glob
import json
import os
import subprocess
import threading
import time

FIFO = "/run/edgeagent/events.fifo"
DROPIN_DIR = "/run/systemd/system/agentd.service.d"
DROPIN = DROPIN_DIR + "/e3.conf"
HELPER_STATE = "/var/lib/edgeagent-helper/state.json"
LLM = "edgeagent-llm.service"
LLM_CG = "/sys/fs/cgroup/system.slice/edgeagent-llm.service/memory.current"
WORKER = "edgeagent-demo-worker.service"
BACKEND = "edgeagent-demo-backend.service"
REPORT_ROOT = "/var/lib/edgeagent/e3"
BIN = "/root/m3"
WORKER_CMD = "python3 -m ai_worker serve --fd 3 --llm-url http://127.0.0.1:8080"

ARMS = {
    "R": [],  # resident: started by the harness, agentd does not manage it
    "D0": ["--model-managed", "--model-keepalive-s", "0"],
    "D60": ["--model-managed", "--model-keepalive-s", "60"],
    "D300": ["--model-managed", "--model-keepalive-s", "300"],
    # E3b (T07). Q0 has D0's flags; the name marks the T07 build, which never unloads while an
    # event is queued. A is the adaptive keep-alive (agentd's default during E3b).
    "Q0": ["--model-managed", "--model-keepalive-s", "0"],
    # E3b ran A as the default (no flag). The default is fixed 60 s since E3b, so the flag
    # keeps this arm what it was.
    "A": ["--model-managed", "--model-keepalive-adaptive"],
}


def sh(cmd: str, check: bool = False) -> str:
    p = subprocess.run(cmd, shell=True, capture_output=True, text=True)
    if check and p.returncode != 0:
        raise RuntimeError(f"{cmd}: {p.stderr}")
    return p.stdout


def read_int(path: str) -> int | None:
    try:
        with open(path) as f:
            return int(f.read().split()[0])
    except (OSError, ValueError, IndexError):
        return None


def mem_available_kb() -> int:
    with open("/proc/meminfo") as f:
        for line in f:
            if line.startswith("MemAvailable:"):
                return int(line.split()[1])
    return -1


def hwmon_dir() -> str | None:
    d = sorted(glob.glob("/sys/bus/i2c/drivers/ina3221/*/hwmon/hwmon*"))
    return d[0] if d else None


class Sampler(threading.Thread):
    """1 Hz: t, llm cgroup memory (MiB, 0 when the unit is not running), MemAvailable (MiB), VDD_IN (mW)."""

    def __init__(self, t0: float):
        super().__init__(daemon=True)
        self.t0 = t0
        self.rows: list[tuple] = []
        self.stop = threading.Event()
        self.hw = hwmon_dir()

    def run(self) -> None:
        nxt = time.time()
        while not self.stop.is_set():
            cg = read_int(LLM_CG)
            power = None
            if self.hw:
                v, c = read_int(self.hw + "/in1_input"), read_int(self.hw + "/curr1_input")
                power = v * c // 1000 if v is not None and c is not None else None
            self.rows.append((round(time.time() - self.t0, 2), round((cg or 0) / 1048576, 1),
                              mem_available_kb() // 1024, power))
            nxt += 1.0
            time.sleep(max(0.0, nxt - time.time()))


def write_unit(unit: str, args: str) -> None:
    with open(f"/run/systemd/system/{unit}", "w") as f:
        f.write(f"[Unit]\nDescription=EdgeAgentRT E3 ({unit})\n[Service]\nExecStart={BIN}/{args}\nRestart=no\n")


def clean(report_dir: str) -> None:
    sh("systemctl stop agentd.service")
    sh(f"systemctl stop {LLM}; systemctl reset-failed {LLM}")
    sh("systemctl stop edgeagent-helper.service")
    if os.path.exists(HELPER_STATE):
        os.remove(HELPER_STATE)
    sh("systemctl reset-failed agentd.service edgeagent-helper.service")
    write_unit(WORKER, "demo-worker idle")
    write_unit(BACKEND, "demo-backend serve 7901 0 0")
    sh(f"systemctl daemon-reload; systemctl restart {WORKER} {BACKEND}")
    os.makedirs(report_dir, exist_ok=True)
    sh(f"chown edgeagent:edgeagent {REPORT_ROOT} {report_dir}")
    sh("sync; echo 3 > /proc/sys/vm/drop_caches")
    time.sleep(5)


def start_agentd(arm: str, report_dir: str) -> None:
    flags = ["--daemon", "--monitors", "none", "--report-dir", report_dir, "--event-fifo", FIFO,
             "--helper-socket", "/run/edgeagent-helper/helper.sock", "--worker", f'"{WORKER_CMD}"'] + ARMS[arm]
    os.makedirs(DROPIN_DIR, exist_ok=True)
    with open(DROPIN, "w") as f:
        f.write("[Service]\nExecStart=\nExecStart=/usr/bin/agentd " + " ".join(flags) + "\n")
    sh("systemctl daemon-reload")
    sh("systemctl start edgeagent-helper.service", check=True)
    if arm == "R":
        sh(f"systemctl start {LLM}", check=True)
        for _ in range(120):
            if "200" in sh("python3 -c \"import urllib.request as u;print(u.urlopen('http://127.0.0.1:8080/health',"
                           "timeout=2).status)\" 2>/dev/null"):
                break
            time.sleep(1)
    sh("systemctl start agentd.service", check=True)
    time.sleep(3)


def remove_dropin() -> None:
    if os.path.exists(DROPIN):
        os.remove(DROPIN)
    sh("systemctl daemon-reload")


def agentd_trace(since: str) -> list[dict]:
    out = []
    for line in sh(f"journalctl -u agentd --no-pager -o cat --since '{since}'").splitlines():
        if line.startswith("{"):
            try:
                r = json.loads(line)
            except ValueError:
                continue
            if r.get("kind") in ("model_acquire", "model_unloaded", "model_start_failed", "worker_started",
                                 "agentd_started", "agentd_stopping", "queue_overflow", "event_dequeued"):
                out.append(r)
    return out


def run_one(trace_name: str, trace: dict, arm: str, out_dir: str) -> dict:
    run_id = f"{trace_name}-{arm}"
    report_dir = f"{REPORT_ROOT}/{run_id}-{int(time.time())}"
    clean(report_dir)
    since = time.strftime("%Y-%m-%d %H:%M:%S")
    start_agentd(arm, report_dir)
    t0 = time.time()
    sampler = Sampler(t0)
    sampler.start()
    injected = []
    for i, ev in enumerate(trace["events"]):
        while time.time() - t0 < ev["at_s"]:
            time.sleep(0.05)
        e = {"type": "app_degraded", "source": "e3_trace", "severity": "warning", "resource_id": ev["resource"],
             "event_id": f"e3-{run_id}-{i}", "data": {"symptom": ev["symptom"]}}
        with open(FIFO, "w") as f:
            f.write(json.dumps(e) + "\n")
        injected.append({"event_id": e["event_id"], "t": round(time.time() - t0, 2), "resource": ev["resource"]})
    while time.time() - t0 < trace["duration_s"]:
        time.sleep(0.5)
    # Drain: let the last task finish (no new events), then stop sampling.
    end = time.time() + 120
    while time.time() < end and len(glob.glob(report_dir + "/task-*.json")) < len(injected):
        time.sleep(1)
    sampler.stop.set()
    sampler.join()
    reports = []
    for path in glob.glob(report_dir + "/task-*.json"):
        with open(path) as f:
            r = json.load(f)
        r["_written_s"] = round(os.path.getmtime(path) - t0, 2)
        r.pop("observations", None)
        reports.append(r)
    model_trace = agentd_trace(since)
    sh("systemctl stop agentd.service")
    sh(f"systemctl stop {LLM}")
    remove_dropin()
    row = {"run": run_id, "trace": trace_name, "arm": arm, "t0_epoch": t0, "injected": injected,
           "reports": reports, "model_trace": model_trace, "samples": sampler.rows}
    with open(os.path.join(out_dir, f"{run_id}.json"), "w") as f:
        json.dump(row, f)
    print(json.dumps({"run": run_id, "events": len(injected), "reports": len(reports),
                      "starts": sum(1 for m in model_trace if m.get("kind") == "model_acquire"
                                    and (m.get("action") == "started" or m.get("record", {}).get("action") == "started")),
                      "samples": len(sampler.rows)}), flush=True)
    return row


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--traces", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--arms", default="R,D0,D60,D300", help="the order for the first trace; it rotates per trace")
    ap.add_argument("--only", default="", help="trace:arm pairs, comma separated")
    a = ap.parse_args()
    with open(a.traces) as f:
        spec = json.load(f)
    os.makedirs(a.out, exist_ok=True)
    arms = a.arms.split(",")
    only = set(a.only.split(",")) if a.only else None
    try:
        for k, (name, trace) in enumerate(spec["traces"].items()):
            # Rotate the arm order per trace, so no arm always runs first (or last) after a reboot-free hour.
            order = arms[k % len(arms):] + arms[:k % len(arms)]
            for arm in order:
                if only and f"{name}:{arm}" not in only:
                    continue
                run_one(name, trace, arm, a.out)
    finally:
        remove_dropin()
        sh(f"systemctl stop {WORKER} {BACKEND}")
        for u in (WORKER, BACKEND):
            if os.path.exists(f"/run/systemd/system/{u}"):
                os.remove(f"/run/systemd/system/{u}")
        sh("systemctl daemon-reload; systemctl reset-failed")
        sh("systemctl start edgeagent-helper.service agentd.service")
    print("=== E3 DONE", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
