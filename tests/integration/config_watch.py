#!/usr/bin/env python3
"""agentd's daemon and a unit started with a configuration that differs from its snapshot (H02, 2026-12-26).

The application's log stays empty, so nothing but the comparison can raise an event. Checked: nothing for
the snapshot's configuration, nor for a changed file before the unit is started again; then one event; none
again after a restart of agentd, after a reboot, or when the unit starts with the snapshot's configuration.

  config_watch.py AGENTD CTL FAKE_SYSTEMCTL FAKE_JOURNALCTL SRC
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time

UNIT = "app.service"
FAILS = []


def check(ok, what):
    print(("ok   " if ok else "FAIL ") + what, flush=True)
    if not ok:
        FAILS.append(what)


def main():
    agentd, ctl, fake_systemctl, fake_journalctl, src = [os.path.abspath(x) for x in sys.argv[1:6]]
    d = tempfile.mkdtemp(prefix="config-watch-")
    for sub in ("systemctl", "apps.d", "lib"):
        os.makedirs(f"{d}/{sub}")
    with open(f"{d}/{UNIT}", "w") as f:
        f.write("[Service]\nExecStart=/bin/true\n")
    # No log baseline: the comparison does not need one.
    with open(f"{d}/apps.d/app.conf", "w") as f:
        f.write(f"unit = {UNIT}\nbaseline = {d}/lib/{UNIT}.json\nconfig = {d}/app.conf\npoll_s = 1\n")
    open(f"{d}/journal.json", "w").close()
    env = dict(os.environ, FAKE_SYSTEMCTL_STATE=f"{d}/systemctl", FAKE_JOURNAL_JSON=f"{d}/journal.json",
               EDGEAGENT_SCHEMA_DIR=f"{src}/schemas", PYTHONPATH=src)

    def config(text):
        with open(f"{d}/app.conf", "w") as f:
            f.write(text)
        time.sleep(0.05)

    def start_unit():
        with open(f"{d}/systemctl/{UNIT}", "w") as f:
            f.write(f"Id={UNIT}\nLoadState=loaded\nActiveState=active\nSubState=running\nResult=success\nExecMainStatus=0\n"
                    f"NRestarts=0\nFragmentPath={d}/{UNIT}\nDropInPaths=\nNeedDaemonReload=no\n"
                    f"ExecStart={{ path=/bin/true ; argv[]=/bin/true ; ignore_errors=no }}\n"
                    f"ExecMainStartTimestampMonotonic={int(time.monotonic() * 1e6)}\n")
        time.sleep(0.05)

    def daemon(seconds):
        """The summaries of the reports agentd wrote while it ran for `seconds`."""
        p = subprocess.Popen([agentd, "--apps-dir", f"{d}/apps.d", "--systemctl", fake_systemctl, "--journalctl",
                              fake_journalctl, "--daemon", "--monitors", "apps", "--assessment", "rule",
                              "--report-dir", f"{d}/reports"],
                             env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        time.sleep(seconds)
        p.terminate()
        out, err = p.communicate(timeout=20)
        if p.returncode != 0:
            print(err[-600:])
        return [json.loads(l)["rd_report"] for l in out.splitlines() if l.startswith("{") and '"rd_report"' in l]

    config("fps = 30\nlisten = any\n")
    start_unit()
    r = subprocess.run([ctl, "baseline", "learn-config", "--unit", UNIT, "--apps-dir", f"{d}/apps.d", "--systemctl",
                        fake_systemctl, "--as-user", "root"], env=env, capture_output=True, text=True, timeout=30)
    check(r.returncode == 0, f"a snapshot is taken {r.stderr}")
    got = daemon(3)
    check(got == [], f"the snapshot's configuration: nothing raised ({got})")
    config("fps = 30\nlisten = 127.0.0.1\n")
    got = daemon(13)
    check(got == [], f"changed, but the unit was not started with it: nothing raised ({got})")
    start_unit()
    got = daemon(14)
    check(len(got) == 1 and "app.conf: 1 setting differs from the snapshot (listen)" in got[0]["summary"], f"started with it: raised once ({got})")
    got = daemon(13)
    check(got == [], f"agentd restarted: not raised again ({got})")
    state_file = f"{d}/reports/app-monitor-state.json"
    with open(state_file) as f:
        state = json.load(f)
    with open(state_file, "w") as f:
        json.dump(dict(state, boot="another-boot"), f)
    start_unit()
    got = daemon(13)
    check(got == [], f"after a reboot with the same difference: not raised again ({got})")
    config("fps = 30\nlisten = any\n")
    start_unit()
    got = daemon(3)
    with open(state_file) as f:
        state = json.load(f)
    check(got == [] and state["configs"][UNIT]["reported"] == "", f"set back: nothing raised, armed again ({got}, {state})")
    shutil.rmtree(d, ignore_errors=True)
    print(f"{len(FAILS)} failed" if FAILS else "config watch: all checks passed")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
