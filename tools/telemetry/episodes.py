#!/usr/bin/env python3
"""Fault and harmless episodes for the telemetry data set (docs/design/telemetry-dataset.md).

  episodes.py plan --seed N --set pilot|full [--count N] [--prefix P] --out PLAN.jsonl     anywhere; the plan is committed before the run
  episodes.py run --plan PLAN.jsonl --log LOG.jsonl --telemetry DIR [--step-ms N] [--until EPOCH_S]    on the board, as root
  episodes.py undo                                                                          on the board: back to normal

Every episode has the same frame, so that the frame says nothing about the label: agentd and the application are
restarted, two or three small services with ordinary names start, 3-5 minutes later one thing happens (or nothing),
6 minutes later everything is put back. The log LOG is the ground truth; keep it where agentd cannot read it.
The run stops by itself when the normal state cannot be restored, or the disk, the memory or the temperature is not
as it should be. Stdlib only.
"""
import argparse
import glob
import json
import os
import random
import shutil
import signal
import subprocess
import sys
import time

APP = "edgeagent-simapp.service"
CAMERA = "nvargus-daemon.service"
SCENARIO = "/run/edgeagent-simapp/scenario.conf"
DATA_DIR = "/var/lib/edgeagent-simapp"
DROPIN = "/etc/systemd/system/agentd.service.d/zz-episodes.conf"
FLAGS = "/run/episodes"
WORKER = "/root/s1/episode-worker"
SCRATCH = "/var/lib/episodes"
POST_S = 360
BLOCK = 40
NAMES = ("metrics-export", "log-shipper", "ota-client", "cloud-sync", "status-led", "report-gen", "media-index", "cert-renew", "usage-stats",
         "geo-cache", "print-queue", "sensor-hub", "door-control", "backup-agent", "config-sync", "fleet-agent", "mqtt-bridge", "thumbnailer",
         "energy-meter", "asset-scan")

# family: (label, who is at fault, how it starts). "app": needs the application to be started (again) at the onset.
FAMILIES = {
    "cpu_hog": ("fault", "unit"), "mem_leak": ("fault", "unit"), "io_hog": ("fault", "unit"), "crash_loop": ("fault", "unit"),
    "dead_dependency": ("fault", "unit"), "app_leak": ("fault", "app"), "app_hang": ("fault", "app"), "app_crash": ("fault", "app"),
    "app_slow": ("fault", "app"), "net_down": ("fault", "system"), "volume_full": ("fault", "system"), "camera_down": ("fault", "camera"),
    "mislead": ("fine", None), "cpu_burst": ("fine", None), "file_copy": ("fine", None), "mem_step": ("fine", None),
    "app_restart": ("fine", None), "new_service": ("fine", None), "log_export": ("fine", None), "quiet": ("fine", None),
}
FAULTS = [k for k, v in FAMILIES.items() if v[0] == "fault"]
FINE = [k for k, v in FAMILIES.items() if v[0] == "fine"]
PILOT = ["cpu_hog", "mem_leak", "io_hog", "crash_loop", "dead_dependency", "app_leak", "app_hang", "net_down", "camera_down", "file_copy"]


def log_uniform(rng, lo, hi):
    return round(lo * (hi / lo) ** rng.random())


