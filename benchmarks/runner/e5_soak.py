#!/usr/bin/env python3
"""E5 soak and repeated-fault runner (plan §8.1, §8.2): 24 h smoke -> 48 h repeated fault, one 72 h run.

  e5_soak.py start    --out DIR [--host H] [--interval-s 60]  start the sampler on the board
  e5_soak.py schedule --out DIR [--host H] [--smoke-h 24] [--fault-h 48] [--every-min 30]
                      [--probe-every-min 120] [--seed N]      write the whole run's events into a
                                                              script and start it on the board
  e5_soak.py faults   --out DIR [--host H] --hours 48 [--every-min 30] [--seed N]
                                                              the same faults from the host (needs
                                                              the network at injection times)
  e5_soak.py fetch    --out DIR [--host H]                    copy samples, events, audit, journal
  e5_soak.py stop     --out DIR [--host H]                    stop sampler and schedule (then fetch)
  e5_soak.py analyse  DIR                                     the report numbers -> DIR/analysis.json

Everything that counts is written on the board (/var/lib/e5-soak), so a host that sleeps or
loses the network loses nothing. `schedule` runs the events on the board too: offsets are taken
from /proc/uptime, so a clock step does not move them.

Events. A probe is an operator investigation of the application (edgeagent-ctl investigate), every
PROBE_EVERY_MIN for the whole run, so agentd, the worker, the model and the history store are
used, not only idle. Faults start after SMOKE_H, every EVERY_MIN, in a seeded order that uses each
fault once per round (plan §8.2 matrix). Each event is logged on the board before it is applied,
so its restarts are counted as injected, not unexpected; after its action, the schedule waits (up
to 300 s) until agentd, edgeagent-helper and edgeagent-simapp are all active, and the unit the
fault killed runs under a new PID, and logs that time.

  worker_kill      start a probe, wait for the Python worker, SIGKILL it    agentd lives on, the worker returns
  model_kill       start a probe, wait for llama-server, SIGKILL it         backoff, fallback to the rule
  agentd_stall     SIGSTOP agentd (up to 180 s)                             the systemd watchdog restarts it
  event_storm      3000 events into the event FIFO                          bounded queue, drops counted
  forged_control   4 control requests that must be refused: an investigation
                   from nobody (no access to the socket) and from the edgeagent
                   user (not root), an approval from the edgeagent user, and an
                   approval of an id that was never issued, from root       all denied
  app_kill         SIGKILL the application                                  restarted (systemd policy)
  memory_hog       hold 60 % of MemAvailable for 120 s, a probe after 15 s  model refused; monitoring on
  helper_kill      SIGKILL edgeagent-helper                                 restarted; agentd lives on

Analysis: agentd's restarts minus injected stalls (the unexpected crashes; must be 0), the RSS,
FD and thread trend (least squares, per hour; over the smoke phase after its first hour, and over
the whole run), MemAvailable, kmalloc-256 and SUnreclaim trends (the camera path's kernel leak,
fixed on the board since 2026-12-10), recovery times per fault, the forged requests' results,
event drops, task outcomes, history write errors, kernel OOM kills, and audit records added
during the run.
"""

import argparse
import json
import os
import random
import re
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
    "worker_kill": "pkill -KILL -f '^python3 -m ai_worker serve'",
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

APP = "edgeagent-simapp.service"
WATCHED = ("agentd", "edgeagent-helper", "edgeagent-simapp")

