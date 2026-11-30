#!/usr/bin/env python3
"""M2-4: agentd --daemon on the device (Jetson), three phases.

  idle            daemon with CPU+memory monitors and no events for --idle-s seconds:
                  agentd CPU (single-core equivalent), RSS/HWM, thread count
                  (plan §8.3 KPIs: idle CPU <= 3 %, RSS <= 64 MiB)
  faults          daemon with the real ai-worker (llama-server must be running).
                  F01 and F02 are detected by agentd's own monitor. F03 is sent through
                  the FIFO, standing in for the service monitor until T04. Measures
                  fault -> event and fault -> report latency and records the diagnosis.
                  These are known cases, not a held-out accuracy run (that is E2).
  storm_shutdown  during a model exchange: 1000 FIFO events, then SIGTERM. Checks queue
                  accounting, shutdown_ms and the cancelled report.

Run on the device from /root/e2, which also holds e2_p0_eval.py and demo-worker:
  python3 benchmarks/runner/m2_daemon_on_device.py --agentd ./agentd --demo-worker ./demo-worker \
      --worker "python3 -m ai_worker serve --fd 3 --llm-url http://127.0.0.1:8080" --out OUT
"""

from __future__ import annotations

import argparse
import json
import os
import signal
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import e2_p0_eval as e2  # noqa: E402  (shared fault helpers and ground-truth scoring)

UNIT = "edgeagent-demo-worker.service"
CLK_TCK = os.sysconf("SC_CLK_TCK")


def now_ms() -> int:
    return int(time.monotonic() * 1000)  # CLOCK_MONOTONIC, the same base as agentd's mono_ms


def proc_cpu_ticks(pid: int) -> int:
    with open(f"/proc/{pid}/stat") as f:
        fields = f.read().rsplit(")", 1)[1].split()
    return int(fields[11]) + int(fields[12])  # utime + stime (fields 14, 15)


def proc_status(pid: int) -> dict:
    out = {}
    with open(f"/proc/{pid}/status") as f:
        for line in f:
            k, _, v = line.partition(":")
            if k in ("VmRSS", "VmHWM", "Threads"):
                out[k] = int(v.split()[0])
    return out


def read_jsonl(path: str) -> list[dict]:
    if not os.path.exists(path):
        return []
    out = []
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if line:
                try:
                    out.append(json.loads(line))
                except json.JSONDecodeError:
                    pass  # a line being written
    return out


class Daemon:
    def __init__(self, agentd: str, out: str, name: str, extra: list[str]) -> None:
        self.dir = os.path.join(out, name)
        os.makedirs(os.path.join(self.dir, "reports"), exist_ok=True)
        self.trace = os.path.join(self.dir, "trace.jsonl")
        self.fifo = os.path.join(self.dir, "events.fifo")
        self.reports = os.path.join(self.dir, "reports")
        cmd = [agentd, "--daemon", "--trace", self.trace, "--event-fifo", self.fifo,
               "--report-dir", self.reports, "--health-interval-s", "10"] + extra
        self.stdout = open(os.path.join(self.dir, "stdout.jsonl"), "w")
        self.proc = subprocess.Popen(cmd, stdout=self.stdout, stderr=subprocess.DEVNULL)
        for _ in range(100):
            if os.path.exists(self.fifo):
                break
            time.sleep(0.05)

    def send(self, events: list[dict]) -> None:
        with open(self.fifo, "w", encoding="utf-8") as f:
            f.write("".join(json.dumps(e) + "\n" for e in events))

    def records(self, kind: str | None = None) -> list[dict]:
        r = read_jsonl(self.trace)
        return [x for x in r if kind is None or x.get("kind") == kind]

    def stop(self) -> dict:
        t0 = time.monotonic()
        self.proc.send_signal(signal.SIGTERM)
        try:
            self.proc.wait(timeout=30)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
        self.stdout.close()
        stopping = (self.records("agentd_stopping") or [{}])[-1]
        stopped = (self.records("agentd_stopped") or [{}])[-1]
        return {"exit_code": self.proc.returncode, "sigterm_to_exit_ms": int((time.monotonic() - t0) * 1000),
                "shutdown_ms": stopping.get("shutdown_ms"), "reason": stopping.get("reason"),
                "discarded_on_stop": stopping.get("discarded_on_stop"), "queue": stopped.get("queue"),
                "threads": {k: v.get("state") for k, v in (stopped.get("threads") or {}).items()},
                "tasks_run": stopped.get("tasks_run"), "intake_accepted": stopped.get("intake_accepted")}


