#!/usr/bin/env python3
"""E5 soak and repeated-fault runner (plan §8.1, §8.2): 24 h smoke -> 48 h repeated fault -> 72 h.

  e5_soak.py start   --out DIR [--host H] [--interval-s 60]   start the sampler on the board
  e5_soak.py faults  --out DIR [--host H] --hours 48 [--every-min 30] [--seed N]
                                                              inject faults from the matrix, in a
                                                              seeded order, for HOURS (resumable)
  e5_soak.py fetch   --out DIR [--host H]                     copy samples, injections, audit, journal
  e5_soak.py stop    --out DIR [--host H]                     stop the sampler (then fetch)
  e5_soak.py analyse DIR                                      the report numbers -> DIR/analysis.json

Everything that counts is written on the board (/var/lib/e5-soak), so a host that sleeps or
loses the network loses nothing; `faults` only needs the network at injection times.

Injected faults (plan §8.2 matrix; each is logged on the board before it is applied, so its
restarts are counted as injected, not unexpected):

  worker_kill      SIGKILL the Python worker               agentd lives on, the worker returns
  model_kill       SIGKILL llama-server if it is running   backoff, fallback to the rule
  agentd_stall     SIGSTOP agentd for 3 min                the systemd watchdog restarts it
  event_storm      3000 events into the event FIFO         bounded queue, drops counted
  forged_control   a control request from a non-root user  denied
  app_kill         SIGKILL the application                 investigated; restarted by policy
  memory_hog       hold 60 % of MemAvailable for 2 min     model stopped or refused; monitoring on
  helper_kill      SIGKILL edgeagent-helper                actions refused while it is down

Analysis: agentd's restarts minus injected stalls (the unexpected crashes; must be 0), the RSS,
FD and thread trend over the run (least squares, per hour, first hour skipped), MemAvailable and
kmalloc-256 trend (the camera path's kernel leak, reported separately because it is not
agentd's), event drops, and audit records: actions done, refused, and any without approval.
The camera leak alone bounds a run: about 630 MB/day at 30 fps on R36.4.4. Reboot before a
phase and watch MemAvailable; the sampler shows when the kernel, not agentd, is the limit.
"""

import argparse
import json
import os
import random
import subprocess
import sys
import time

SSH_OPTS = ["-o", "UserKnownHostsFile=/dev/null", "-o", "StrictHostKeyChecking=no", "-o", "LogLevel=ERROR",
            "-o", "ConnectTimeout=5"]
HERE = os.path.dirname(os.path.abspath(__file__))
SAMPLER = os.path.join(HERE, "..", "collectors", "soak_sampler.sh")
BOARD_DIR = "/var/lib/e5-soak"
FIFO = "/run/edgeagent/events.fifo"

FAULTS = {
    "worker_kill": "pkill -KILL -f 'ai_worker serve'",
    "model_kill": "pkill -KILL -x llama-server || echo not-running",
    "agentd_stall": "P=$(systemctl show -p MainPID --value agentd); kill -STOP $P; sleep 180; "
                    "kill -CONT $P 2>/dev/null; echo pid=$P",
    "event_storm": "i=0; while [ $i -lt 3000 ]; do "
                   "echo '{\"type\":\"e5_storm\",\"source\":\"e5\",\"severity\":\"info\",\"resource_id\":\"r'$((i % 50))'\"}'; "
                   "i=$((i+1)); done > " + FIFO,
    "forged_control": "su -s /bin/sh nobody -c 'edgeagent-ctl --json investigate edgeagent-simapp.service' ; echo rc=$?",
    "app_kill": "systemctl kill -s KILL edgeagent-simapp",
    "memory_hog": "python3 -c \"import time;a=int(open('/proc/meminfo').read().split('MemAvailable:')[1].split()[0])*1024*6//10;"
                  "b=bytearray(a);[b.__setitem__(i,1) for i in range(0,a,4096)];time.sleep(120)\"; echo done",
    "helper_kill": "systemctl kill -s KILL edgeagent-helper",
}


def ssh(host, script, timeout=300, check=True):
    r = subprocess.run(["ssh", *SSH_OPTS, f"root@{host}", script], capture_output=True, text=True, timeout=timeout)
    if check and r.returncode != 0:
        raise RuntimeError(f"board: {script[:100]}: {r.stderr.strip()[:300]}")
    return r.stdout


