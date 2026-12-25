#!/usr/bin/env python3
"""agentd's telemetry recorder (S1): real /proc and cgroups of this host, a fake journal and systemctl.

Checked: header and units first, steps without gaps, log counts in the step the lines were written in, only
lines written after the start, no log text in the file, and nothing at all without --telemetry-dir.

  telemetry_recorder.py AGENTD FAKE_SYSTEMCTL FAKE_JOURNALCTL
"""
import glob
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time

FAILS = []
STEP = 200


def check(ok, what):
    print(("ok   " if ok else "FAIL ") + what, flush=True)
    if not ok:
        FAILS.append(what)


def main():
    agentd, fake_systemctl, fake_journalctl = [os.path.abspath(x) for x in sys.argv[1:4]]
    d = tempfile.mkdtemp(prefix="telemetry-")
    os.makedirs(f"{d}/systemctl")
    with open(f"{d}/systemctl/*.service", "w") as f:  # the recorder asks for this pattern
        f.write("Id=app.service\nActiveState=active\nSubState=running\nNRestarts=0\nRequires=db.service\nAfter=db.service\n")
    n = 0

    def log(message, **more):
        nonlocal n
        n += 1
        ms = time.monotonic_ns() // 1000000
        with open(f"{d}/journal.json", "a") as f:
            f.write(json.dumps({"__CURSOR": f"c{n}", "__MONOTONIC_TIMESTAMP": str(ms * 1000), "_PID": "77", "PRIORITY": "6",
                                "_SYSTEMD_UNIT": "app.service", "MESSAGE": message, **more}) + "\n")
        return ms

    log("before the start")
    env = dict(os.environ, FAKE_SYSTEMCTL_STATE=f"{d}/systemctl", FAKE_JOURNAL_JSON=f"{d}/journal.json")

    def start(*more):
        return subprocess.Popen([agentd, "--daemon", "--monitors", "none", "--systemctl", fake_systemctl, "--journalctl", fake_journalctl,
                                 "--trace", f"{d}/trace.jsonl", *more], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)

    p = start("--telemetry-dir", f"{d}/tel", "--telemetry-step-ms", str(STEP))
    time.sleep(1.5)
    at = log("the secret word is 4711", PRIORITY="3")
    log("app.service: Failed with result 'x'.", _PID="1", UNIT="app.service", MESSAGE_ID="d9b373ed55a64feb8242e02dbe79a49c")
    time.sleep(6)
    p.terminate()
    _, err = p.communicate(timeout=20)
    check(p.returncode == 0, f"agentd stopped normally ({p.returncode} {err[-300:]})")
    files = glob.glob(f"{d}/tel/*")
    check(len(files) == 1, f"one file ({files})")
    text = open(files[0]).read()
    recs = [json.loads(l) for l in text.splitlines()]
    kinds = [r["k"] for r in recs]
    check(kinds[:3] == ["h", "u", "s"], f"header, units, then samples ({kinds[:4]})")
    check(recs[1]["units"]["app.service"]["needs"] == ["db.service"], "the units' relations")
    s = [r for r in recs if r["k"] == "s"]
    gaps = [b["t"] // STEP - a["t"] // STEP for a, b in zip(s, s[1:])]
    check(len(s) > 20 and gaps.count(1) >= len(gaps) - 2, f"one sample a step ({len(s)}, steps {sorted(set(gaps))})")
    check(all(r["cpu"] and r["mem_available_kb"] > 0 for r in s), "CPU and memory of this host")
    logs = [r for r in recs if r["k"] == "l"]
    units = {k: v for r in logs for k, v in r["units"].items()}
    check(sum(u.get("n", 0) for r in logs for u in r["units"].values()) == 1, f"only the line written after the start ({units})")
    check(any(r["t"] <= at < r["t"] + STEP and r["units"].get("app.service", {}).get("w") == 1 for r in logs), "in the step it was written in")
    check(any(u.get("state") == {"failed": 1} for r in logs for u in r["units"].values()), "the service's failure")
    j = [r for r in recs if r["k"] == "j"]
    check(j and all(a["to"] == b["from"] for a, b in zip(j, j[1:])) and any(r["from"] <= at < r["to"] for r in j), f"what was read ({j})")
    check("secret" not in text and "before" not in text, "no log text")
    p = start()
    time.sleep(1)
    p.terminate()
    p.communicate(timeout=20)
    check(len(glob.glob(f"{d}/**/telemetry-*", recursive=True)) == 1, "off by default")
    shutil.rmtree(d, ignore_errors=True)
    print(f"{len(FAILS)} failed" if FAILS else "telemetry recorder: all checks passed")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
