#!/usr/bin/env python3
"""M2-3 integration checks of `agentd --daemon` (thread-per-module runtime).

  daemon_check.py AGENTD storm         event storm through the FIFO into a small queue
  daemon_check.py AGENTD shutdown      SIGTERM while a task waits on a hung worker
  daemon_check.py AGENTD cpu_monitor   the CPU monitor detects real load and runs a task
  daemon_check.py AGENTD fifo_safety   a non-FIFO or shared path is refused
  daemon_check.py AGENTD idle          no events: health records only, clean stop
  daemon_check.py AGENTD service       service monitor: failed_at_start, entered_failed, restarted (fake systemctl)
  daemon_check.py AGENTD watchdog      sd_notify: READY=1, periodic WATCHDOG=1, STOPPING=1 (fake NOTIFY_SOCKET)
  daemon_check.py AGENTD watchdog_stall  a monitor stuck in open() stops the watchdog; it resumes after

Each scenario prints what failed and exits non-zero on any failure.
"""

from __future__ import annotations

import json
import os
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

PY = sys.executable
MOCK = f"{PY} -m ai_worker serve --fd 3 --mock --mock-behavior"
errors: list[str] = []


def expect(cond: bool, what: str) -> None:
    if not cond:
        errors.append(what)


def read_trace(path: str) -> list[dict]:
    if not os.path.exists(path):
        return []
    out = []
    with open(path, encoding="utf-8") as f:
        for line in f:
            if line.strip():
                out.append(json.loads(line))
    return out


def wait_for(pred, timeout: float, step: float = 0.05) -> bool:
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if pred():
            return True
        time.sleep(step)
    return False


def start(agentd: str, tmp: str, extra: list[str], env: dict | None = None) -> tuple[subprocess.Popen, str, str]:
    trace = os.path.join(tmp, "trace.jsonl")
    fifo = os.path.join(tmp, "events.fifo")
    cmd = [agentd, "--daemon", "--trace", trace, "--event-fifo", fifo, "--health-interval-s", "1"] + extra
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                            env={**os.environ, **(env or {})})
    if not wait_for(lambda: os.path.exists(fifo), 5):
        proc.kill()
        raise SystemExit("agentd did not create the FIFO")
    return proc, trace, fifo


def stop(proc: subprocess.Popen, limit_s: float) -> tuple[int, str, str, float]:
    t0 = time.monotonic()
    proc.send_signal(signal.SIGTERM)
    try:
        out, err = proc.communicate(timeout=limit_s + 10)
    except subprocess.TimeoutExpired:
        proc.kill()
        out, err = proc.communicate()
        errors.append("agentd did not exit after SIGTERM")
    elapsed = time.monotonic() - t0
    expect(elapsed < limit_s, f"stop took {elapsed:.2f} s (limit {limit_s} s)")
    return proc.returncode, out, err, elapsed


def common_checks(records: list[dict], out: str, rc: int, allow_degraded: bool = False) -> dict:
    expect(rc == 0, f"exit code {rc}")
    kinds = [r["kind"] for r in records]
    expect(kinds[:1] == ["agentd_started"], "trace starts with agentd_started")
    stopped = [r for r in records if r["kind"] == "agentd_stopped"]
    expect(len(stopped) == 1, "exactly one agentd_stopped record")
    if not stopped:
        return {}
    st = stopped[0]
    q = st["queue"]
    stopping = next((r for r in records if r["kind"] == "agentd_stopping"), {})
    discarded = stopping.get("discarded_on_stop", 0)
    # Every push is accounted for exactly once, and every queued event too.
    expect(q["pushed"] == q["queued"] + q["coalesced"] + q["dropped_new"] + (q["dropped_closed"] - discarded),
           f"push accounting {q}")
    expect(q["queued"] == q["popped"] + q["evicted"] + discarded, f"queue accounting {q} discarded={discarded}")
    expect(q["high_water"] <= q["capacity"], f"high water {q['high_water']} > capacity {q['capacity']}")
    expect(q["depth"] == 0, "queue drained on stop")
    for name, t in st["threads"].items():
        expect(t["state"] == "finished", f"thread {name} not finished: {t['state']}")
    for r in records:
        if r["kind"] == "health" and not allow_degraded:
            expect(r["status"] == "ok", f"health degraded: {r['threads']}")
    reports = [json.loads(line) for line in out.splitlines() if line.strip()]
    expect(len(reports) == st["tasks_run"], f"{len(reports)} reports for {st['tasks_run']} tasks")
    for rep in reports:
        expect(rep.get("type") == "task_report" and rep.get("outcome"), "every report is a complete task_report")
    st["_reports"] = reports
    st["_discarded"] = discarded
    return st


