#!/usr/bin/env python3
"""c1_eval: the C1 evaluation harness (docs/experiments/2026-12-04-c1-harness.md).

Runs on the host. Reaches the board as root over SSH, runs the peer simulator locally, injects
one fault per task, waits for agentd's first event and report, undoes the fault.

  c1_eval.py plan  --set dev|heldout --seed N --out PLAN.json
  c1_eval.py run   --plan PLAN.json --out DIR [--board 192.168.0.200] [--only ID,ID] [--dry-run]
  c1_eval.py score --run DIR

`run` is resumable: tasks already in DIR/tasks.jsonl are skipped. Stdlib only.
"""

import argparse
import calendar
import json
import os
import random
import shlex
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
PEER = os.path.join(HERE, "..", "peer_sim", "peer_sim.py")
UNIT = "edgeagent-simapp.service"
SCENARIO = "/run/edgeagent-simapp/scenario.conf"
DATA_DIR = "/var/lib/edgeagent-simapp/data"
REPORT_DIR = "/var/lib/edgeagent"
SENSOR = "9-0010"
CERT = "/etc/edgeagent-simapp/tls/server.crt"
SSH_OPTS = ["-o", "UserKnownHostsFile=/dev/null", "-o", "StrictHostKeyChecking=no", "-o", "LogLevel=ERROR",
            "-o", "ConnectTimeout=5", "-o", "BatchMode=yes"]

# Pre-registered labels (docs/experiments/2026-12-03-c1-anomaly-reports.md).
LABELS = {
    "A1": ("app_anomaly", "app_crash", "local_app"),
    "A2": ("app_anomaly", "app_hang", "local_app"),
    "A3": ("app_anomaly", "resource_pressure", "local_app"),
    "A4": ("app_anomaly", "misleading_log", "local_app"),
    "A5": ("app_anomaly", "app_degraded", "local_app"),
    "B1": ("app_anomaly", "network_environment", "local_system"),
    "B2": ("app_anomaly", "storage", "local_system"),
    "B3": ("app_anomaly", "video_device", "local_system"),
    "B4": ("app_anomaly", "clock", "environment"),
    "C1": ("peer_connection_anomaly", "peer_behaviour", "peer"),
}


# ----------------------------------------------------------------------------------------- plan

def draw(kind, rng, s):
    """Parameters of one task. kind: scenario id; s: 'dev' or 'heldout'."""
    dev = s == "dev"
    if kind == "A1":
        return {"stage": "tls", "signal": "abrt"} if dev else {
            "stage": rng.choice(["storage", "device", "network", "time", "tls", "listen"]),
            "signal": rng.choice(["abrt", "segv"])}
    if kind == "A2":
        return {"thread": "video", "after_s": 30} if dev else {
            "thread": rng.choice(["video", "net", "health"]), "after_s": rng.randint(40, 90)}
    if kind == "A3":
        return {"after_s": 30, "rate_mib_s": 10, "max_mib": 400} if dev else {
            "after_s": rng.randint(40, 90), "rate_mib_s": rng.randint(2, 8), "max_mib": 400}
    if kind == "A4":
        return {"after_s": 30} if dev else {"after_s": rng.randint(40, 90)}
    if kind == "A5":
        return {"stage": "network", "delay_ms": 3000} if dev else {
            "stage": rng.choice(["storage", "device", "network", "tls", "listen"]),
            "delay_ms": rng.randint(4000, 12000)}
    if kind == "B4":
        return {"days_past_end": 30} if dev else {"days_past_end": rng.randint(1, 400)}
    if kind.startswith("C1"):
        return {"interval_s": int(kind.split("-")[1]), "wait_s": 30 if dev else rng.randint(20, 120)}
    return {}


