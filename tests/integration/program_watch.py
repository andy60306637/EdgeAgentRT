#!/usr/bin/env python3
"""agentd's daemon and a unit that runs another program than its baseline's (H06, 2026-12-25).

The unit's ExecStart first is the baseline's program, then /bin/sh (as a drop-in would do), then the
baseline's again. Checked: nothing is raised for the baseline's program; a changed one is raised once,
within two checks 10 s apart; a restarted agentd, also in another boot, does not raise it again.
Needs no simapp: the application's journal is empty.

  program_watch.py AGENTD FAKE_SYSTEMCTL FAKE_JOURNALCTL SRC
"""
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor

UNIT = "app.service"
FAILS = []


def check(ok, what):
    print(("ok   " if ok else "FAIL ") + what, flush=True)
    if not ok:
        FAILS.append(what)


def main():
    agentd, fake_systemctl, fake_journalctl, src = [os.path.abspath(x) for x in sys.argv[1:5]]
    d = tempfile.mkdtemp(prefix="program-watch-")
    for sub in ("systemctl", "apps.d"):
        os.makedirs(f"{d}/{sub}")
    program = f"{d}/app"
    with open(program, "w") as f:
        f.write("the application\n")
    with open(f"{d}/baseline.json", "w") as f:
        json.dump({"format": "edgeagent-logbase/1", "unit": UNIT, "spine": [], "vocabulary": [], "runs": 3,
                   "binary": {"path": program, "sha256": hashlib.sha256(open(program, "rb").read()).hexdigest()}}, f)
    with open(f"{d}/apps.d/app.conf", "w") as f:
        f.write(f"unit = {UNIT}\nbaseline = {d}/baseline.json\npoll_s = 1\n")
    open(f"{d}/journal.json", "w").close()
    env = dict(os.environ, FAKE_SYSTEMCTL_STATE=f"{d}/systemctl", FAKE_JOURNAL_JSON=f"{d}/journal.json",
               EDGEAGENT_SCHEMA_DIR=f"{src}/schemas", PYTHONPATH=src)

    def exec_start(path):
        with open(f"{d}/systemctl/{UNIT}", "w") as f:
            f.write(f"Id={UNIT}\nLoadState=loaded\nActiveState=active\nSubState=running\nResult=success\n"
                    f"ExecMainStatus=0\nNRestarts=0\nExecStart={{ path={path} ; argv[]={path} ; ignore_errors=no }}\n")

    def daemon(seconds, reports):
        """The summaries of the reports agentd wrote while it ran for `seconds`, and its trace."""
        trace = f"{d}/trace-{reports}-{time.monotonic_ns()}.jsonl"
        p = subprocess.Popen([agentd, "--apps-dir", f"{d}/apps.d", "--systemctl", fake_systemctl, "--journalctl",
                              fake_journalctl, "--daemon", "--monitors", "apps", "--assessment", "rule",
                              "--report-dir", f"{d}/{reports}", "--trace", trace],
                             env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        time.sleep(seconds)
        p.terminate()
        out, err = p.communicate(timeout=20)
        reps = [json.loads(l) for l in out.splitlines() if l.startswith("{") and '"rd_report"' in l]
        if p.returncode != 0:
            print(err[-600:])
        lines = [json.loads(l) for l in open(trace)]
        return [r["rd_report"]["summary"] for r in reps], [l.get("state") for l in lines if l.get("kind") == "app_monitor_state"]

    exec_start(program)
    got, states = daemon(4, "r1")
    check(got == [] and "baseline_stale" not in states, f"the baseline's program: nothing raised ({got}, {states})")
    exec_start("/bin/sh")
    got, states = daemon(16, "r1")
    check(len(got) == 1 and "the unit runs /bin/sh" in got[0], f"a changed ExecStart: raised once ({got})")
    check("baseline_stale" in states, f"and the log is no longer judged ({states})")
    # agentd restarted, and the board rebooted (the state file names another boot): at the same time
    shutil.copytree(f"{d}/r1", f"{d}/r2")
    state = json.load(open(f"{d}/r1/app-monitor-state.json"))
    with open(f"{d}/r2/app-monitor-state.json", "w") as f:
        json.dump(dict(state, boot="another-boot"), f)
    with ThreadPoolExecutor(2) as ex:
        runs = [ex.submit(daemon, 16, r) for r in ("r1", "r2")]
        for what, r in zip(("agentd restarted", "after a reboot"), runs):
            got, states = r.result()
            check(got == [] and "baseline_stale" in states, f"{what}: not raised again ({got}, {states})")
    if FAILS:
        print("state:", json.dumps(state))
    shutil.rmtree(d, ignore_errors=True)
    print(f"{len(FAILS)} failed" if FAILS else "program watch: all checks passed")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