def storm(agentd: str) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        proc, trace, fifo = start(agentd, tmp, ["--monitors", "none", "--queue-capacity", "8"])
        lines = [json.dumps({"type": "cpu_runaway", "source": "test", "severity": "warning", "resource_id": "first"})]
        lines += [json.dumps({"type": f"storm_{i}", "source": "test", "severity": "info"}) for i in range(400)]
        lines += [json.dumps({"type": "hot", "source": "test", "severity": "warning"}) for _ in range(100)]
        lines += ["not json", "[1,2]", "x" * 70000]
        lines += [json.dumps({"type": f"urgent_{i}", "source": "test", "severity": "critical"}) for i in range(3)]
        with open(fifo, "w", encoding="utf-8") as f:
            f.write("\n".join(lines) + "\n")
        # Wait until the first task and the three critical ones have run.
        wait_for(lambda: sum(r["kind"] == "task_finished" for r in read_trace(trace)) >= 4, 30)
        rc, out, _, _ = stop(proc, 3.0)
        records = read_trace(trace)
        st = common_checks(records, out, rc)
        if not st:
            return
        q = st["queue"]
        expect(q["capacity"] == 8, "capacity 8")
        expect(q["high_water"] == 8, f"storm filled the queue (high water {q['high_water']})")
        expect(q["coalesced"] >= 90, f"repeats coalesced ({q['coalesced']})")
        expect(q["evicted"] >= 3, f"critical events evicted lower ones ({q['evicted']})")
        expect(q["dropped_new"] > 300, f"overflow dropped new low events ({q['dropped_new']})")
        expect(st["intake_rejected"] == 3, f"3 malformed lines rejected ({st['intake_rejected']})")
        expect(st["intake_accepted"] == 504, f"504 events accepted ({st['intake_accepted']})")
        deq = [r for r in records if r["kind"] == "event_dequeued"]
        # The first event was taken at once; the next three must be the critical ones.
        prios = [r["priority"] for r in deq[1:4]]
        expect(prios == ["critical"] * 3, f"critical events served first after the storm: {prios}")
        overflow = [r for r in records if r["kind"] == "queue_overflow"]
        expect(len(overflow) == q["dropped_new"] + q["evicted"], "every overflow is traced")


def shutdown(agentd: str) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        proc, trace, fifo = start(agentd, tmp, ["--monitors", "none", "--no-rule-authoritative",
                                                 "--worker", f"{MOCK} sleep"])
        with open(fifo, "w", encoding="utf-8") as f:
            f.write(json.dumps({"type": "cpu_runaway", "source": "test", "severity": "warning"}) + "\n")
        # The worker is spawned after the rule evidence (~1 s) and then hangs for an hour.
        ok = wait_for(lambda: any(r["kind"] == "request" for r in read_trace(trace)), 15)
        expect(ok, "task reached the model exchange")
        time.sleep(0.3)
        rc, out, _, elapsed = stop(proc, 3.0)
        records = read_trace(trace)
        st = common_checks(records, out, rc)
        if not st:
            return
        reps = st["_reports"]
        expect(len(reps) == 1 and reps[0]["outcome"] == "cancelled", f"in-flight task cancelled: {[r['outcome'] for r in reps]}")
        if reps:
            expect(reps[0].get("diagnosis_source") == "rule", "cancelled report has a rule diagnosis")
            expect(len(reps[0].get("observations", [])) >= 1, "cancelled report keeps its evidence")
        stopped = [r for r in records if r["kind"] == "worker_stopped"]
        expect(len(stopped) == 1, "worker stopped and traced")
        stopping = next((r for r in records if r["kind"] == "agentd_stopping"), {})
        expect(stopping.get("shutdown_ms", 99999) < 2500, f"shutdown_ms {stopping.get('shutdown_ms')}")
        print(f"shutdown: SIGTERM to exit {elapsed:.2f} s, agentd shutdown_ms={stopping.get('shutdown_ms')}")