def start(a):
    os.makedirs(a.out, exist_ok=True)
    subprocess.run(["scp", "-q", *SSH_OPTS, SAMPLER, f"root@{a.host}:/usr/local/bin/e5-soak-sampler"], check=True)
    facts = ssh(a.host, f"mkdir -p {BOARD_DIR}; chmod 755 /usr/local/bin/e5-soak-sampler; "
                        "uname -r; cat /proc/sys/kernel/random/boot_id; cut -d' ' -f1 /proc/uptime; "
                        "sha256sum /usr/bin/agentd | cut -c1-16; systemctl show -p ExecStart --value agentd | cut -c1-700")
    ssh(a.host, f"systemctl reset-failed e5-sampler 2>/dev/null; systemd-run --unit=e5-sampler "
                f"/usr/local/bin/e5-soak-sampler {BOARD_DIR}/samples.jsonl {a.interval_s}")
    with open(os.path.join(a.out, "start.txt"), "w") as f:
        f.write(time.strftime("%Y-%m-%dT%H:%M:%S%z") + "\n" + facts)
    print(facts)


def faults(a):
    rng = random.Random(a.seed)
    names = sorted(FAULTS)
    end = time.time() + a.hours * 3600
    log = os.path.join(a.out, "faults-host.log")
    n = 0
    while time.time() < end:
        if n % len(names) == 0:
            order = names[:]
            rng.shuffle(order)
        name = order[n % len(names)]
        n += 1
        rec = json.dumps({"fault": name, "seq": n})
        try:
            # Logged on the board first, with the board's own clock.
            out = ssh(a.host, f"echo \"$(cut -d' ' -f1 /proc/uptime) $(date +%s) {rec}\" >> {BOARD_DIR}/injections.txt; "
                              f"{FAULTS[name]}", timeout=400, check=False)
            status = out.strip().splitlines()[-1:] or [""]
        except (subprocess.TimeoutExpired, OSError) as e:
            status = [f"host error: {e}"]
        with open(log, "a") as f:
            f.write(f"{time.strftime('%Y-%m-%dT%H:%M:%S')} {name} {status[0][:200]}\n")
        print(f"{time.strftime('%H:%M:%S')} {name}: {status[0][:120]}", flush=True)
        time.sleep(max(0.0, min(a.every_min * 60, end - time.time())))


def fetch(a):
    os.makedirs(a.out, exist_ok=True)
    for name in ("samples.jsonl", "injections.txt"):
        with open(os.path.join(a.out, name), "w") as f:
            f.write(ssh(a.host, f"cat {BOARD_DIR}/{name} 2>/dev/null", check=False))
    with open(os.path.join(a.out, "audit.jsonl"), "w") as f:
        f.write(ssh(a.host, "cat /var/lib/edgeagent/audit.jsonl 2>/dev/null", check=False))
    with open(os.path.join(a.out, "agentd-journal.txt"), "w") as f:
        f.write(ssh(a.host, "journalctl -u agentd -o short-monotonic --no-pager -b | "
                            "grep -E 'agentd_started|agentd_stopped|watchdog|queue_overflow|health\"|Main process exited|"
                            "history_|retention|denied|degraded'", timeout=600, check=False))
    print("fetched to", a.out)


def stop(a):
    ssh(a.host, "systemctl stop e5-sampler", check=False)
    fetch(a)


def slope_per_hour(points):
    """Least-squares slope of [(t_s, v)] in units per hour."""
    if len(points) < 3:
        return None
    n = len(points)
    mt = sum(t for t, _ in points) / n
    mv = sum(v for _, v in points) / n
    den = sum((t - mt) ** 2 for t, _ in points)
    return None if den == 0 else round(sum((t - mt) * (v - mv) for t, v in points) / den * 3600, 3)