def idle_phase(a: argparse.Namespace) -> dict:
    d = Daemon(a.agentd, a.out, "idle", ["--monitors", "cpu,memory"])
    time.sleep(2)
    pid = d.proc.pid
    t0, c0 = time.monotonic(), proc_cpu_ticks(pid)
    samples = []
    end = t0 + a.idle_s
    while time.monotonic() < end:
        time.sleep(10)
        st = proc_status(pid)
        samples.append({"t_s": round(time.monotonic() - t0, 1), "cpu_ticks": proc_cpu_ticks(pid) - c0, **st})
    elapsed = time.monotonic() - t0
    ticks = proc_cpu_ticks(pid) - c0
    final = proc_status(pid)
    health = d.records("health")
    result = {"elapsed_s": round(elapsed, 1), "cpu_pct_single_core": round(100.0 * ticks / CLK_TCK / elapsed, 3),
              "cpu_ticks": ticks, "rss_kib": final.get("VmRSS"), "hwm_kib": final.get("VmHWM"),
              "threads": final.get("Threads"), "health_records": len(health),
              "health_all_ok": all(h.get("status") == "ok" for h in health),
              "tasks": len(d.records("task_finished")), "samples": samples}
    result["stop"] = d.stop()
    return result


def wait_report(d: Daemon, after_ms: int, event_type: str, timeout_s: float) -> tuple[dict | None, dict | None]:
    end = time.monotonic() + timeout_s
    while time.monotonic() < end:
        for fin in d.records("task_finished"):
            if fin.get("mono_ms", 0) < after_ms:
                continue
            started = next((s for s in d.records("task_started") if s.get("task_id") == fin["task_id"]), None)
            ev = (started or {}).get("event") or {}
            if ev.get("type") == event_type and ev.get("monotonic_ms", 0) >= after_ms:
                path = os.path.join(d.reports, fin["task_id"] + ".json")
                for _ in range(40):
                    if os.path.exists(path):
                        break
                    time.sleep(0.05)
                with open(path, encoding="utf-8") as f:
                    return json.load(f), {"event": ev, "finished_ms": fin["mono_ms"]}
        time.sleep(0.25)
    return None, None


def wait_quiet(max_s: float = 30) -> None:
    """Let the fault's effects clear (CPU back down, memory returned) before the next case."""
    time.sleep(3)
    end = time.monotonic() + max_s
    while time.monotonic() < end and e2.mem_available_mib() < 1200:
        time.sleep(1)


CASES = [
    ("F01", ["cpu", "4"], "cpu_runaway"),
    ("F02", ["mem", "800"], "memory_pressure"),
    ("F03", ["crash", "3", "1"], "service_failed"),
]