def cpu_monitor(agentd: str) -> None:
    ncpu = os.cpu_count() or 1
    burners = [subprocess.Popen(["yes"], stdout=subprocess.DEVNULL) for _ in range(ncpu)]
    try:
        with tempfile.TemporaryDirectory() as tmp:
            trace = os.path.join(tmp, "trace.jsonl")
            cmd = [agentd, "--daemon", "--trace", trace, "--monitors", "cpu", "--cpu-threshold", "50",
                   "--cpu-samples", "2", "--sample-interval-ms", "500", "--max-tasks", "1"]
            try:
                proc = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
            except subprocess.TimeoutExpired:
                errors.append("agentd did not stop by itself after --max-tasks 1")
                return
            records = read_trace(trace)
            st = common_checks(records, proc.stdout, proc.returncode)
            if not st:
                return
            stopping = next((r for r in records if r["kind"] == "agentd_stopping"), {})
            expect(stopping.get("reason") == "max_tasks", f"stopped by max_tasks ({stopping.get('reason')})")
            reps = st["_reports"]
            expect(len(reps) == 1, "one task")
            if reps:
                r = reps[0]
                expect(r.get("event_type") == "cpu_runaway", f"monitor raised cpu_runaway ({r.get('event_type')})")
                cause = (r.get("hypotheses") or [{}])[0].get("cause", "")
                expect("'yes'" in cause, f"rule diagnosis names the burner: {cause}")
            expect(st["monitor_events"] >= 1, "monitor_events counted")
    finally:
        for b in burners:
            b.kill()
            b.wait()


def fifo_safety(agentd: str) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        regular = os.path.join(tmp, "regular")
        open(regular, "w").close()
        p = subprocess.run([agentd, "--daemon", "--monitors", "none", "--event-fifo", regular],
                           capture_output=True, text=True, timeout=10)
        expect(p.returncode == 2, f"regular file refused (rc {p.returncode})")
        shared = os.path.join(tmp, "shared.fifo")
        os.mkfifo(shared, 0o666)
        os.chmod(shared, 0o666)
        p = subprocess.run([agentd, "--daemon", "--monitors", "none", "--event-fifo", shared],
                           capture_output=True, text=True, timeout=10)
        expect(p.returncode == 2, f"world-writable FIFO refused (rc {p.returncode})")
        link = os.path.join(tmp, "link.fifo")
        target = os.path.join(tmp, "target.fifo")
        os.mkfifo(target, 0o600)
        os.symlink(target, link)
        p = subprocess.run([agentd, "--daemon", "--monitors", "none", "--event-fifo", link],
                           capture_output=True, text=True, timeout=10)
        expect(p.returncode == 2, f"symlink refused (rc {p.returncode})")


def idle(agentd: str) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        proc, trace, _ = start(agentd, tmp, ["--monitors", "cpu,memory", "--cpu-threshold", "100",
                                             "--mem-available-pct", "1", "--sample-interval-ms", "200"])
        wait_for(lambda: sum(r["kind"] == "health" for r in read_trace(trace)) >= 2, 10)
        rc, out, _, _ = stop(proc, 2.0)
        records = read_trace(trace)
        st = common_checks(records, out, rc)
        if st:
            expect(st["tasks_run"] == 0, "no tasks without events")
            health = [r for r in records if r["kind"] == "health"]
            expect(len(health) >= 2, "periodic health records")
            if health:
                expect(set(health[-1]["threads"]) == {"monitor", "intake", "scheduler"}, "all threads report health")