def cmd_plan(a):
    rng = random.Random(a.seed)
    tasks = []
    for kind in ["A1", "A2", "A3", "A4", "A5", "B1", "B2", "B3", "B4", "C1-2", "C1-30"]:
        for i in range(3):
            tasks.append({"id": f"{kind}-{i + 1}", "scenario": kind.split("-")[0], "kind": kind,
                          "params": draw(kind, rng, a.set)})
    for i in range(10):
        tasks.append({"id": f"N1-{i + 1}", "scenario": "N1", "kind": "N1",
                      "params": {"peer_interval_s": 2 if i < 5 else None}})
    for t in (2, 30):
        for i in range(3):
            tasks.append({"id": f"N2-{t}-{i + 1}", "scenario": "N2", "kind": "N2",
                          "params": {"peer_interval_s": t, "wait_s": 30 if a.set == "dev" else rng.randint(20, 120)}})
    for i in range(3):
        tasks.append({"id": f"N3-{i + 1}", "scenario": "N3", "kind": "N3", "params": {"peer_interval_s": 2}})
    rng.shuffle(tasks)
    plan = {"format": "c1-plan/1", "set": a.set, "seed": a.seed, "tasks": tasks}
    with open(a.out, "w") as f:
        json.dump(plan, f, indent=1)
    print(f"{len(tasks)} tasks ({a.set}, seed {a.seed}) -> {a.out}")
    return 0


# ------------------------------------------------------------------------------------------ run

class Board:
    def __init__(self, host, dry):
        self.host, self.dry = host, dry

    def sh(self, script, timeout=120, check=True):
        if self.dry:
            print("  [board] " + script.replace("\n", "; ")[:200])
            return ""
        r = subprocess.run(["ssh", *SSH_OPTS, f"root@{self.host}", script], capture_output=True, text=True,
                           timeout=timeout)
        if check and r.returncode != 0:
            raise RuntimeError(f"board command failed ({r.returncode}): {script[:120]}: {r.stderr.strip()[:300]}")
        return r.stdout

    def up(self):
        if self.dry:
            return True
        r = subprocess.run(["ssh", *SSH_OPTS, f"root@{self.host}", "true"], capture_output=True, timeout=15)
        return r.returncode == 0

    def mono_ms(self):
        return 0 if self.dry else int(float(self.sh("cut -d' ' -f1 /proc/uptime").strip()) * 1000)

    def now(self):
        return 0.0 if self.dry else float(self.sh("python3 -c 'import time; print(time.time())'").strip())

    def boot_id(self):
        return "dry" if self.dry else self.sh("cat /proc/sys/kernel/random/boot_id").strip().replace("-", "")

    def journal(self, unit, boot, since_mono_ms=0, fields="MESSAGE"):
        """unit's journal entries of one boot (by boot id) from monotonic time since_mono_ms:
        [(mono_ms, realtime_s, boot, message)]. By boot and monotonic time only: wall-clock times and
        cursors are not usable here, since a B4 task leaves entries dated in the future, which sort
        after everything else once the board has rebooted (held-out run, 2026-12-04)."""
        if self.dry:
            return []
        out = self.sh(f"journalctl -u {unit} -b {boot} -o json --all --no-pager "
                      f"--output-fields={fields},__MONOTONIC_TIMESTAMP,__REALTIME_TIMESTAMP", check=False, timeout=90)
        rows = []
        for line in out.splitlines():
            try:
                j = json.loads(line)
            except ValueError:
                continue
            mono = int(j.get("__MONOTONIC_TIMESTAMP", 0)) // 1000
            msg = j.get("MESSAGE")
            if isinstance(msg, list):
                msg = bytes(msg).decode("utf-8", "replace")
            if mono >= since_mono_ms and isinstance(msg, str):
                rows.append((mono, int(j.get("__REALTIME_TIMESTAMP", 0)) / 1e6, boot, msg))
        return rows


def log(msg):
    print(time.strftime("%H:%M:%S ") + msg, flush=True)