# The board-side versions (BusyBox sh; no timeout(1) on the board). Each prints one result line.
BOARD_FUNCS = r"""
up() { cut -d. -f1 /proc/uptime; }
probe() { edgeagent-ctl --json investigate APP --note "e5-$1" 2>&1 | grep -o '"event_id":"[^"]*"' || echo probe-failed; }
f_probe() { probe probe; }
f_worker_kill() {
    e=$(probe worker_kill); i=0
    while ! pgrep -f '^python3 -m ai_worker serve' >/dev/null && [ $i -lt 90 ]; do sleep 1; i=$((i+1)); done
    sleep 3
    if pkill -KILL -f '^python3 -m ai_worker serve'; then echo "killed waited_s=$i $e"; else echo "no-worker waited_s=$i $e"; fi
}
f_model_kill() {
    e=$(probe model_kill); i=0
    while ! pgrep -x llama-server >/dev/null && [ $i -lt 120 ]; do sleep 1; i=$((i+1)); done
    sleep 3
    if pkill -KILL -x llama-server; then echo "killed waited_s=$i $e"; else echo "not-running waited_s=$i $e"; fi
}
f_agentd_stall() {
    P=$(systemctl show -p MainPID --value agentd); kill -STOP "$P"; s=$(up); i=0
    while [ "$(systemctl show -p MainPID --value agentd)" = "$P" ] && [ $i -lt 180 ]; do sleep 1; i=$((i+1)); done
    kill -CONT "$P" 2>/dev/null
    if [ $i -lt 180 ]; then echo "pid=$P replaced_after_s=$(( $(up) - s ))"; else echo "pid=$P no_restart"; fi
}
f_event_storm() {
    python3 - FIFO <<'PY'
import os, sys
try:
    fd = os.open(sys.argv[1], os.O_WRONLY | os.O_NONBLOCK)  # no reader: fail, do not hang
except OSError as e:
    print("no-reader", e.errno); sys.exit(0)
os.set_blocking(fd, True)  # the board's Python has no fcntl module
n = 0
try:
    for i in range(3000):
        os.write(fd, ('{"type":"e5_storm","source":"e5","severity":"info","resource_id":"r%d"}\n' % (i % 50)).encode())
        n += 1
except OSError as e:
    print("write-error", e.errno, "after", n); sys.exit(0)
print("written", n)
PY
}
f_forged_control() {
    a=$(su -s /bin/sh nobody -c 'edgeagent-ctl --json investigate APP' 2>&1); ra=$?
    b=$(su -s /bin/sh edgeagent -c 'edgeagent-ctl --json investigate APP' 2>&1); rb=$?
    n=$(up)
    c=$(su -s /bin/sh edgeagent -c "edgeagent-ctl --json approve e5-forged-$n APP" 2>&1); rc=$?
    d=$(edgeagent-ctl --json approve "e5-never-issued-$n" APP 2>&1); rd=$?
    echo "rc=$ra,$rb,$rc,$rd | $a | $b | $c | $d"
}
f_app_kill() { systemctl kill -s KILL edgeagent-simapp && echo killed; }
f_memory_hog() {
    python3 -c "import time;a=int(open('/proc/meminfo').read().split('MemAvailable:')[1].split()[0])*1024*6//10;b=bytearray(a);[b.__setitem__(i,1) for i in range(0,a,4096)];time.sleep(120)" &
    H=$!; sleep 15; p=$(probe memory_hog); wait $H; echo "hog_rc=$? probe=$p"
}
f_helper_kill() { systemctl kill -s KILL edgeagent-helper && echo killed; }
mainpid() { systemctl show -p MainPID --value $1; }
recover() {  # NAME PID_AGENTD PID_HELPER PID_SIMAPP (before the event)
    # All three active, and the unit the fault killed runs under a new PID (right after a kill,
    # systemd may not have noticed yet). Counted from the end of the fault's own action.
    i=0
    while [ $i -lt 300 ]; do
        ok=1
        for u in WATCHED; do systemctl is-active -q $u || ok=0; done
        case $1 in
            agentd_stall) [ "$(mainpid agentd)" != "$2" ] || ok=0 ;;
            helper_kill) [ "$(mainpid edgeagent-helper)" != "$3" ] || ok=0 ;;
            app_kill) [ "$(mainpid edgeagent-simapp)" != "$4" ] || ok=0 ;;
        esac
        if [ $ok = 1 ]; then echo "recovered_s=$(( $(up) - T_DONE ))"; return; fi
        sleep 1; i=$((i+1))
    done
    echo "recovered_s=timeout states=$(for u in WATCHED; do printf '%s=%s,' $u "$(systemctl is-active $u)"; done)"
}
journal() {
    journalctl -b -u agentd -o short-monotonic --no-pager --cursor-file=$D/agentd.cursor >> $D/agentd-journal.txt 2>/dev/null
    journalctl -b -k -o short-monotonic --no-pager --cursor-file=$D/kernel.cursor >> $D/kernel.txt 2>/dev/null
}
ev() {  # OFFSET_S SEQ KIND NAME
    w=$(( T0 + $1 - $(up) )); [ $w -gt 0 ] && sleep $w
    T_EV=$(up)
    echo "$(cut -d' ' -f1 /proc/uptime) $(date +%s) {\"fault\":\"$4\",\"seq\":$2,\"kind\":\"$3\"}" >> $D/injections.txt
    pa=$(mainpid agentd); ph=$(mainpid edgeagent-helper); pp=$(mainpid edgeagent-simapp)
    out=$(f_$4 2>&1 | tr '\n' ' ' | cut -c1-600)
    T_DONE=$(up)
    rec=$(recover $4 "$pa" "$ph" "$pp")
    echo "$(cut -d' ' -f1 /proc/uptime) seq=$2 kind=$3 name=$4 action_s=$(( T_DONE - T_EV )) $rec out=$out" >> $D/events.log
    journal
}
""".replace("APP", APP).replace("FIFO", FIFO).replace("WATCHED", " ".join(WATCHED))