def history(agentd: str) -> None:
    """T08: reports go to --report-dir and the history; a repeated event's report shows the earlier
    one; old report files are removed at start (size cap)."""
    import sqlite3
    with tempfile.TemporaryDirectory() as tmp:
        reports = os.path.join(tmp, "reports")
        os.mkdir(reports)
        for i in range(3):  # 3 x 600 KiB of old reports, over a 1 MiB cap
            with open(os.path.join(reports, f"task-old-{i}.json"), "w") as f:
                f.write("x" * 600 * 1024)
            t = time.time() - 3600 + i  # recent: removed for size, not for age
            os.utime(os.path.join(reports, f"task-old-{i}.json"), (t, t))
        db = os.path.join(tmp, "history.db")
        proc, trace, fifo = start(agentd, tmp, ["--monitors", "none", "--report-dir", reports, "--history-db", db,
                                                "--reports-max-mib", "1"])
        ev = json.dumps({"type": "cpu_runaway", "source": "test", "severity": "warning", "resource_id": "box"})
        for _ in range(2):
            with open(fifo, "w", encoding="utf-8") as f:
                f.write(ev + "\n")
            n = sum(r["kind"] == "task_finished" for r in read_trace(trace))
            wait_for(lambda: sum(r["kind"] == "task_finished" for r in read_trace(trace)) > n, 30)
        rc, out, _, _ = stop(proc, 3.0)
        records = read_trace(trace)
        common_checks(records, out, rc)
        reps = [json.loads(line) for line in out.splitlines() if line.strip()]
        expect(len(reps) == 2, f"two reports ({len(reps)})")
        if len(reps) == 2:
            expect(reps[0].get("history", {}).get("count") == 0, f"first: no history ({reps[0].get('history')})")
            expect(reps[1].get("history", {}).get("count") == 1, f"second: the first in its history ({reps[1].get('history')})")
        ret = [r for r in records if r["kind"] == "retention"]
        expect(bool(ret) and ret[0].get("reports_removed") == 2, f"old reports removed at start ({ret[:1]})")
        rows = sqlite3.connect(db).execute("SELECT event_type, resource_id FROM tasks").fetchall()
        expect(rows == [("cpu_runaway", "box")] * 2, f"history rows {rows}")
        left = sorted(os.listdir(reports))
        expect("task-old-2.json" in left and "task-old-0.json" not in left and len(left) == 3,
               f"the newest old report kept, the two oldest removed {left}")


HERE = os.path.dirname(os.path.abspath(__file__))
DEMO = "edgeagent-demo-worker.service"
FAN = "nvfancontrol.service"


def write_unit(state_dir: str, unit: str, active: str, restarts: int = 0) -> None:
    body = (f"Id={unit}\nLoadState=loaded\nActiveState={active}\nSubState={active}\n"
            f"Result={'exit-code' if active == 'failed' else 'success'}\nExecMainStatus={3 if active == 'failed' else 0}\n"
            f"ExecMainCode=1\nNRestarts={restarts}\n")
    tmp = os.path.join(state_dir, unit + ".tmp")
    with open(tmp, "w", encoding="ascii") as f:
        f.write(body)
    os.replace(tmp, os.path.join(state_dir, unit))  # atomic: a poll never sees half a file