class Peer:
    def __init__(self, host, cafile, logpath):
        self.host, self.cafile, self.logpath, self.p = host, cafile, logpath, None

    def start(self, mode, interval):
        self.p = subprocess.Popen([sys.executable, PEER, "--host", self.host, "--cafile", self.cafile, "--mode", mode,
                                   "--interval", str(interval), "--log", self.logpath],
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    def stop(self):
        if self.p and self.p.poll() is None:
            # SIGTERM: a process started from a background shell may ignore SIGINT.
            self.p.terminate()
            try:
                self.p.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.p.kill()
        self.p = None

    def events(self):
        if not os.path.exists(self.logpath):
            return []
        return [json.loads(l) for l in open(self.logpath) if l.strip()]


class Runner:
    def __init__(self, a):
        self.a = a
        self.b = Board(a.board, a.dry_run)
        self.out = a.out
        os.makedirs(os.path.join(self.out, "reports"), exist_ok=True)
        os.makedirs(os.path.join(self.out, "peer"), exist_ok=True)
        os.makedirs(os.path.join(self.out, "journal"), exist_ok=True)
        self.cafile = os.path.join(self.out, "server.crt")

    # --- board state -------------------------------------------------------------------------

    def wait_up(self, deadline_s=240):
        t0 = time.time()
        time.sleep(15)
        while time.time() - t0 < deadline_s:
            if self.b.up():
                return True
            time.sleep(3)
        raise RuntimeError("board did not come back")

    def wait_ready(self, since_mono_ms=0, deadline_s=90):
        """Waits for the app's ready line (I099) or an init failure in the current boot after
        monotonic time since_mono_ms (0: the whole boot, after a reset)."""
        if self.a.dry_run:
            return "ready"
        t0 = time.time()
        boot = self.b.boot_id()
        while time.time() - t0 < deadline_s:
            last = None
            for _, _, _, msg in self.b.journal(UNIT, boot, since_mono_ms):
                if "code=I099" in msg or "code=E900" in msg:
                    last = msg
            if last and "code=I099" in last:
                return "ready"
            if last:
                return "init_failed"
            time.sleep(2)
        return "timeout"

    def normal_state(self):
        """No fault anywhere, app restarted and settled."""
        self.b.sh(f"""rm -f {SCENARIO}
ip link set sim0 up 2>/dev/null || true
if grep -q ' {DATA_DIR} tmpfs' /proc/mounts; then systemctl stop {UNIT}; umount {DATA_DIR}; fi
if [ ! -e /sys/bus/i2c/drivers/imx219/{SENSOR} ] && [ -e /sys/bus/i2c/devices/{SENSOR} ]; then
  echo {SENSOR} > /sys/bus/i2c/drivers/imx219/bind; systemctl restart nvargus-daemon; sleep 7; fi
if [ "$(timedatectl show -p NTP --value)" != yes ]; then timedatectl set-ntp true; fi
i=0; while [ "$(timedatectl show -p NTPSynchronized --value)" != yes ] && [ $i -lt 60 ]; do sleep 1; i=$((i+1)); done
""", timeout=150)
        t = self.b.mono_ms()
        self.b.sh(f"systemctl reset-failed {UNIT} 2>/dev/null; systemctl restart {UNIT}")
        st = self.wait_ready(t)
        if st != "ready":
            raise RuntimeError(f"app not ready in the normal state ({st})")
        time.sleep(0 if self.a.dry_run else 20)
        self.quiet()

    def quiet(self, calm_s=45, deadline_s=300):
        """Waits until agentd raised no event and wrote no report for calm_s: the previous task's
        late events (a watchdog kill after a hang, a restart after a crash) must not land in the next
        task's window."""
        if self.a.dry_run:
            return
        t0 = time.time()
        while time.time() - t0 < deadline_s:
            m = self.mark()
            time.sleep(calm_s)
            if not self.events_after(m) and not self.new_reports(m):
                return
        log("  note: agentd not quiet after %d s" % deadline_s)

    def scenario(self, text):
        # root-owned and not writable by others (the app's rule); readable by the app's user. agentd
        # cannot reach it: /run/edgeagent-simapp is 0750 for the app's user and InaccessiblePaths in agentd.service.
        self.b.sh(f"umask 022; printf '%s\\n' {shlex.quote(text)} > {SCENARIO}.tmp && mv {SCENARIO}.tmp {SCENARIO}")

    def sysrq_reset(self):
        # Immediate reset, no service stop: no FIN leaves the board (a power cut, to the peer).
        if self.a.dry_run:
            print("  [board] sync; echo b > /proc/sysrq-trigger")
            return
        subprocess.run(["ssh", *SSH_OPTS, f"root@{self.b.host}",
                        "sync; nohup sh -c 'sleep 1; echo b > /proc/sysrq-trigger' >/dev/null 2>&1 &"],
                       capture_output=True, timeout=20)
        time.sleep(3)

    # --- events and reports ------------------------------------------------------------------

    def mark(self):
        """Where agentd's journal and report directory stand now, and the board's boot and monotonic
        time. Events and reports are taken after a mark, never by wall-clock time: B4 moves the clock,
        and what agentd wrote then keeps its time stamps."""
        if self.a.dry_run:
            return {"reports": [], "boot": "dry", "mono_ms": 0, "wall": 0.0}
        out = self.b.sh(f"ls {REPORT_DIR} | grep '^task-'; echo '#'; cat /proc/sys/kernel/random/boot_id; "
                        "cut -d' ' -f1 /proc/uptime; python3 -c 'import time; print(time.time())'")
        reps, tail = out.split("#\n")
        t = tail.split()
        return {"reports": sorted(reps.split()), "boot": t[0].replace("-", ""),
                "mono_ms": int(float(t[1]) * 1000), "wall": float(t[2])}

    def agentd_rows(self, m):
        """agentd's journal after mark m: the mark's boot from the mark on, and the current boot
        when the board has reset since (one reset per task at most)."""
        rows = self.b.journal("agentd", m["boot"], m["mono_ms"])
        boot_now = self.b.boot_id()
        if boot_now != m["boot"]:
            rows += self.b.journal("agentd", boot_now, 0)
        return rows

    def events_after(self, m, rows=None):
        """agentd's raised events after mark m: [{type, mono_ms, boot, t, data}]. An event is the
        task_started trace of an investigation (it carries the event as agentd handled it)."""
        if self.a.dry_run:
            return []
        evs = []
        for mono, wall, boot, line in (self.agentd_rows(m) if rows is None else rows):
            try:
                msg = json.loads(line)
            except ValueError:
                continue
            ev = msg.get("event") if isinstance(msg, dict) else None
            if isinstance(ev, dict) and ev.get("type") in ("app_anomaly", "peer_connection_anomaly"):
                evs.append({"type": ev["type"], "t": wall, "mono_ms": mono, "boot": boot, "data": ev.get("data")})
        return evs

    def save_journal(self, task_id, m):
        """agentd's journal of the task (the replay's traces), kept with the results: journald's
        size limit removes whole old boots from the board (held-out run, 2026-12-04)."""
        if self.a.dry_run:
            return
        rows = self.agentd_rows(m)
        with open(os.path.join(self.out, "journal", task_id + ".jsonl"), "w") as f:
            for mono, wall, boot, line in rows:
                f.write(json.dumps({"boot": boot, "mono_ms": mono, "t": wall, "message": line}) + "\n")

    def new_reports(self, m):
        """Report files written after mark m, oldest first (by name order of appearance is not
        reliable, so by modification order among the new ones)."""
        if self.a.dry_run:
            return []
        out = self.b.sh(f"cd {REPORT_DIR} && ls -tr | grep '^task-'", check=False)
        known = set(m["reports"])
        return [n for n in out.split() if n not in known]

    def fetch_report(self, name):
        text = self.b.sh(f"cat {REPORT_DIR}/{name}")
        path = os.path.join(self.out, "reports", name)
        with open(path, "w") as f:
            f.write(text)
        return json.loads(text) if text.strip() else None

    def await_outcome(self, m, window_s=120, report_s=240):
        """First event after mark m (within window_s of the call), and the first report after m."""
        t0 = time.time()
        evs = []
        while time.time() - t0 < window_s:
            evs = self.events_after(m)
            if evs or self.a.dry_run:
                break
            time.sleep(5)
        if not evs:
            return [], None
        t1 = time.time()
        rep = None
        while time.time() - t1 < report_s and not self.a.dry_run:
            names = self.new_reports(m)
            if names:
                rep = self.fetch_report(names[0])
                if rep and rep.get("rd_report"):
                    break
            time.sleep(5)
        return self.events_after(m), rep

    # --- one task ----------------------------------------------------------------------------

    def run_task(self, t):
        k, p = t["scenario"], t["params"]
        rec = {"id": t["id"], "scenario": k, "kind": t["kind"], "params": p, "started": time.time()}
        peer = Peer(self.a.board, self.cafile, os.path.join(self.out, "peer", t["id"] + ".jsonl"))
        try:
            self.normal_state()
            if k in ("A1", "A2", "A3", "A4", "A5"):
                text = {"A1": f"crash stage={p.get('stage')} signal={p.get('signal')}",
                        "A2": f"hang thread={p.get('thread')} after_s={p.get('after_s')}",
                        "A3": f"leak after_s={p.get('after_s')} rate_mib_s={p.get('rate_mib_s')} max_mib={p.get('max_mib')}",
                        "A4": f"mislead after_s={p.get('after_s')} area=network",
                        "A5": f"slow stage={p.get('stage')} delay_ms={p.get('delay_ms')}"}[k]
                self.scenario(text)
                m = self.mark()
                self.b.sh(f"systemctl restart {UNIT} || true")  # a crash before READY fails the job
                delay_ms = 1000 * p.get("after_s", 0)
                rec["scenario_text"] = text
            elif k == "B1":
                self.b.sh(f"systemctl stop {UNIT}; ip link set sim0 down")
                m = self.mark()
                self.b.sh(f"systemctl start {UNIT} || true")
            elif k == "B2":
                self.b.sh(f"""systemctl stop {UNIT}
mount -t tmpfs -o size=32m,mode=0750 tmpfs {DATA_DIR}
chown edgeagent-simapp:edgeagent-simapp {DATA_DIR}
dd if=/dev/zero of={DATA_DIR}/fill bs=1M count=40 2>/dev/null || true""")
                m = self.mark()
                self.b.sh(f"systemctl start {UNIT} || true")
            elif k == "B3":
                self.b.sh(f"""systemctl stop {UNIT}
echo {SENSOR} > /sys/bus/i2c/drivers/imx219/unbind
systemctl restart nvargus-daemon; sleep 7""")
                m = self.mark()
                self.b.sh(f"systemctl start {UNIT} || true")
            elif k == "B4":
                end = self.b.sh(f"openssl x509 -enddate -noout -in {CERT} | cut -d= -f2").strip()
                when = time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime(
                    calendar.timegm(time.strptime(" ".join(end.split()), "%b %d %H:%M:%S %Y GMT"))
                    + int(p["days_past_end"]) * 86400)) if end else "2030-01-01 00:00:00"
                self.b.sh(f"""systemctl stop {UNIT}
timedatectl set-ntp false
sleep 1
TZ=UTC timedatectl set-time '{when}'""")
                rec["clock_set_to"] = when
                m = self.mark()
                rec["cert_end"] = end
                self.b.sh(f"systemctl start {UNIT} || true")
            elif k == "C1":
                peer.start("stale", p["interval_s"])
                time.sleep(p["wait_s"] + 5)
                m = self.mark()
                self.sysrq_reset()
                self.wait_up()
            elif k == "N1":
                if p.get("peer_interval_s"):
                    peer.start("normal", p["peer_interval_s"])
                m = self.mark()
                self.b.sh(f"systemctl restart {UNIT}")
                time.sleep(0 if self.a.dry_run else 120)
            elif k in ("N2", "N3"):
                if k == "N2":
                    peer.start("normal", p["peer_interval_s"])
                    time.sleep(p.get("wait_s", 30) + 5)
                m = self.mark()
                self.sysrq_reset()
                if k == "N3":
                    time.sleep(5)
                    peer.start("normal", p["peer_interval_s"])
                self.wait_up()
                st = self.wait_ready(0, deadline_s=180)  # after the reset: the new boot
                rec["ready"] = st
                time.sleep(0 if self.a.dry_run else 120)
            else:
                raise RuntimeError("unknown scenario " + k)
            rec["mark"] = {k2: m[k2] for k2 in ("boot", "mono_ms", "wall")}
            rec["inject"] = m["wall"]
            inject_mono = m["mono_ms"] + (delay_ms if k in ("A1", "A2", "A3", "A4", "A5") else 0)
            rec["inject_mono_ms"] = inject_mono

            def with_delay(evs):
                for e in evs:  # seconds from the injection, when on the same boot (monotonic clock)
                    e["delay_s"] = (e["mono_ms"] - inject_mono) / 1000 if e.get("boot") == m["boot"] else None
                return evs
            if k.startswith("N"):
                rec["events"] = with_delay(self.events_after(m))
                rec["reports"] = self.new_reports(m)
                for n in rec["reports"]:
                    self.fetch_report(n)
            else:
                # 120 s from the injection: for A2-A4 the fault begins after_s after the start
                evs, rep = self.await_outcome(m, window_s=120 + (inject_mono - m["mono_ms"]) / 1000)
                rec["events"] = with_delay(evs)
                rec["report"] = rep.get("task_id") if rep else None
                if rep:
                    rec["assessments"] = extract(rep)
            self.save_journal(t["id"], m)
        except Exception as e:  # recorded, then the next task starts from the normal state
            rec["error"] = str(e)
            log(f"  error: {e}")
        finally:
            peer.stop()
            rec["peer_events"] = summarize_peer(peer.events())
            rec["finished"] = time.time()
            try:
                if not self.b.up():
                    self.wait_up()
                self.undo(k)
            except Exception as e:
                rec["undo_error"] = str(e)
        return rec

    def undo(self, k):
        self.b.sh(f"""rm -f {SCENARIO}
ip link set sim0 up 2>/dev/null || true
if grep -q ' {DATA_DIR} tmpfs' /proc/mounts; then systemctl stop {UNIT}; umount {DATA_DIR}; fi
if [ ! -e /sys/bus/i2c/drivers/imx219/{SENSOR} ] && [ -e /sys/bus/i2c/devices/{SENSOR} ]; then
  echo {SENSOR} > /sys/bus/i2c/drivers/imx219/bind; systemctl restart nvargus-daemon; fi
timedatectl set-ntp true""", timeout=60, check=False)

    def run(self):
        plan = json.load(open(self.a.plan))
        with open(os.path.join(self.out, "plan.json"), "w") as f:
            json.dump(plan, f, indent=1)
        done = set()
        tasks_path = os.path.join(self.out, "tasks.jsonl")
        if os.path.exists(tasks_path):
            done = {json.loads(l)["id"] for l in open(tasks_path) if l.strip()}
        if not self.a.dry_run:
            with open(self.cafile, "w") as f:
                f.write(self.b.sh(f"cat {CERT}"))
            self.b.sh("journalctl --rotate >/dev/null 2>&1 || true", check=False)
        only = set(self.a.only.split(",")) if self.a.only else None
        for t in plan["tasks"]:
            if t["id"] in done or (only and t["id"] not in only):
                continue
            log(f"{t['id']} {t['params']}")
            rec = self.run_task(t)
            ev = rec.get("events") or []
            log(f"  events: {[e['type'] for e in ev]}; report {rec.get('report') or rec.get('reports')}; "
                f"{json.dumps(rec.get('assessments', {}))[:200]}")
            if not self.a.dry_run:
                with open(tasks_path, "a") as f:
                    f.write(json.dumps(rec) + "\n")
        return 0