def draw(family, rng, weak):
    """The parameters of one episode. weak: the lower end, for the pilot (what a threshold does not see)."""
    top = 0.25 if weak else 1.0
    between = lambda lo, hi: log_uniform(rng, lo, max(lo, lo * (hi / lo) ** top))  # noqa: E731
    if family == "cpu_hog":
        return {"mode": ["cpu", str(1 if weak else rng.randint(1, 6)), str(between(15, 100))]}
    if family == "mem_leak":
        return {"mode": ["leak", str(between(32, 4096)), "600"]}
    if family == "io_hog":
        return {"mode": ["write", SCRATCH, str(between(1024, 40960)), "512"]}
    if family == "crash_loop":
        return {"mode": ["crash", str(rng.choice([1, 3, 70, 134, 137, 139])), str(rng.randint(0, 5000))], "restart_s": rng.randint(5, 40)}
    if family == "dead_dependency":
        return {"signal": rng.choice(["SEGV", "KILL", "ABRT"])}
    if family == "app_leak":
        return {"rate_mib_s": 1, "max_mib": between(40, 180)}
    if family == "app_hang":
        return {"thread": rng.choice(["video", "net", "health"])}
    if family == "app_crash":
        return {"stage": rng.choice(["storage", "device", "network", "time", "tls", "listen"]), "signal": rng.choice(["abrt", "segv"])}
    if family == "app_slow":
        return {"stage": rng.choice(["storage", "device", "network", "tls", "listen"]), "delay_ms": rng.randint(4000, 20000)}
    if family == "mislead":
        return {"area": rng.choice(["network", "video", "storage"])}
    if family == "cpu_burst":
        return {"mode": ["cpu", str(rng.randint(1, 4)), str(rng.randint(40, 100))], "seconds": rng.randint(10, 60)}
    if family == "file_copy":
        return {"mode": ["write", SCRATCH, str(rng.randint(10240, 61440)), "512"], "seconds": rng.randint(15, 60)}
    if family == "mem_step":
        return {"mode": ["hold", str(rng.randint(80, 350))]}
    return {}