def service(agentd: str) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        state = os.path.join(tmp, "units")
        os.mkdir(state)
        write_unit(state, DEMO, "active")
        write_unit(state, FAN, "failed")  # already failed when agentd starts
        proc, trace, _ = start(agentd, tmp, ["--monitors", "service", "--service-interval-ms", "300",
                                             "--systemctl", os.path.join(HERE, "fake_systemctl.sh"),
                                             "--watch-units", f"{DEMO},{FAN}"],
                               env={"FAKE_SYSTEMCTL_STATE": state})
        done = lambda n: lambda: sum(r["kind"] == "task_finished" for r in read_trace(trace)) >= n  # noqa: E731
        expect(wait_for(done(1), 15), "failed_at_start raised a task")
        write_unit(state, DEMO, "failed")
        expect(wait_for(done(2), 15), "entered_failed raised a task")
        time.sleep(1.5)  # ~5 polls of a unit that stays failed: no new event
        expect(sum(r["kind"] == "task_finished" for r in read_trace(trace)) == 2, "a unit that stays failed is silent")
        write_unit(state, DEMO, "active", restarts=1)  # Restart=on-failure brought it back
        expect(wait_for(done(3), 15), "restarted raised a task")
        rc, out, _, _ = stop(proc, 3.0)
        records = read_trace(trace)
        st = common_checks(records, out, rc)
        if not st:
            return
        started = [r["event"] for r in records if r["kind"] == "task_started"]
        got = [(e["resource_id"], e["data"]["trigger"], e["source"]) for e in started]
        expect(got == [(FAN, "failed_at_start", "service_monitor"), (DEMO, "entered_failed", "service_monitor"),
                       (DEMO, "restarted", "service_monitor")], f"service events: {got}")
        reps = st["_reports"]
        if len(reps) >= 2:
            cause = reps[1]["hypotheses"][0]["cause"]
            expect(cause.startswith(f"service {DEMO} is failed/failed"), f"rule diagnosis of the failed unit: {cause}")
        expect(st["service_events"] == 3, f"service_events {st['service_events']}")
        expect(st["service_poll_errors"] == 0, "no poll errors")


class NotifyListener:
    """A datagram socket standing in for systemd's NOTIFY_SOCKET."""

    def __init__(self, path: str) -> None:
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.sock.bind(path)
        self.sock.settimeout(0.1)
        self.messages: list[tuple[float, str]] = []
        self.running = True
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def _run(self) -> None:
        while self.running:
            try:
                data = self.sock.recv(4096)
            except socket.timeout:
                continue
            except OSError:
                return
            for line in data.decode().split("\n"):
                self.messages.append((time.monotonic(), line))

    def close(self) -> None:
        self.running = False
        self.thread.join()
        self.sock.close()

    def count(self, msg: str, since: float = 0.0) -> int:
        return sum(1 for t, m in self.messages if m == msg and t >= since)


def watchdog(agentd: str) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        sock = os.path.join(tmp, "notify")
        lis = NotifyListener(sock)
        state = os.path.join(tmp, "units")
        os.mkdir(state)
        envlog = os.path.join(tmp, "child-env.log")
        proc, trace, _ = start(agentd, tmp, ["--monitors", "cpu,memory,service", "--sample-interval-ms", "200",
                                             "--cpu-threshold", "100", "--mem-available-pct", "1",
                                             "--service-interval-ms", "300",
                                             "--systemctl", os.path.join(HERE, "fake_systemctl.sh")],
                               env={"NOTIFY_SOCKET": sock, "WATCHDOG_USEC": "800000",
                                    "FAKE_SYSTEMCTL_STATE": state, "FAKE_SYSTEMCTL_ENVLOG": envlog})
        time.sleep(2.0)
        rc, out, _, _ = stop(proc, 2.0)
        time.sleep(0.2)
        lis.close()
        msgs = [m for _, m in lis.messages]
        expect(msgs[:1] == ["READY=1"], f"READY=1 first: {msgs[:3]}")
        expect(lis.count("WATCHDOG=1") >= 6, f"fed every 200 ms ({lis.count('WATCHDOG=1')} in ~2 s)")
        expect("STOPPING=1" in msgs, "STOPPING=1 on stop")
        expect(not any(m.startswith("STATUS=degraded") for m in msgs), "never degraded")
        # Children (here the service monitor's systemctl) must not inherit NOTIFY_SOCKET/WATCHDOG_*:
        # on the device, inherited sockets let systemctl children send notifications as agentd.
        lines = open(envlog, encoding="ascii").read().split() if os.path.exists(envlog) else []
        expect("ran" in lines, "the service monitor ran its systemctl")
        expect(all(x == "ran" for x in lines), f"child inherited the notify environment: {set(lines) - {'ran'}}")
        st = common_checks(read_trace(trace), out, rc)
        if st:
            expect(st["watchdog"]["interval_ms"] == 800 and st["watchdog"]["withheld"] == 0,
                   f"watchdog accounting {st['watchdog']}")