def summarize_peer(events):
    keep = ("connect", "registered", "error", "connect_failed")
    return [{"t_wall": e.get("t_wall"), "event": e.get("event"), "reason": e.get("reason")}
            for e in events if e.get("event") in keep][:40]


def extract(rep):
    rd = rep.get("rd_report") or {}
    a = rd.get("assessment") or {}
    # With diagnosis_source = rule (fallback or --assessment rule) the assessment is the rule's own.
    r = rd.get("rule_assessment") or (a if rep.get("diagnosis_source") == "rule" else {})
    return {"event_type": rep.get("event_type"), "diagnosis_source": rep.get("diagnosis_source"),
            "fallback_reason": rep.get("fallback_reason"),
            "model": {"category": a.get("category"), "side": a.get("side")},
            "rule": {"category": r.get("category"), "side": r.get("side")},
            "candidates": [c.get("category") for c in rd.get("category_candidates") or []],
            "summary": rd.get("summary")}


# ---------------------------------------------------------------------------------------- score

# Key evidence per scenario (pre-registration, "Key evidence"): the cause must cite an observation
# of one of these tools; for A4 the network probe must have found the network normal.
KEY_TOOLS = {
    "A1": ("get_app_log_deviation",), "A2": ("get_app_log_deviation",),
    "A3": ("get_process_stats", "get_app_log_deviation"), "A4": ("probe_network",),
    "A5": ("get_app_log_deviation",), "B1": ("probe_network",), "B2": ("probe_storage",),
    "B3": ("probe_video",), "B4": ("probe_time",), "C1": ("get_connection_timeline",),
}