def faults_phase(a: argparse.Namespace) -> dict:
    d = Daemon(a.agentd, a.out, "faults",
               ["--monitors", "cpu,memory", "--cpu-threshold", "50", "--cpu-samples", "3",
                "--mem-available-pct", "30", "--mem-samples", "3", "--cooldown-s", "600",
                "--worker", a.worker])
    rows = []
    time.sleep(3)
    for rep in range(1, a.reps + 1):
        for fault, demo, etype in CASES:
            e2.stop_unit(UNIT)
            wait_quiet()
            t_fault = now_ms()
            truth = e2.setup({"fault": fault, "demo": demo}, UNIT, a.demo_worker, "900M")
            if fault == "F03":
                # Stand-in for the service monitor (T04): report the failed unit through the intake.
                d.send([e2.build_event({"fault": fault}, truth, "")])
            report, meta = wait_report(d, t_fault, etype, 120)
            row = {"fault": fault, "rep": rep, "demo": demo, "truth_pid": truth.get("pid")}
            if report is None:
                row.update({"ok": False, "why": "no report within 120 s"})
            else:
                ok, why = e2.score(fault, report, truth)
                ev = meta["event"]
                row.update({
                    "ok": ok, "why": why,
                    "detect_ms": ev.get("monotonic_ms", 0) - t_fault,
                    "report_ms": meta["finished_ms"] - t_fault,
                    "task_ms": report.get("duration_ms"),
                    "event_severity": ev.get("severity"), "event_data": ev.get("data"),
                    "outcome": report.get("outcome"), "diagnosis_source": report.get("diagnosis_source"),
                    "fallback_reason": report.get("fallback_reason"),
                    "cause": ((report.get("hypotheses") or [{}])[0]).get("cause"),
                })
            print(f"{fault} rep{rep} {'OK ' if row['ok'] else 'BAD'} detect={row.get('detect_ms')} ms "
                  f"report={row.get('report_ms')} ms src={row.get('diagnosis_source')} | {str(row.get('cause'))[:90]}",
                  flush=True)
            rows.append(row)
            e2.stop_unit(UNIT)
    st = proc_status(d.proc.pid)
    result = {"rows": rows, "agentd_rss_kib": st.get("VmRSS"), "agentd_hwm_kib": st.get("VmHWM"),
              "agentd_threads": st.get("Threads"),
              "health_all_ok": all(h.get("status") == "ok" for h in d.records("health")),
              "monitor_events": [{"type": (s.get("event") or {}).get("type"),
                                  "source": (s.get("event") or {}).get("source")}
                                 for s in d.records("task_started")]}
    result["stop"] = d.stop()
    return result


def storm_shutdown_phase(a: argparse.Namespace) -> dict:
    d = Daemon(a.agentd, a.out, "storm_shutdown", ["--monitors", "none", "--queue-capacity", "32",
                                                     "--worker", a.worker])
    time.sleep(1)
    d.send([{"type": "cpu_runaway", "source": "test", "severity": "warning"}])
    # Wait for the model exchange of that task, then storm and stop while it is in flight.
    end = time.monotonic() + 30
    while time.monotonic() < end and not d.records("request"):
        time.sleep(0.05)
    in_flight = bool(d.records("request"))
    storm = [{"type": f"storm_{i}", "source": "test", "severity": "info"} for i in range(1000)]
    storm += [{"type": f"urgent_{i}", "source": "test", "severity": "critical"} for i in range(3)]
    t0 = time.monotonic()
    d.send(storm)
    write_ms = int((time.monotonic() - t0) * 1000)
    time.sleep(0.5)
    result = {"exchange_in_flight_at_stop": in_flight and not d.records("task_finished"), "storm_write_ms": write_ms}
    result["stop"] = d.stop()
    reports = read_jsonl(os.path.join(d.dir, "stdout.jsonl"))
    result["reports"] = [{"event_type": r.get("event_type"), "outcome": r.get("outcome"),
                          "fallback_reason": r.get("fallback_reason"),
                          "observations": len(r.get("observations") or [])} for r in reports]
    result["worker_stopped"] = [w.get("how") for w in d.records("worker_stopped")]
    return result


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--agentd", required=True)
    ap.add_argument("--demo-worker", required=True)
    ap.add_argument("--worker", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--idle-s", type=int, default=300)
    ap.add_argument("--reps", type=int, default=3)
    ap.add_argument("--phases", default="idle,faults,storm_shutdown")
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    summary = {}
    for phase in a.phases.split(","):
        print(f"=== M2 {phase} start", flush=True)
        summary[phase] = {"idle": idle_phase, "faults": faults_phase, "storm_shutdown": storm_shutdown_phase}[phase](a)
        with open(os.path.join(a.out, "summary.json"), "w", encoding="utf-8") as f:
            json.dump(summary, f, indent=1)
        print(f"=== M2 {phase} done", flush=True)
    e2.stop_unit(UNIT)
    print("=== M2 ALL DONE", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