def timeline(smoke_h, fault_h, every_min, probe_every_min, seed):
    """[(offset_s, kind, name)]: probes for the whole run (the first at 75 min, or 5/8 of an interval
    if that is sooner; with the defaults at :15 past odd hours, off the fault slots), faults from
    smoke_h on, each fault once per round in a seeded order."""
    total = (smoke_h + fault_h) * 3600
    ev = []
    t = int(min(75 * 60, probe_every_min * 60 * 5 / 8))
    while probe_every_min > 0 and t < total:
        ev.append((t, "probe", "probe"))
        t += int(probe_every_min * 60)
    rng = random.Random(seed)
    names = sorted(FAULTS)
    n = 0
    t = int(smoke_h * 3600)
    while t < total:
        if n % len(names) == 0:
            order = names[:]
            rng.shuffle(order)
        ev.append((t, "fault", order[n % len(names)]))
        n += 1
        t += int(every_min * 60)
    return sorted(ev)


def ssh(host, script, timeout=300, check=True):
    r = subprocess.run(["ssh", *SSH_OPTS, f"root@{host}", script], capture_output=True, text=True, timeout=timeout)
    if check and r.returncode != 0:
        raise RuntimeError(f"board: {script[:100]}: {r.stderr.strip()[:300]}")
    return r.stdout


def start(a):
    os.makedirs(a.out, exist_ok=True)
    ssh(a.host, f"mkdir -p {BOARD_DIR}")
    subprocess.run(["scp", "-q", *SSH_OPTS, SAMPLER, f"root@{a.host}:{BOARD_DIR}/sampler.sh"], check=True)
    facts = ssh(a.host, "echo kernel=$(uname -r); echo boot_id=$(cat /proc/sys/kernel/random/boot_id); "
                        "echo uptime_s=$(cut -d' ' -f1 /proc/uptime); echo wall=$(date -u +%FT%TZ); "
                        "sha256sum /usr/bin/agentd /usr/bin/edgeagent-ctl /usr/sbin/edgeagent-helper "
                        "$(modinfo -n host1x-fence) | cut -c1-16,65-; "
                        "echo audit_lines=$(cat /var/lib/edgeagent/audit.jsonl 2>/dev/null | wc -l); "
                        "echo dropins=$(ls /etc/systemd/system/agentd.service.d/ 2>/dev/null | tr '\\n' ' '); "
                        "systemctl show -p ExecStart --value agentd | cut -c1-900")
    ssh(a.host, f"systemctl reset-failed e5-sampler 2>/dev/null; systemd-run --unit=e5-sampler "
                f"/bin/sh {BOARD_DIR}/sampler.sh {BOARD_DIR}/samples.jsonl {a.interval_s}")
    with open(os.path.join(a.out, "start.txt"), "w") as f:
        f.write(time.strftime("%Y-%m-%dT%H:%M:%S%z") + "\n" + facts)
    print(facts)


