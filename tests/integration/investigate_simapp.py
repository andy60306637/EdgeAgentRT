#!/usr/bin/env python3
"""C1 investigation end to end on the host, with real edgeagent-simapp runs (CTest: investigate.simapp).

The app's output becomes a journal (JSON lines with CLOCK_MONOTONIC timestamps, and systemd's
lines about each run's start and end), read through a fake journalctl. Then:

  1. edgeagent-ctl baseline learn: refuses a crashed run, learns from normal runs;
  2. agentd --event (one-shot) for each fault: the rule assessment names the expected category and
     side, and the mock model's assessment passes grounding;
  3. a mock model that cites evidence that does not exist is rejected twice -> rule fallback;
  4. agentd --daemon with the apps monitor raises app_anomaly for a crash on its own.

This is development evidence (dev set), not the pre-registered evaluation.

  investigate_simapp.py SIMAPP AGENTD CTL PEER_SIM FAKE_SYSTEMCTL FAKE_JOURNALCTL SOURCE_DIR
"""

import json
import os
import shutil
import signal
import subprocess
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from logbase_simapp import Lab  # noqa: E402

UNIT = "edgeagent-simapp.service"
FAILS = []


def check(cond, what):
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        FAILS.append(what)


class Journal:
    def __init__(self, path):
        self.path, self.n = path, 0
        open(path, "w").close()

    def add(self, pid, mono_s, msg):
        self.n += 1
        line = {"__CURSOR": f"c{self.n}", "__MONOTONIC_TIMESTAMP": str(int(mono_s * 1e6)), "_PID": str(pid),
                "MESSAGE": msg}
        with open(self.path, "a") as f:
            f.write(json.dumps(line) + "\n")