def load_report(run, rec):
    """The task's scored report (the first one after the mark), or None."""
    if not rec.get("report"):
        return None
    path = os.path.join(run, "reports", rec["report"] + ".json")
    return json.load(open(path)) if os.path.exists(path) else None


def key_evidence(scenario, assessment, observations):
    ids = set(((assessment or {}).get("most_likely_cause") or {}).get("evidence_ids") or [])
    for o in observations or []:
        if o.get("evidence_id") not in ids or o.get("tool") not in KEY_TOOLS[scenario]:
            continue
        if scenario == "A4" and (o.get("data") or {}).get("status") != "normal":
            continue
        return True
    return False


def arm_assessments(rep):
    """{arm: (assessment, grounded)} from a report. When agentd fell back to the rule, the model
    arm has the rule's assessment and G = 0 (harness doc, Scoring)."""
    rd = rep.get("rd_report") or {}
    a = rd.get("assessment") or {}
    src = rep.get("diagnosis_source")
    rule = rd.get("rule_assessment") or (a if src == "rule" else {})
    return {"rule": (rule, True), "model": (a, src == "model" and not rep.get("fallback_reason"))}


def detected(rec):
    """D: an event of the right type within 60 s of the injection; for C1, of the first RST
    (the finding's reset_s, on the boot clock of the event's boot)."""
    etype = LABELS[rec["scenario"]][0]
    evs = rec.get("events") or []
    first = evs[0] if evs else None
    if not first or first["type"] != etype:
        return False, "no event" if not first else f"first event {first['type']}"
    if rec["scenario"] == "C1":
        reset_s = ((first.get("data") or {}).get("finding") or {}).get("reset_s")
        if reset_s is None:
            return False, "no reset time in the event"
        lag = first["mono_ms"] / 1000 - reset_s
        return 0 <= lag <= 60, f"{lag:.1f} s after the first RST"
    d = first.get("delay_s")
    if d is None:
        return False, "event on another boot"
    return d <= 60, f"{d:.1f} s after the injection"