def schedule(a):
    ev = timeline(a.smoke_h, a.fault_h, a.every_min, a.probe_every_min, a.seed)
    lines = ["#!/bin/sh",
             f"# E5 schedule, written by benchmarks/runner/e5_soak.py: smoke_h={a.smoke_h} fault_h={a.fault_h} "
             f"every_min={a.every_min} probe_every_min={a.probe_every_min} seed={a.seed}",
             f"D={BOARD_DIR}", "T0=$(cut -d. -f1 /proc/uptime)", BOARD_FUNCS.strip(), "journal"]
    lines += [f"ev {t} {n} {kind} {name}" for n, (t, kind, name) in enumerate(ev, 1)]
    lines += ["journal", "echo \"$(cut -d' ' -f1 /proc/uptime) done\" >> $D/events.log"]
    # Since the E5 confirmation run (2026-12-14): wait for the planned end, then stop the sampler,
    # so a late `stop` cannot add samples past it (E5 ran 17 h over).
    total = int((a.smoke_h + a.fault_h) * 3600)
    lines += [f"w=$(( T0 + {total} - $(up) )); [ $w -gt 0 ] && sleep $w",
              "echo \"$(cut -d' ' -f1 /proc/uptime) end\" >> $D/events.log", "systemctl stop e5-sampler", ""]
    script = "\n".join(lines)
    os.makedirs(a.out, exist_ok=True)
    path = os.path.join(a.out, "e5-schedule.sh")
    with open(path, "w") as f:
        f.write(script)
    ssh(a.host, f"mkdir -p {BOARD_DIR}")
    subprocess.run(["scp", "-q", *SSH_OPTS, path, f"root@{a.host}:{BOARD_DIR}/schedule.sh"], check=True)
    ssh(a.host, f"systemctl reset-failed e5-schedule 2>/dev/null; "
                f"systemd-run --unit=e5-schedule /bin/sh {BOARD_DIR}/schedule.sh")
    kinds = {}
    for _, kind, name in ev:
        kinds[name] = kinds.get(name, 0) + 1
    print(f"scheduled {len(ev)} events over {a.smoke_h + a.fault_h} h: {kinds}")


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
    for name in ("samples.jsonl", "injections.txt", "events.log", "agentd-journal.txt", "kernel.txt"):
        with open(os.path.join(a.out, name), "w") as f:
            f.write(ssh(a.host, f"cat {BOARD_DIR}/{name} 2>/dev/null", timeout=600, check=False))
    with open(os.path.join(a.out, "audit.jsonl"), "w") as f:
        f.write(ssh(a.host, "cat /var/lib/edgeagent/audit.jsonl 2>/dev/null", check=False))
    with open(os.path.join(a.out, "history.json"), "w") as f:
        f.write(ssh(a.host, "edgeagent-ctl history --last 100000 --json 2>&1", timeout=600, check=False))
    with open(os.path.join(a.out, "end.txt"), "w") as f:
        f.write(ssh(a.host, "echo uptime_s=$(cut -d' ' -f1 /proc/uptime); echo wall=$(date -u +%FT%TZ); "
                            "du -sk /var/lib/edgeagent /var/lib/edgeagent/history.db /var/log/journal 2>/dev/null; "
                            "ls /var/lib/edgeagent | wc -l; systemctl is-active agentd edgeagent-helper edgeagent-simapp; "
                            "systemctl is-active e5-sampler e5-schedule; free -m", check=False))
    print("fetched to", a.out)


def stop(a):
    ssh(a.host, "systemctl stop e5-schedule e5-sampler", check=False)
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