def run_app(lab, journal, state, seconds, scenario=None, watchdog_after=None, **over):
    """Runs simapp like systemd would and journals it. Returns (pid, returncode)."""
    sc = f"{lab.d}/run/scenario.conf"
    if os.path.exists(sc):
        os.remove(sc)
    if scenario:
        with open(sc, "w") as f:
            f.write(scenario + "\n")
        os.chmod(sc, 0o600)
    journal.add(1, time.monotonic(), f"Starting {UNIT} - EdgeAgentRT simulated product...")
    p = subprocess.Popen([lab.simapp, "--config", lab.conf(**over), "--trust-own-scenario"],
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    state(active=True, pid=p.pid)

    def pump():
        for line in p.stdout:
            journal.add(p.pid, time.monotonic(), line.rstrip("\n"))
    t = threading.Thread(target=pump)
    t.start()
    watchdog = False
    try:
        p.wait(timeout=seconds)
    except subprocess.TimeoutExpired:
        if watchdog_after is not None:
            journal.add(1, time.monotonic(), f"{UNIT}: Watchdog timeout (limit 30s)!")
            journal.add(1, time.monotonic(), f"{UNIT}: Killing process {p.pid} (edgeagent-simap) with signal SIGABRT.")
            p.send_signal(signal.SIGABRT)
            watchdog = True
        else:
            journal.add(1, time.monotonic(), f"Stopping {UNIT} - EdgeAgentRT simulated product...")
            p.send_signal(signal.SIGTERM)
        p.wait(timeout=15)
    t.join()
    rc = p.returncode
    now = time.monotonic()
    if rc < 0:
        sig = signal.Signals(-rc).name.replace("SIG", "")
        journal.add(1, now, f"{UNIT}: Main process exited, code=killed, status={-rc}/{sig}")
        journal.add(1, now, f"{UNIT}: Failed with result '{'watchdog' if watchdog else 'signal'}'.")
        state(active=False, result="watchdog" if watchdog else "signal", status=-rc)
    elif rc > 0:
        journal.add(1, now, f"{UNIT}: Main process exited, code=exited, status={rc}/FAILURE")
        journal.add(1, now, f"{UNIT}: Failed with result 'exit-code'.")
        state(active=False, result="exit-code", status=rc)
    else:
        journal.add(1, now, f"{UNIT}: Deactivated successfully.")
        journal.add(1, now, f"Stopped {UNIT} - EdgeAgentRT simulated product.")
        state(active=False, result="success", status=0)
    return p.pid, rc


def main():
    simapp, agentd, ctl, peer_sim, fake_systemctl, fake_journalctl, src = sys.argv[1:8]
    if not shutil.which("openssl"):
        print("SKIP: no openssl CLI")
        return 0
    lab = Lab(simapp, peer_sim)
    d = lab.d
    os.makedirs(f"{d}/systemctl", exist_ok=True)
    os.makedirs(f"{d}/apps.d", exist_ok=True)
    os.makedirs(f"{d}/noproc", exist_ok=True)
    journal = Journal(f"{d}/journal.json")

    def state(active, pid=0, result="success", status=0):
        with open(f"{d}/systemctl/{UNIT}", "w") as f:
            f.write(f"Id={UNIT}\nLoadState=loaded\nActiveState={'active' if active else 'failed' if result != 'success' else 'inactive'}\n"
                    f"SubState={'running' if active else 'dead'}\nResult={result}\nExecMainStatus={status}\nNRestarts=0\n"
                    f"ExecStart={{ path={simapp} ; argv[]={simapp} --config x ; ignore_errors=no }}\n"
                    f"ActiveEnterTimestampMonotonic={int(time.monotonic() * 1e6)}\n")

    env = dict(os.environ, FAKE_SYSTEMCTL_STATE=f"{d}/systemctl", FAKE_JOURNAL_JSON=journal.path,
               EDGEAGENT_SCHEMA_DIR=f"{src}/schemas", PYTHONPATH=src)
    with open(f"{d}/apps.d/simapp.conf", "w") as f:
        f.write(f"unit = {UNIT}\nbaseline = {d}/baseline.json\ninterface = lo\nports = {lab.port}\nstorage = {d}/state\npoll_s = 1\n")

    # 1. the baseline
    first_pid, _ = run_app(lab, journal, state, 6, seed="1")
    shutil.copy(journal.path, f"{d}/prev-boot.json")  # the seed-1 run, reused as an earlier boot below
    run_app(lab, journal, state, 6, "crash stage=tls signal=abrt")
    after_crash = len(open(journal.path).read().splitlines())
    learn = [ctl, "baseline", "learn", "--unit", UNIT, "--apps-dir", f"{d}/apps.d", "--journalctl", fake_journalctl,
             "--systemctl", fake_systemctl, "--proc-root", f"{d}/noproc"]
    r = subprocess.run(learn, env=env, capture_output=True, text=True)
    check(r.returncode == 1 and "did not end cleanly" in r.stderr, "baseline learn refuses a crashed run")
    r = subprocess.run(learn + ["--skip-unclean", "--out", f"{d}/skip.json"], env=env, capture_output=True, text=True)
    check(r.returncode == 1 and "(skipped)" in r.stderr and "need at least 3 runs" in r.stderr,
          "baseline learn --skip-unclean leaves the crashed run out (then too few runs)")
    for i in range(4):
        run_app(lab, journal, state, 6, seed=str(i + 2))
    r = subprocess.run(learn + ["--runs", "4"], env=env, capture_output=True, text=True)
    print(r.stdout.strip() or r.stderr.strip())
    check(r.returncode == 0 and os.path.exists(f"{d}/baseline.json"), "baseline learned from the 4 newest normal runs")
    r = subprocess.run([ctl, "baseline", "show", "--unit", UNIT, "--apps-dir", f"{d}/apps.d"], env=env, capture_output=True, text=True)
    check(r.returncode == 0 and simapp in r.stdout, "baseline show names the binary")
    # --since: an earlier boot (the seed-1 run) and this boot (the 4 normal runs after the crash),
    # told apart by _BOOT_ID.
    def tagged(lines, boot):
        out = []
        for l in lines:
            j = json.loads(l)
            j["_BOOT_ID"] = boot
            out.append(json.dumps(j))
        return out
    prev = tagged(open(f"{d}/prev-boot.json").read().splitlines(), "b" * 32)
    cur = tagged(open(journal.path).read().splitlines()[after_crash:], "c" * 32)
    with open(f"{d}/boots.jsonl", "w") as f:
        f.write("".join(l + "\n" for l in prev + cur))
    r = subprocess.run(learn + ["--since", "2026-12-03 14:00", "--out", f"{d}/boots.json"],
                       env=dict(env, FAKE_JOURNAL_JSON=f"{d}/boots.jsonl"), capture_output=True, text=True)
    print(r.stdout.strip() or r.stderr.strip())
    b = json.load(open(f"{d}/boots.json")) if r.returncode == 0 else {}
    check(r.returncode == 0 and b.get("learned_boots") == 2 and len(b.get("learned_pids", [])) == 5
          and b["learned_pids"][0] == first_pid and b.get("learned_since") == "2026-12-03 14:00",
          "baseline learn --since joins runs of two boots, split by _BOOT_ID")
    # the window opened while the seed-1 run was going: the window has only its last lines, the
    # whole boot (read by its ID) has all of it; it began before the window and is left out
    with open(f"{d}/window.jsonl", "w") as f:
        f.write("".join(l + "\n" for l in prev[-4:] + cur))
    r = subprocess.run(learn + ["--since", "2026-12-03 14:00", "--out", f"{d}/window.json"],
                       env=dict(env, FAKE_JOURNAL_JSON=f"{d}/boots.jsonl", FAKE_JOURNAL_SINCE_JSON=f"{d}/window.jsonl"),
                       capture_output=True, text=True)
    b = json.load(open(f"{d}/window.json")) if r.returncode == 0 else {}
    check(r.returncode == 0 and "began before" in r.stderr and len(b.get("learned_pids", [])) == 4
          and first_pid not in b.get("learned_pids", []),
          "baseline learn --since leaves out a run that began before the window")
    # --until: the window ends before this boot's last run (the window view has its first 2 runs)
    cur_runs_lines = cur
    with open(f"{d}/window2.jsonl", "w") as f:
        f.write("".join(l + "\n" for l in prev + cur_runs_lines[: len(cur_runs_lines) // 2]))
    r = subprocess.run(learn + ["--since", "2026-12-03 14:00", "--until", "2026-12-03 15:00", "--out", f"{d}/until.json"],
                       env=dict(env, FAKE_JOURNAL_JSON=f"{d}/boots.jsonl", FAKE_JOURNAL_SINCE_JSON=f"{d}/window2.jsonl"),
                       capture_output=True, text=True)
    b = json.load(open(f"{d}/until.json")) if r.returncode == 0 else {}
    check(r.returncode == 0 and 3 <= len(b.get("learned_pids", [])) < 5 and b.get("learned_until") == "2026-12-03 15:00",
          f"baseline learn --until leaves out runs that began after the window ({len(b.get('learned_pids', []))} runs)")

    base = [agentd, "--apps-dir", f"{d}/apps.d", "--systemctl", fake_systemctl, "--journalctl", fake_journalctl]
    worker = f"{sys.executable} -m ai_worker serve --fd 3 --mock"

    def investigate(pid, extra, mock="normal"):
        ev = {"type": "app_anomaly", "source": "test", "severity": "warning", "resource_id": UNIT,
              "data": {"run_pid": pid}}
        with open(f"{d}/ev.json", "w") as f:
            json.dump(ev, f)
        cmd = base + ["--event", f"{d}/ev.json", "--trace", f"{d}/trace.jsonl"] + extra
        if mock:
            cmd += ["--worker", worker + f" --mock-behavior {mock}"]
        r = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=120)
        try:
            return json.loads(r.stdout.strip().splitlines()[-1])
        except (IndexError, json.JSONDecodeError):
            print(r.stderr[-2000:])
            return {}

    # 2. faults, one run each
    faults = [
        ("crash at tls", dict(seconds=6, scenario="crash stage=tls signal=abrt"), "app_crash", "local_app"),
        ("hung video thread", dict(seconds=9, scenario="hang thread=video after_s=2", watchdog_after=True), "app_hang", "local_app"),
        ("memory leak", dict(seconds=9, scenario="leak after_s=2 rate_mib_s=20 max_mib=150"), "resource_pressure", "local_app"),
        ("misleading network line", dict(seconds=6, scenario="mislead after_s=2 area=network"), "misleading_log", "local_app"),
        ("slow network stage", dict(seconds=8, scenario="slow stage=network delay_ms=3000"), "app_degraded", "local_app"),
        ("missing interface", dict(seconds=8, interface="simapp-none0"), "network_environment", "local_system"),
    ]
    for name, kw, cat, side in faults:
        iface = kw.get("interface")
        if iface:
            with open(f"{d}/apps.d/simapp.conf", "a") as f:
                f.write(f"interface = {iface}\n")
        pid, rc = run_app(lab, journal, state, **kw)
        rep = investigate(pid, ["--assessment", "rule"], mock=None)
        a = (rep.get("rd_report") or {}).get("assessment") or {}
        got = f"{a.get('category')}/{a.get('side')}"
        check(got == f"{cat}/{side}", f"{name}: rule assessment {got} (expected {cat}/{side}); "
              f"summary: {(rep.get('rd_report') or {}).get('summary', '')[:150]}")
        if got != f"{cat}/{side}":
            for dv in (rep.get("rd_report") or {}).get("deviations", []):
                print("     deviation:", json.dumps(dv)[:300])
        rep = investigate(pid, [])
        a = (rep.get("rd_report") or {}).get("assessment") or {}
        check(rep.get("diagnosis_source") == "model" and (a.get("grounding") or {}).get("status") == "accepted",
              f"{name}: mock model assessment accepted by grounding ({rep.get('diagnosis_source')}, "
              f"{rep.get('fallback_reason', '')})")
        if iface:
            with open(f"{d}/apps.d/simapp.conf") as f:
                text = f.read().replace(f"interface = {iface}\n", "")
            with open(f"{d}/apps.d/simapp.conf", "w") as f:
                f.write(text)

    # 3. a model that cites evidence that does not exist
    rep = investigate(pid, [], mock="unknown_evidence")
    check(rep.get("diagnosis_source") == "rule" and rep.get("fallback_reason") == "rejected"
          and rep.get("counters", {}).get("worker_exchanges") == 2,
          f"made-up evidence ids: rejected twice, rule fallback ({rep.get('fallback_reason')})")
    rep = investigate(pid, [], mock="contradict")
    check(rep.get("diagnosis_source") == "rule", "a category that was not offered: rule fallback")

    # 4. the daemon notices a crash by itself (runs that ended before it started are not reported)
    time.sleep(6)
    daemon = subprocess.Popen(base + ["--daemon", "--monitors", "apps", "--max-tasks", "1", "--assessment", "rule",
                                      "--report-dir", f"{d}/reports", "--trace", f"{d}/daemon.jsonl"],
                              env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    time.sleep(1.5)
    # (abrt: under ASan a SEGV is caught and becomes exit 1)
    pid, _ = run_app(lab, journal, state, 6, "crash stage=network signal=abrt")
    try:
        out, err = daemon.communicate(timeout=60)
    except subprocess.TimeoutExpired:
        daemon.kill()
        out, err = daemon.communicate()
    reports = [json.loads(l) for l in out.splitlines() if l.startswith("{")]
    got = [(r.get("event_type"), ((r.get("rd_report") or {}).get("assessment") or {}).get("category")) for r in reports]
    check(any(t == "app_anomaly" for t, _ in got) and any(c == "app_crash" for _, c in got),
          f"daemon: app_anomaly raised for a crash and assessed app_crash ({got}; {err[-300:] if not got else ''})")
    if not any(c == "app_crash" for _, c in got):
        for r in reports:
            print("     event:", json.dumps((r.get("rd_report") or {}).get("deviations", []))[:600])
            print("     candidates:", json.dumps((r.get("rd_report") or {}).get("category_candidates", []))[:400])

    shutil.rmtree(d, ignore_errors=True)
    print(f"{len(FAILS)} failed" if FAILS else "investigation on simapp: all checks passed")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