PROC_STAT = "cpu  100 0 100 1000 0 0 0 0 0 0\ncpu0 100 0 100 1000 0 0 0 0 0 0\n"


def watchdog_stall(agentd: str) -> None:
    with tempfile.TemporaryDirectory() as tmp:
        proc_root = os.path.join(tmp, "proc")
        os.mkdir(proc_root)
        stat_fifo = os.path.join(proc_root, "stat")
        os.mkfifo(stat_fifo)  # open(O_RDONLY) blocks until a writer appears: a real stuck syscall
        sock = os.path.join(tmp, "notify")
        lis = NotifyListener(sock)
        proc, trace, _ = start(agentd, tmp, ["--monitors", "cpu", "--sample-interval-ms", "200",
                                             "--proc-root", proc_root],
                               env={"NOTIFY_SOCKET": sock, "WATCHDOG_USEC": "1000000"})
        # Monitor budget is 3 x 200 ms + 2 s = 2.6 s: fed until then, withheld after.
        degraded = wait_for(lambda: any(m.startswith("STATUS=degraded") for _, m in lis.messages), 8)
        expect(degraded, "watchdog withheld for the stuck monitor")
        t_deg = next((t for t, m in lis.messages if m.startswith("STATUS=degraded")), time.monotonic())
        status = next((m for _, m in lis.messages if m.startswith("STATUS=degraded")), "")
        expect("monitor" in status, f"stalled thread named: {status}")
        expect(lis.count("WATCHDOG=1") >= 2, "fed before the stall budget ran out")
        time.sleep(1.5)
        expect(lis.count("WATCHDOG=1", since=t_deg + 0.05) == 0, "no WATCHDOG=1 while stalled")
        # Unstick: become the writer (unblocks the open), swap in a regular file for later reads.
        fd = os.open(stat_fifo, os.O_WRONLY)
        regular = os.path.join(proc_root, "stat.new")
        with open(regular, "w", encoding="ascii") as f:
            f.write(PROC_STAT)
        os.replace(regular, stat_fifo)
        os.write(fd, PROC_STAT.encode())
        os.close(fd)
        t_fix = time.monotonic()
        resumed = wait_for(lambda: lis.count("WATCHDOG=1", since=t_fix) >= 2, 5)
        expect(resumed, "watchdog resumed once the monitor progressed")
        rc, out, _, _ = stop(proc, 3.0)
        time.sleep(0.2)
        lis.close()
        records = read_trace(trace)
        st = common_checks(records, out, rc, allow_degraded=True)
        withheld = [r for r in records if r["kind"] == "watchdog_withheld"]
        expect(len(withheld) == 1 and withheld[0]["stalled"] == ["monitor"], f"watchdog_withheld: {withheld}")
        expect(any(r["kind"] == "watchdog_resumed" for r in records), "watchdog_resumed traced")
        degraded_health = [r for r in records if r["kind"] == "health" and r["status"] == "degraded"]
        expect(len(degraded_health) >= 1, "a health record showed the degraded state")
        if st:
            expect(st["watchdog"]["withheld"] >= 4, f"withheld checks counted ({st['watchdog']})")
        print(f"watchdog_stall: degraded after {t_deg - lis.messages[0][0]:.2f} s from READY; resumed")


def main() -> int:
    if len(sys.argv) != 3:
        print(__doc__, file=sys.stderr)
        return 2
    agentd, scenario = sys.argv[1], sys.argv[2]
    {"storm": storm, "shutdown": shutdown, "cpu_monitor": cpu_monitor, "fifo_safety": fifo_safety,
     "idle": idle, "service": service, "watchdog": watchdog, "watchdog_stall": watchdog_stall,
     "history": history}[scenario](agentd)
    for e in errors:
        print("FAIL:", e, file=sys.stderr)
    return 1 if errors else 0


if __name__ == "__main__":
    raise SystemExit(main())