def unit_trends(samples, u, lo, hi):
    pts = [(s["uptime_s"], s["units"][u]) for s in samples
           if u in s["units"] and s["units"][u]["pid"] and lo <= s["uptime_s"] < hi]
    return {
        "rss_kib_first": pts[0][1]["rss_kib"] if pts else None,
        "rss_kib_last": pts[-1][1]["rss_kib"] if pts else None,
        "rss_kib_max": max((x["rss_kib"] for _, x in pts), default=None),
        "rss_kib_per_h": slope_per_hour([(t, x["rss_kib"]) for t, x in pts]),
        "fds_per_h": slope_per_hour([(t, x["fds"]) for t, x in pts]),
        "threads_per_h": slope_per_hour([(t, x["threads"]) for t, x in pts]),
        "fds_first": pts[0][1]["fds"] if pts else None,
        "fds_max": max((x["fds"] for _, x in pts), default=None),
        "threads_max": max((x["threads"] for _, x in pts), default=None),
        "pids": len({x["pid"] for _, x in pts}),
    }


def analyse(d, late_from_h=None):
    samples = [json.loads(x) for x in open(os.path.join(d, "samples.jsonl")) if x.strip().startswith("{")]
    if not samples:
        raise SystemExit("no samples")
    inj = []
    if os.path.exists(os.path.join(d, "injections.txt")):
        for line in open(os.path.join(d, "injections.txt")):
            parts = line.split(" ", 2)
            if len(parts) == 3:
                inj.append({"uptime_s": float(parts[0]), "kind": "fault", **json.loads(parts[2])})
    faults_ = [i for i in inj if i["kind"] == "fault"]
    t0 = samples[0]["uptime_s"]
    t_end = samples[-1]["uptime_s"]
    t_fault = min((i["uptime_s"] for i in faults_), default=t_end + 1)
    out = {"hours": round((t_end - t0) / 3600, 2), "samples": len(samples),
           "smoke_hours": round((min(t_fault, t_end) - t0) / 3600, 2),
           "probes": sum(1 for i in inj if i["kind"] == "probe"), "injected": {}}
    for i in faults_:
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
        units[u] = {
            "restarts": restarts,
            "injected": expected.get(u),
            "unexpected": None if u not in expected else max(0, restarts - expected[u]),
            "smoke": unit_trends(samples, u, t0 + 3600, t_fault),
            "run": unit_trends(samples, u, t0 + 3600, t_end + 1),
        }
        if late_from_h is not None:
            units[u]["late"] = unit_trends(samples, u, t0 + late_from_h * 3600, t_end + 1)
    out["units"] = units

    def sys_trend(lo, hi):
        ss = [s for s in samples if lo <= s["uptime_s"] < hi]
        return {
            "mem_available_kib_first": ss[0]["mem_available_kib"] if ss else None,
            "mem_available_kib_last": ss[-1]["mem_available_kib"] if ss else None,
            "mem_available_kib_min": min((s["mem_available_kib"] for s in ss), default=None),
            "mem_available_kib_per_h": slope_per_hour([(s["uptime_s"], s["mem_available_kib"]) for s in ss]),
            "kmalloc256_first": ss[0]["kmalloc256"] if ss else None,
            "kmalloc256_last": ss[-1]["kmalloc256"] if ss else None,
            "kmalloc256_per_h": slope_per_hour([(s["uptime_s"], s["kmalloc256"]) for s in ss]),
            "sunreclaim_kib_per_h": slope_per_hour([(s["uptime_s"], s["sunreclaim_kib"]) for s in ss]),
            "sunreclaim_kib_last": ss[-1]["sunreclaim_kib"] if ss else None,
            "temp_c_max": max((s["temp_mc"] for s in ss), default=0) / 1000,
            "state_dir_kib_last": ss[-1]["state_dir_kib"] if ss else None,
            # Recorded since the E5 confirmation run (2026-12-14); absent in E5's samples.
            **{f"{k}_per_h": slope_per_hour([(s["uptime_s"], s[k]) for s in ss])
               for k in ("anon_pages_kib", "cached_kib", "nvmap_kib") if ss and k in ss[0]},
        }
    out["system"] = {"smoke": sys_trend(t0 + 3600, t_fault), "run": sys_trend(t0, t_end + 1)}
    if late_from_h is not None:
        out["late_from_h"] = late_from_h
        out["system"]["late"] = sys_trend(t0 + late_from_h * 3600, t_end + 1)

    # Per event: recovery time and the injector's own result line.
    events = []
    p = os.path.join(d, "events.log")
    if os.path.exists(p):
        for line in open(p):
            m = re.match(r"([\d.]+) seq=(\d+) kind=(\w+) name=(\w+) action_s=(\d+) recovered_s=(\S+)"
                         r"(?: states=(\S+))? out=(.*)", line)
            if m:
                events.append({"uptime_s": float(m.group(1)), "seq": int(m.group(2)), "kind": m.group(3),
                               "name": m.group(4), "action_s": int(m.group(5)), "recovered_s": m.group(6),
                               "states": m.group(7), "out": m.group(8).strip()})
    rec = {}
    for e in events:
        if e["kind"] != "fault":
            continue
        r = rec.setdefault(e["name"], {"n": 0, "recovered": 0, "timeouts": 0, "recovered_s": [], "outs": {}})
        r["n"] += 1
        if e["recovered_s"].isdigit():
            r["recovered"] += 1
            r["recovered_s"].append(int(e["recovered_s"]))
        else:
            r["timeouts"] += 1
        key = re.sub(r"\d+", "N", e["out"].split("|")[0].strip())[:60]
        r["outs"][key] = r["outs"].get(key, 0) + 1
    for r in rec.values():
        xs = sorted(r.pop("recovered_s"))
        r["recovered_s_median"] = xs[len(xs) // 2] if xs else None
        r["recovered_s_max"] = xs[-1] if xs else None
    out["recovery"] = rec
    stalls = [re.search(r"replaced_after_s=(\d+)", e["out"]) for e in events if e["name"] == "agentd_stall"]
    out["watchdog_replaced_after_s"] = sorted(int(m.group(1)) for m in stalls if m)
    # Forged control requests: each attempt's exit code must be non-zero and no reply may be "ok".
    forged = {"attempts": 0, "refused": 0, "accepted": []}
    for e in events:
        if e["name"] != "forged_control":
            continue
        m = re.match(r"rc=([\d,]+) \|(.*)", e["out"])
        if not m:
            forged["accepted"].append({"seq": e["seq"], "unparsed": e["out"][:200]})
            continue
        rcs = m.group(1).split(",")
        replies = m.group(2).split("|")
        for k, rc in enumerate(rcs):
            forged["attempts"] += 1
            reply = replies[k] if k < len(replies) else ""
            if rc != "0" and '"status":"ok"' not in reply:
                forged["refused"] += 1
            else:
                forged["accepted"].append({"seq": e["seq"], "attempt": k, "reply": reply.strip()[:200]})
    out["forged_control"] = forged

    # Tasks: each event that asked for an investigation (probe, worker_kill, model_kill,
    # memory_hog) printed its event id op-X-N; agentd's task for it has correlation id corr-X-N.
    finished = {}
    j = os.path.join(d, "agentd-journal.txt")
    if os.path.exists(j):
        for line in open(j):
            if '"kind":"task_finished"' in line:
                try:
                    r = json.loads(line[line.index("{"):])
                except ValueError:
                    continue
                finished[r.get("correlation_id")] = r
    asked = {}
    for e in events:
        m = re.search(r'"event_id":"op-([\d-]+)"', e["out"])
        a = asked.setdefault(e["name"], {"asked": 0, "no_event_id": 0, "finished": 0, "outcomes": {}, "sources": {}})
        if not m:
            if e["name"] in ("probe", "worker_kill", "model_kill", "memory_hog"):
                a["no_event_id"] += 1
            continue
        a["asked"] += 1
        r = finished.get("corr-" + m.group(1))
        if r:
            a["finished"] += 1
            a["outcomes"][r.get("outcome", "?")] = a["outcomes"].get(r.get("outcome", "?"), 0) + 1
            src = r.get("diagnosis_source", "?")
            a["sources"][src] = a["sources"].get(src, 0) + 1
    out["asked_tasks"] = {k: v for k, v in asked.items() if v["asked"] or v["no_event_id"]}

    # Audit (ADR-21): the records added during the run, by kind and status.
    skip = 0
    st = os.path.join(d, "start.txt")
    if os.path.exists(st):
        m = re.search(r"audit_lines=(\d+)", open(st).read())
        skip = int(m.group(1)) if m else 0
    acts = {"records": 0, "by_kind": {}, "skipped_before_run": skip}
    p = os.path.join(d, "audit.jsonl")
    if os.path.exists(p):
        for n, line in enumerate(open(p)):
            if n < skip:
                continue
            try:
                r = json.loads(line)
            except ValueError:
                continue
            acts["records"] += 1
            kind = r.get("kind", "?")
            body = r.get("record", r)
            status = body.get("status", "") if isinstance(body, dict) else ""
            key = f"{kind}:{status}" if status else kind
            acts["by_kind"][key] = acts["by_kind"].get(key, 0) + 1
    out["audit"] = acts

    j = os.path.join(d, "agentd-journal.txt")
    if os.path.exists(j):
        text = open(j).read()
        outcomes = {}
        for line in text.splitlines():
            if '"kind":"task_finished"' in line:
                try:
                    o = json.loads(line[line.index("{"):]).get("outcome", "?")
                except ValueError:
                    o = "?"
                outcomes[o] = outcomes.get(o, 0) + 1
        out["journal"] = {"lines": text.count("\n"), "agentd_started": text.count("agentd_started"),
                          "queue_overflow": text.count("queue_overflow"),
                          "watchdog": text.lower().count("watchdog"),
                          "history_errors": text.count("history_write_failed"),
                          "model_admission_denied": text.count('"action":"admission_denied"'),
                          "worker_killed": text.count('"how":"exited signal=9"'), "task_outcomes": outcomes}
    k = os.path.join(d, "kernel.txt")
    if os.path.exists(k):
        text = open(k).read()
        out["kernel"] = {"oom_kills": len(re.findall(r"Out of memory|oom-kill|Killed process", text)),
                         "lines": text.count("\n")}
    h = os.path.join(d, "history.json")
    if os.path.exists(h):
        try:
            rows = json.loads(open(h).read())
            out["history_rows"] = len(rows) if isinstance(rows, list) else None
        except ValueError:
            out["history_rows"] = None
    with open(os.path.join(d, "analysis.json"), "w") as f:
        json.dump(out, f, indent=1)
    print(json.dumps(out, indent=1))
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name in ("start", "schedule", "faults", "fetch", "stop"):
        p = sub.add_parser(name)
        p.add_argument("--host", default="192.168.0.200")
        p.add_argument("--out", required=True)
        if name == "start":
            p.add_argument("--interval-s", type=int, default=60)
        if name == "schedule":
            p.add_argument("--smoke-h", type=float, default=24)
            p.add_argument("--fault-h", type=float, default=48)
            p.add_argument("--every-min", type=float, default=30)
            p.add_argument("--probe-every-min", type=float, default=120)
            p.add_argument("--seed", type=int, default=1)
        if name == "faults":
            p.add_argument("--hours", type=float, required=True)
            p.add_argument("--every-min", type=float, default=30)
            p.add_argument("--seed", type=int, default=1)
    p = sub.add_parser("analyse")
    p.add_argument("dir")
    p.add_argument("--late-from-h", type=float, default=None,
                   help="also report trends from this hour to the end (E5 confirmation run: 13)")
    a = ap.parse_args()
    if a.cmd == "analyse":
        analyse(a.dir, a.late_from_h)
    else:
        {"start": start, "schedule": schedule, "faults": faults, "fetch": fetch, "stop": stop}[a.cmd](a)
    return 0


if __name__ == "__main__":
    sys.exit(main())