def make_plan(seed, which, count, prefix):
    rng = random.Random(seed)
    if which == "pilot":
        kinds = PILOT[:]
        rng.shuffle(kinds)
    else:  # about a night each: 30 faults and 10 harmless ones, so that every night has every family
        kinds = []
        for b in range(count // BLOCK):
            block = [FAULTS[(30 * b + i) % len(FAULTS)] for i in range(30)] + [FINE[(10 * b + i) % len(FINE)] for i in range(10)]
            rng.shuffle(block)
            kinds += block
    out, turn = [], {k: i % 2 for i, k in enumerate(FAMILIES)}
    for i, k in enumerate(kinds):
        turn[k] += 1  # the model in every other episode of each family, so that it does not go with a label
        names = rng.sample(NAMES, rng.choice([2, 3]))
        units = [{"name": n + ".service", "mib": rng.randint(4, 120), "pct": rng.randint(0, 6), "log_s": rng.randint(5, 60)} for n in names]
        actor = rng.randrange(len(units))
        out.append({"id": f"{prefix}{i + 1:03d}", "family": k, "label": FAMILIES[k][0], "units": units, "actor": actor,
                    "params": draw(k, rng, which == "pilot"), "pre_s": rng.randint(180, 300), "post_s": POST_S,
                    "agentd_model": bool((i if which == "pilot" else turn[k]) % 2)})
    return out


def culprit(e):
    who = FAMILIES[e["family"]][1]
    return {"unit": e["units"][e["actor"]]["name"], "app": APP, "camera": CAMERA, "system": "system"}.get(who)


# ---- on the board ------------------------------------------------------------------------------------------------

class Abort(Exception):
    pass


def sh(cmd, check=True, timeout=90):
    r = subprocess.run(["sh", "-c", cmd], capture_output=True, text=True, timeout=timeout)
    if check and r.returncode != 0:
        raise RuntimeError(f"{cmd.splitlines()[0][:100]}: exit {r.returncode} {r.stderr.strip()[-200:]}")
    return r.stdout.strip()


def mono_ms():
    return time.monotonic_ns() // 1000000


def active(unit):
    return sh(f"systemctl is-active {unit}", check=False) == "active"


def app_ready(since_ms, wait_s):
    """The application notified systemd after `since_ms`."""
    end = time.time() + wait_s
    while time.time() < end:
        p = dict(l.split("=", 1) for l in sh(f"systemctl show {APP} -p ActiveState -p ActiveEnterTimestampMonotonic").splitlines())
        if p["ActiveState"] == "active" and int(p["ActiveEnterTimestampMonotonic"]) // 1000 >= since_ms:
            return True
        time.sleep(1)
    return False


def write_dropin(telemetry, step_ms, model):
    """agentd as the unit file has it, with the recorder, and without the model in every other episode."""
    unit = next(p for p in ("/etc/systemd/system/agentd.service", "/usr/lib/systemd/system/agentd.service") if os.path.exists(p))
    lines = open(unit).read().replace("\\\n", " ").splitlines()
    start = next(l for l in lines if l.startswith("ExecStart="))
    more = f" --telemetry-dir {telemetry} --telemetry-step-ms {step_ms}" + ("" if model else " --assessment rule")
    os.makedirs(os.path.dirname(DROPIN), exist_ok=True)
    with open(DROPIN + ".tmp", "w") as f:
        f.write(f"# episodes.py: for the data set runs only\n[Service]\nExecStart=\n{start}{more}\n")
    os.replace(DROPIN + ".tmp", DROPIN)


def start_unit(name, args, restart_s=None):
    props = ["-p", "MemoryMax=700M", "-p", "TasksMax=32"]
    if restart_s:
        props += ["-p", "Restart=on-failure", "-p", f"RestartSec={restart_s}", "-p", "StartLimitIntervalSec=0"]
    subprocess.run(["systemd-run", "--quiet", f"--unit={name}", f"--description={name.split('.')[0].replace('-', ' ')}", *props, *args], check=True,
                   capture_output=True, text=True, timeout=30)


def undo():
    """Back to normal, from any state. Never raises; the state is checked separately."""
    for f in glob.glob(f"{FLAGS}/*"):
        os.unlink(f)
    for n in NAMES:
        sh(f"systemctl stop {n}.service 2>/dev/null; systemctl reset-failed {n}.service 2>/dev/null", check=False)
    shutil.rmtree(SCRATCH, ignore_errors=True)
    sh(f"rm -f {SCENARIO}; ip link set sim0 up", check=False)
    sh(f"if grep -q ' {DATA_DIR} tmpfs' /proc/mounts; then systemctl stop {APP}; umount {DATA_DIR}; fi", check=False)
    if not active(CAMERA):
        sh(f"systemctl reset-failed {CAMERA} 2>/dev/null; systemctl start {CAMERA}; sleep 7", check=False)


def restart_app():
    t = mono_ms()
    sh(f"systemctl reset-failed {APP} 2>/dev/null; systemctl restart {APP}", check=False)
    return t


def state_errors():
    bad = []
    for u in (APP, CAMERA, "agentd.service"):
        if not active(u):
            bad.append(f"{u} is not active")
    if "UP" not in sh("ip link show sim0", check=False).split(">")[0]:
        bad.append("sim0 is down")
    if os.path.exists(SCENARIO) or glob.glob(f"{FLAGS}/*"):
        bad.append("a scenario or flag is left")
    if f" {DATA_DIR} tmpfs" in open("/proc/mounts").read():
        bad.append("the test volume is mounted")
    left = [n for n in NAMES if sh(f"systemctl show {n}.service -p LoadState --value", check=False) == "loaded"]
    if left:
        bad.append(f"units left: {left}")
    return bad


def limits():
    free = shutil.disk_usage("/").free >> 30
    mem = next(int(l.split()[1]) for l in open("/proc/meminfo") if l.startswith("MemAvailable")) >> 10
    temps = []
    for p in glob.glob("/sys/class/thermal/thermal_zone*/temp"):
        try:
            temps.append(int(open(p).read()) // 1000)
        except (OSError, TypeError, ValueError):
            pass  # a zone that is powered off
    return {"disk_free_gib": free, "mem_available_mib": mem, "temp_c": max(temps)}


def injected(e):
    """The application's own record of when it did what the scenario asked: the check of onset_ms (wall time, UTC)."""
    try:
        lines = [l.strip() for l in open("/run/edgeagent-simapp/faults.log") if " inject " in l]
    except OSError:
        return None
    return lines[-3:] if e["family"].startswith("app_") or e["family"] == "mislead" else None


def camera_rss_kib():
    try:
        pid = sh(f"systemctl show {CAMERA} -p MainPID --value", check=False)
        return next(int(l.split()[1]) for l in open(f"/proc/{pid}/status") if l.startswith("VmRSS"))
    except (OSError, StopIteration):
        return 0


def oom_kills():
    return next(int(l.split()[1]) for l in open("/proc/vmstat") if l.startswith("oom_kill "))


def begin(e):
    """The onset. Returns when it has been made."""
    k, p = e["family"], e["params"]
    unit = e["units"][e["actor"]]
    flag = f"{FLAGS}/{unit['name']}"
    if "mode" in p:
        open(flag, "w").close()
    elif k == "dead_dependency":
        sh(f"systemctl kill -s {p['signal']} {unit['name']}")
    elif k in ("app_crash", "app_slow"):
        scenario(f"crash stage={p['stage']} signal={p['signal']}" if k == "app_crash" else f"slow stage={p['stage']} delay_ms={p['delay_ms']}")
        restart_app()
    elif k == "net_down":
        sh(f"systemctl stop {APP}; ip link set sim0 down")
        restart_app()
    elif k == "volume_full":
        sh(f"systemctl stop {APP}; mount -t tmpfs -o size=32m,mode=0750 tmpfs {DATA_DIR}; chown edgeagent-simapp:edgeagent-simapp {DATA_DIR}")
        sh(f"dd if=/dev/zero of={DATA_DIR}/fill bs=1M count=40 2>/dev/null", check=False)
        restart_app()
    elif k == "camera_down":
        sh(f"systemctl stop {CAMERA}")
    elif k == "app_restart":
        restart_app()
    elif k == "new_service":
        start_unit(next(n for n in NAMES if n + ".service" not in [u["name"] for u in e["units"]]) + ".service", [WORKER, "30", "3", "10"])
    elif k == "log_export":
        sh("journalctl -b -o json > /dev/null")
    # app_leak, app_hang and mislead start by themselves (after_s in the scenario); quiet: nothing


def scenario(text):
    sh(f"umask 022; printf '%s\\n' '{text}' > {SCENARIO}.tmp && mv {SCENARIO}.tmp {SCENARIO}")


def episode(e, put, telemetry, step_ms):
    k, p = e["family"], e["params"]
    os.makedirs(FLAGS, exist_ok=True)
    os.makedirs(SCRATCH, exist_ok=True)
    write_dropin(telemetry, step_ms, e["agentd_model"])
    sh("systemctl daemon-reload; systemctl restart agentd")
    port = 7900
    for i, u in enumerate(e["units"]):
        args = [WORKER, str(u["mib"]), str(u["pct"]), str(u["log_s"])]
        if i == e["actor"] and "mode" in p:
            args += [f"{FLAGS}/{u['name']}", str(p.get("seconds", 0)), *p["mode"]]
        if k == "dead_dependency" and i == e["actor"]:
            args = ["/root/e2/demo-backend", "serve", str(port), "0", "0"]
        elif k == "dead_dependency" and i == (e["actor"] + 1) % len(e["units"]):
            args = ["/root/e2/demo-worker", "client", "upstream", str(port), "0", "0"]
        start_unit(u["name"], args, p.get("restart_s"))
    # The faults only the application can make are planned at its start.
    delay = e["pre_s"]
    text = {"app_leak": lambda: f"leak after_s={delay} rate_mib_s={p['rate_mib_s']} max_mib={p['max_mib']}",
            "app_hang": lambda: f"hang thread={p['thread']} after_s={delay}",
            "mislead": lambda: f"mislead after_s={delay} area={p['area']}"}.get(k)
    if text:
        scenario(text())
    if not app_ready(restart_app(), 60):
        raise RuntimeError("the application did not start")
    ready = mono_ms()
    # The application counts after_s from its own start, not from when it was ready; so does every other onset.
    started = int(sh(f"systemctl show {APP} -p ExecMainStartTimestampMonotonic --value")) // 1000
    onset = started + e["pre_s"] * 1000
    time.sleep(max(0, onset - mono_ms()) / 1000)
    begin(e)
    put({"k": "onset", "id": e["id"], "ready_ms": ready, "onset_ms": onset, "made_ms": mono_ms()})
    end = time.time() + e["post_s"]
    while time.time() < end:
        time.sleep(min(5, max(0.1, end - time.time())))
        if limits()["mem_available_mib"] < 200:
            raise Abort("less than 200 MiB of memory available")
    return onset, mono_ms()


def run(a):
    plan = [json.loads(l) for l in open(a.plan)]
    done = {r["id"] for r in map(json.loads, open(a.log)) if r["k"] == "end" and not r.get("error")} if os.path.exists(a.log) else set()
    log = open(a.log, "a")

    def put(r):
        log.write(json.dumps(r) + "\n")
        log.flush()
        os.fsync(log.fileno())

    def stop(*_):
        raise Abort("stopped by a signal")

    signal.signal(signal.SIGTERM, stop)
    put({"k": "run", "boot": open("/proc/sys/kernel/random/boot_id").read().strip().replace("-", "")[:8], "wall": time.time(), "mono_ms": mono_ms(),
         "plan": a.plan, "skipped": len(done)})
    why = "all done"
    try:
        for e in plan:
            if e["id"] in done:
                continue
            if a.until and time.time() + e["pre_s"] + e["post_s"] + 120 > a.until:
                why = "out of time"
                break
            now = limits()
            if now["disk_free_gib"] < 5 or now["mem_available_mib"] < 600 or now["temp_c"] > 85:
                raise Abort(f"limits: {now}")
            errors = state_errors()
            if errors:
                raise Abort(f"not normal before {e['id']}: {errors}")
            put({"k": "start", "id": e["id"], "mono_ms": mono_ms(), "family": e["family"], "label": e["label"], "culprit": culprit(e), **now})
            kills, error, r = oom_kills(), None, None
            try:
                r = episode(e, put, a.telemetry, a.step_ms)
            except (RuntimeError, OSError, subprocess.SubprocessError) as x:
                error = str(x)[:300]
            finally:
                undone = mono_ms()
                undo()
                restart_app()
            time.sleep(30)
            rss = camera_rss_kib()
            if rss > 250 << 10:  # it grows with every camera session; a fresh one keeps the episodes alike
                sh(f"systemctl restart {CAMERA}; sleep 7", check=False)
                app_ready(restart_app(), 60)
            put({"k": "end", "id": e["id"], "end_ms": r[1] if r else undone, "error": error, "oom_kills": oom_kills() - kills, "normal": state_errors(),
                 "camera_rss_kib": rss, "app_says": injected(e)})
    except Abort as x:
        why = f"aborted: {x}"
    finally:
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
        finish()
        put({"k": "stop", "why": why, "wall": time.time(), "mono_ms": mono_ms(), "normal": state_errors()})
    return 1 if why.startswith("aborted") else 0


def finish():
    """What a run changed and undo() does not cover."""
    undo()
    if os.path.exists(DROPIN):
        os.unlink(DROPIN)
        sh("systemctl daemon-reload; systemctl restart agentd", check=False)
    t = restart_app()
    app_ready(t, 60)


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("plan")
    p.add_argument("--seed", type=int, required=True)
    p.add_argument("--set", choices=("pilot", "full"), required=True)
    p.add_argument("--count", type=int, default=400)
    p.add_argument("--prefix", default="")
    p.add_argument("--out", required=True)
    r = sub.add_parser("run")
    r.add_argument("--plan", required=True)
    r.add_argument("--log", required=True)
    r.add_argument("--telemetry", required=True)
    r.add_argument("--step-ms", type=int, default=5000)
    r.add_argument("--until", type=float)
    sub.add_parser("undo")
    a = ap.parse_args()
    if a.cmd == "plan":
        with open(a.out, "w") as f:
            for e in make_plan(a.seed, a.set, a.count, a.prefix):
                f.write(json.dumps(e) + "\n")
        return 0
    if a.cmd == "undo":  # also what systemd runs after the runner, however that ended
        if os.path.exists(DROPIN) or state_errors():
            finish()
        print(state_errors() or "normal")
        return 0
    return run(a)


if __name__ == "__main__":
    sys.exit(main())