def analyse(d):
    samples = [json.loads(x) for x in open(os.path.join(d, "samples.jsonl")) if x.strip()]
    inj = []
    if os.path.exists(os.path.join(d, "injections.txt")):
        for line in open(os.path.join(d, "injections.txt")):
            parts = line.split(" ", 2)
            if len(parts) == 3:
                inj.append({"uptime_s": float(parts[0]), **json.loads(parts[2])})
    if not samples:
        raise SystemExit("no samples")
    t0 = samples[0]["uptime_s"]
    hours = (samples[-1]["uptime_s"] - t0) / 3600
    out = {"hours": round(hours, 2), "samples": len(samples), "injected": {}}
    for i in inj:
        out["injected"][i["fault"]] = out["injected"].get(i["fault"], 0) + 1
    # Restarts: NRestarts counts systemd's restarts of a unit (watchdog and crashes); the
    # injected stalls and kills explain some of them.
    expected = {"agentd": out["injected"].get("agentd_stall", 0),
                "edgeagent-simapp": out["injected"].get("app_kill", 0),
                "edgeagent-helper": out["injected"].get("helper_kill", 0)}
    units = {}
    for u in samples[0]["units"]:
        rs = [s["units"][u]["restarts"] for s in samples if u in s["units"]]
        restarts = max(rs) - rs[0] if rs else 0
        pts = [(s["uptime_s"], s["units"][u]) for s in samples if u in s["units"] and s["units"][u]["pid"]]
        late = [(t, x) for t, x in pts if t - t0 >= 3600] or pts
        units[u] = {
            "restarts": restarts,
            "injected": expected.get(u),
            "unexpected": None if u not in expected else max(0, restarts - expected[u]),
            "rss_kib_last": pts[-1][1]["rss_kib"] if pts else None,
            "rss_kib_max": max((x["rss_kib"] for _, x in pts), default=None),
            "rss_kib_per_h": slope_per_hour([(t, x["rss_kib"]) for t, x in late]),
            "fds_per_h": slope_per_hour([(t, x["fds"]) for t, x in late]),
            "threads_per_h": slope_per_hour([(t, x["threads"]) for t, x in late]),
            "fds_max": max((x["fds"] for _, x in pts), default=None),
            "threads_max": max((x["threads"] for _, x in pts), default=None),
            "pids": len({x["pid"] for _, x in pts}),
        }
    out["units"] = units
    out["system"] = {
        "mem_available_kib_min": min(s["mem_available_kib"] for s in samples),
        "mem_available_kib_per_h": slope_per_hour([(s["uptime_s"], s["mem_available_kib"]) for s in samples]),
        "kmalloc256_per_h": slope_per_hour([(s["uptime_s"], s["kmalloc256"]) for s in samples]),
        "sunreclaim_kib_per_h": slope_per_hour([(s["uptime_s"], s["sunreclaim_kib"]) for s in samples]),
        "temp_c_max": max(s["temp_mc"] for s in samples) / 1000,
        "state_dir_kib_last": samples[-1]["state_dir_kib"],
    }
    # Audit (ADR-21): what agentd refused (recovery_decision) and did (action_requested,
    # action_finished), by record kind and status. Whether each action was allowed is checked
    # against the policy and approvals by hand; the forged_control injections must all be refused.
    acts = {"records": 0, "by_kind": {}}
    p = os.path.join(d, "audit.jsonl")
    if os.path.exists(p):
        for line in open(p):
            try:
                r = json.loads(line)
            except ValueError:
                continue
            acts["records"] += 1
            kind = r.get("kind", "?")
            rec = r.get("record", r)
            status = rec.get("status", "") if isinstance(rec, dict) else ""
            key = f"{kind}:{status}" if status else kind
            acts["by_kind"][key] = acts["by_kind"].get(key, 0) + 1
    out["audit"] = acts
    j = os.path.join(d, "agentd-journal.txt")
    if os.path.exists(j):
        text = open(j).read()
        out["journal"] = {"agentd_started": text.count("agentd_started"), "queue_overflow": text.count("queue_overflow"),
                          "watchdog": text.lower().count("watchdog"), "history_errors": text.count("history_write_failed")}
    with open(os.path.join(d, "analysis.json"), "w") as f:
        json.dump(out, f, indent=1)
    print(json.dumps(out, indent=1))
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name in ("start", "faults", "fetch", "stop"):
        p = sub.add_parser(name)
        p.add_argument("--host", default="192.168.0.200")
        p.add_argument("--out", required=True)
        if name == "start":
            p.add_argument("--interval-s", type=int, default=60)
        if name == "faults":
            p.add_argument("--hours", type=float, required=True)
            p.add_argument("--every-min", type=float, default=30)
            p.add_argument("--seed", type=int, default=1)
    p = sub.add_parser("analyse")
    p.add_argument("dir")
    a = ap.parse_args()
    if a.cmd == "analyse":
        analyse(a.dir)
    else:
        {"start": start, "faults": faults, "fetch": fetch, "stop": stop}[a.cmd](a)
    return 0


if __name__ == "__main__":
    sys.exit(main())
