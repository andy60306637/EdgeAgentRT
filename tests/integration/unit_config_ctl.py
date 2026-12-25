#!/usr/bin/env python3
"""edgeagent-ctl baseline learn-config / show-config (P1) with a fake systemctl: takes a snapshot of a
configuration the service runs with, refuses one it has not started with, and keeps secrets out."""

import json
import os
import pathlib
import stat
import subprocess
import sys
import tempfile
import time

ctl = sys.argv[1]
failures = []


def check(ok, what):
    if not ok:
        failures.append(what)
        print("FAIL:", what)


with tempfile.TemporaryDirectory() as tmp:
    d = pathlib.Path(tmp)
    (d / "apps").mkdir()
    (d / "app.conf").write_text("fps = 30\napi_token = CANARY\n")
    (d / "key").write_text("CANARY")
    (d / "app.service").write_text("[Service]\nExecStart=/bin/app\n")
    (d / "apps/app.conf").write_text(
        f"unit = app.service\nbaseline = {d}/lib/app.service.json\nconfig = {d}/app.conf\nprivate_files = {d}/key\n")
    start, state, reload = d / "start", d / "state", d / "reload"
    fake = d / "systemctl"
    fake.write_text(f"""#!/bin/sh
case "$*" in
  *Requisite*) exit 0 ;;
  *ExecMainStart*) echo "ActiveState=$(cat {state})"; echo Result=success; echo "ExecMainStartTimestampMonotonic=$(cat {start})" ;;
  *) echo Id=app.service; echo FragmentPath={d}/app.service; echo DropInPaths=; echo "NeedDaemonReload=$(cat {reload})" ;;
esac
""")
    fake.chmod(fake.stat().st_mode | stat.S_IXUSR)

    def run(verb, *extra):
        # As a normal user nothing is dropped; as root (a CI container) read as root.
        return subprocess.run([ctl, "baseline", verb, "--unit", "app.service", "--apps-dir", str(d / "apps"), "--systemctl",
                               str(fake), "--as-user", "root", *extra], capture_output=True, text=True, timeout=30)

    def started_now():
        time.sleep(0.05)
        start.write_text(str(int(time.monotonic() * 1e6)))
        time.sleep(0.05)

    snap = d / "lib/app.service.config.json"
    state.write_text("active")
    reload.write_text("no")
    started_now()
    check(run("show-config").returncode == 1, "show-config before a snapshot fails")
    r = run("learn-config")
    check(r.returncode == 0 and snap.exists(), f"a snapshot is taken: {r.stderr}")
    check(stat.S_IMODE(os.stat(snap).st_mode) == 0o640, "the snapshot is 0640")
    check("CANARY" not in snap.read_text() + r.stdout + r.stderr, "no secret in the snapshot or the output")
    s = run("show-config")
    check("fps = 30" in s.stdout and "api_token = (masked)" in s.stdout and "CANARY" not in s.stdout, "show-config masks")
    before = snap.read_text()

    (d / "app.conf").write_text("fps = 10\n")  # changed after the service started
    r = run("learn-config")
    check(r.returncode == 1 and "changed after the service started" in r.stderr, "an unproven configuration is refused")
    check(snap.read_text() == before, "a refused snapshot leaves the old one")
    check(run("learn-config", "--force").returncode == 0 and snap.read_text() != before, "--force takes it")
    started_now()
    state.write_text("failed")
    check("not active" in run("learn-config").stderr, "a failed service is refused")
    state.write_text("active")
    reload.write_text("yes")
    check("daemon-reload" in run("learn-config").stderr, "a pending daemon-reload is refused")
    r = subprocess.run([ctl, "baseline", "learn-config", "--unit", "other.service", "--apps-dir", str(d / "apps")],
                       capture_output=True, text=True, timeout=30)
    check(r.returncode == 1 and "not an application" in r.stderr, "an unknown unit is refused")
    check(json.loads(snap.read_text())["format"] == "edgeagent-unitconfig/1", "the format is versioned")

print("ok" if not failures else f"{len(failures)} failure(s)")
sys.exit(1 if failures else 0)