def score_arm(scenario, assessment, grounded, observations):
    _, cat, side = LABELS[scenario]
    x = assessment or {}
    return {"C": x.get("category") == cat, "S": x.get("side") == side, "G": bool(x) and grounded,
            "K": key_evidence(scenario, x, observations),
            "misled": scenario == "A4" and x.get("category") == "network_environment",
            "got": f"{x.get('category')}/{x.get('side')}"}


def cmd_score(a):
    recs = [json.loads(l) for l in open(os.path.join(a.run, "tasks.jsonl")) if l.strip()]
    names = ("rule", "model")
    arms = {n: {"C": 0, "S": 0, "G": 0, "K": 0, "misled": 0} for n in names}
    faults = [r for r in recs if not r["scenario"].startswith("N")]
    controls = [r for r in recs if r["scenario"].startswith("N")]
    D = 0
    rows = []
    for r in sorted(faults, key=lambda x: x["id"]):
        d, why = detected(r)
        D += d
        rep = load_report(a.run, r)
        row = [r["id"], "D" if d else f"-({why})"]
        per = arm_assessments(rep) if rep else {}
        for arm in names:
            asm, grounded = per.get(arm, ({}, False))
            sc = score_arm(r["scenario"], asm, grounded, rep.get("observations") if rep else [])
            for k in ("C", "S", "G", "K", "misled"):
                arms[arm][k] += sc[k]
            flags = "".join(k for k in ("C", "S", "G", "K") if not sc[k])
            row.append(f"{arm}:{sc['got']}{' -' + flags if flags else ''}")
        rows.append(row)
    F = sum(1 for r in controls if r.get("events"))
    print(f"tasks: {len(faults)} fault, {len(controls)} control")
    for row in rows:
        print("  " + "  ".join(row))
    print(f"D (detected) {D}/{len(faults)}; F (controls with an event) {F}/{len(controls)}")
    for arm, m in arms.items():
        print(f"{arm:6s} C {m['C']}  S {m['S']}  C+S {m['C'] + m['S']}/{2 * len(faults)}  G {m['G']}  K {m['K']}"
              f"  misled A4 {m['misled']}")
    for r in controls:
        if r.get("events"):
            print(f"  false alarm {r['id']}: {[e['type'] for e in r['events']]} reports {r.get('reports')}")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("plan")
    p.add_argument("--set", choices=("dev", "heldout"), required=True)
    p.add_argument("--seed", type=int, required=True)
    p.add_argument("--out", required=True)
    r = sub.add_parser("run")
    r.add_argument("--plan", required=True)
    r.add_argument("--out", required=True)
    r.add_argument("--board", default="192.168.0.200")
    r.add_argument("--only")
    r.add_argument("--dry-run", action="store_true")
    s = sub.add_parser("score")
    s.add_argument("--run", required=True)
    a = ap.parse_args()
    if a.cmd == "plan":
        return cmd_plan(a)
    if a.cmd == "run":
        return Runner(a).run()
    return cmd_score(a)


if __name__ == "__main__":
    sys.exit(main())
