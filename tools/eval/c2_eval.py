#!/usr/bin/env python3
"""c2_eval: the C2 evaluation harness (docs/experiments/2026-12-05-c2-out-of-script-anomalies.md).

Runs on the host. Reaches the board as root over SSH, as c1_eval.py does (and reuses its board
state, marks and journal reads). A fault is a directory written by its author:

  <fault>/inject.sh   run as root on the board (sh), must return within 90 s; the fault stays until undo
  <fault>/undo.sh     run as root on the board; must restore everything (a reboot must also do)
  <fault>/label.json  the author's label; never read by `run` (scoring only)
  <fault>/fault.json  optional, harness options only: {"peer": {"mode": "normal", "interval_s": 2}}

Both scripts get APP_UNIT, APP_STATE_DIR, APP_DATA_DIR, APP_CONF, APP_IFACE, APP_PORT and
FAULT_STATE (a directory for what undo.sh needs) in the environment. Their output is saved with
the results and never printed. Name held-out faults neutrally (H01, H02, ...): the operator of the
harness sees the names.

  c2_eval.py seal    --faults DIR                     SHA-256 of DIR as a deterministic tar
  c2_eval.py plan    --faults DIR --runs 2 --controls 6 --seed N --out PLAN.json
  c2_eval.py run     --plan PLAN.json --out RUN [--board 192.168.0.200] [--only ID,ID] [--dry-run]
  c2_eval.py prepare --run RUN --out RECORDS.jsonl    model-fixed replay input (the fixed evidence)
  c2_eval.py sheet   --run RUN --replay OUT.jsonl [--replay-3b OUT.jsonl] --seed N --out SHEETDIR
  c2_eval.py score   --run RUN --sheet SHEETDIR --faults DIR

`run` is resumable: tasks already in RUN/tasks.jsonl are skipped. Stdlib only.
"""

import argparse
import hashlib
import io
import json
import os
import random
import shlex
import subprocess
import sys
import tarfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import c1_eval  # noqa: E402  (board access, normal state, marks, journal reads)
from c1_eval import REPORT_DIR, SSH_OPTS, UNIT, log  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
BOARD_FAULT_DIR = "/root/c2-fault"  # agentd cannot see /root (ProtectHome=yes)
APP_ENV = {"APP_UNIT": UNIT, "APP_STATE_DIR": "/var/lib/edgeagent-simapp", "APP_DATA_DIR": c1_eval.DATA_DIR,
           "APP_CONF": "/etc/edgeagent-simapp/app.conf", "APP_IFACE": "sim0", "APP_PORT": "8443"}
INVESTIGATION = ("app_anomaly", "peer_connection_anomaly")
EVENT_WINDOW_S = 180      # pre-registered: wait for an investigation event this long after the injection
REPORT_WINDOW_S = 420     # model start + an open-mode investigation (180 s deadline) + margin
ARMS = ("rule", "model-fixed", "model-open", "model-3b")


# ----------------------------------------------------------------------------------- seal, plan

def fault_dirs(root):
    out = []
    for n in sorted(os.listdir(root)):
        d = os.path.join(root, n)
        if os.path.isdir(d) and os.path.isfile(os.path.join(d, "inject.sh")) and os.path.isfile(os.path.join(d, "undo.sh")):
            out.append(n)
    return out


def tree_sha256(root):
    """SHA-256 of a tar of root with sorted names and fixed metadata: the same content gives the same
    hash on any machine, so the hash can be committed before the run and checked after it."""
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.PAX_FORMAT) as tar:
        for base, dirs, files in os.walk(root):
            dirs.sort()
            for name in sorted(files):
                path = os.path.join(base, name)
                info = tarfile.TarInfo(os.path.relpath(path, root))
                data = open(path, "rb").read()
                info.size, info.mtime, info.mode = len(data), 0, 0o755 if os.access(path, os.X_OK) else 0o644
                info.uid = info.gid = 0
                info.uname = info.gname = ""
                tar.addfile(info, io.BytesIO(data))
    return hashlib.sha256(buf.getvalue()).hexdigest()


def cmd_seal(a):
    print(f"{tree_sha256(a.faults)}  {os.path.basename(os.path.normpath(a.faults))} "
          f"({len(fault_dirs(a.faults))} faults)")
    return 0


def cmd_plan(a):
    faults = fault_dirs(a.faults)
    if not faults:
        print(f"no fault directories in {a.faults}", file=sys.stderr)
        return 2
    tasks = [{"id": f"{f}-r{r}", "kind": "fault", "fault": f} for f in faults for r in range(1, a.runs + 1)]
    tasks += [{"id": f"N{i:02d}", "kind": "control"} for i in range(1, a.controls + 1)]
    rng = random.Random(a.seed)
    rng.shuffle(tasks)
    plan = {"faults_dir": os.path.abspath(a.faults), "faults_sha256": tree_sha256(a.faults), "seed": a.seed,
            "runs": a.runs, "controls": a.controls, "tasks": tasks}
    with open(a.out, "w") as f:
        json.dump(plan, f, indent=1)
    print(f"{len(tasks)} tasks ({len(faults)} faults x {a.runs} + {a.controls} controls) -> {a.out}")
    return 0


# ------------------------------------------------------------------------------------------ run

class Runner(c1_eval.Runner):
    def __init__(self, a):
        super().__init__(a)
        os.makedirs(os.path.join(self.out, "raw"), exist_ok=True)
        os.makedirs(os.path.join(self.out, "fault-io"), exist_ok=True)

    def all_events(self, m, rows=None):
        """Every task agentd started after mark m: [{task_id, type, source, event_id, workflow, mono_ms,
        boot}]. Investigations and the other events (CPU, memory, service) alike, for D."""
        if self.a.dry_run:
            return []
        evs, seen = [], set()
        for mono, _wall, boot, line in (self.agentd_rows(m) if rows is None else rows):
            try:
                msg = json.loads(line)
            except ValueError:
                continue
            if not isinstance(msg, dict) or msg.get("kind") != "task_started" or msg.get("task_id") in seen:
                continue
            ev = msg.get("event") or {}
            seen.add(msg.get("task_id"))
            evs.append({"task_id": msg.get("task_id"), "type": ev.get("type"), "source": ev.get("source"),
                        "event_id": ev.get("event_id"), "workflow": msg.get("workflow", "task"),
                        "mono_ms": mono, "boot": boot})
        return evs

    def fault_script(self, fault, script, timeout):
        """Runs <fault>/<script> on the board as root with the app's environment; returns its exit
        status. The output goes to RUN/fault-io/, not to the console."""
        env = " ".join(f"{k}={shlex.quote(v)}" for k, v in APP_ENV.items())
        # BusyBox has no timeout(1) (the 2026-12-09 dev rehearsal injected nothing because of it):
        # a background sleeper kills the script instead.
        cmd = (f"cd {BOARD_FAULT_DIR}/{fault} && mkdir -p {BOARD_FAULT_DIR}/state/{fault} && "
               f"{{ env {env} FAULT_STATE={BOARD_FAULT_DIR}/state/{fault} sh ./{script} & P=$!; "
               f"( sleep {timeout}; kill -TERM $P 2>/dev/null ) & W=$!; wait $P; RC=$?; "
               f"kill $W 2>/dev/null; exit $RC; }}")
        if self.a.dry_run:
            print(f"  [board] {fault}/{script}")
            return 0
        r = subprocess.run(["ssh", *SSH_OPTS, f"root@{self.b.host}", cmd], capture_output=True, text=True,
                           timeout=timeout + 30)
        with open(os.path.join(self.out, "fault-io", f"{fault}.{script}.log"), "a") as f:
            f.write(f"=== {time.strftime('%Y-%m-%dT%H:%M:%S')} exit {r.returncode}\n{r.stdout}\n--- stderr\n{r.stderr}\n")
        return r.returncode

    def upload_faults(self, faults_dir):
        """The fault directories to the board (root only), without printing them."""
        if self.a.dry_run:
            return
        self.b.sh(f"rm -rf {BOARD_FAULT_DIR}; mkdir -p {BOARD_FAULT_DIR}; chmod 700 {BOARD_FAULT_DIR}")
        tar = subprocess.run(["tar", "-C", faults_dir, "-cf", "-", "."], capture_output=True, check=True).stdout
        subprocess.run(["ssh", *SSH_OPTS, f"root@{self.b.host}", f"tar -C {BOARD_FAULT_DIR} -xf -"], input=tar,
                       capture_output=True, check=True, timeout=60)

    def raw_bundle(self, task_id, m):
        """The raw arm: what an engineer fetches today. The app's journal of this boot from the mark,
        the kernel log from the mark, the unit's state, the app's own log file tail."""
        if self.a.dry_run:
            return
        d = os.path.join(self.out, "raw", task_id)
        os.makedirs(d, exist_ok=True)
        since = m["mono_ms"] / 1000.0

        def after_mark(text):  # short-monotonic lines: "[  1234.567890] host unit[pid]: message"
            keep = []
            for line in text.splitlines():
                head = line[1:line.find("]")] if line.startswith("[") and "]" in line else ""
                try:
                    if float(head) >= since:
                        keep.append(line)
                except ValueError:
                    pass
            return "\n".join(keep) + "\n"
        parts = {
            "app-journal.txt": (f"journalctl -u {UNIT} -b -o short-monotonic --no-pager", after_mark),
            "kernel.txt": ("journalctl -k -b -o short-monotonic --no-pager", after_mark),
            "unit-status.txt": (f"systemctl status {UNIT} --no-pager -l; echo; systemctl show {UNIT} --no-pager | "
                                "grep -E '^(ActiveState|SubState|Result|ExecMainStatus|NRestarts|MemoryCurrent)='", None),
            "app-log-tail.txt": ("tail -n 300 /var/log/edgeagent-simapp/app.log 2>/dev/null", None),
        }
        for name, (cmd, filt) in parts.items():
            text = self.b.sh(cmd, check=False, timeout=90)
            with open(os.path.join(d, name), "w") as f:
                f.write(filt(text) if filt else text)

    def run_task(self, t, faults_dir):
        rec = {"id": t["id"], "kind": t["kind"], "fault": t.get("fault"), "started": time.time()}
        opts = {}
        if t["kind"] == "fault":
            p = os.path.join(faults_dir, t["fault"], "fault.json")
            opts = json.load(open(p)) if os.path.exists(p) else {}
        peer = c1_eval.Peer(self.a.board, self.cafile, os.path.join(self.out, "peer", t["id"] + ".jsonl"))
        m = None
        try:
            self.normal_state()
            if opts.get("peer"):
                peer.start(opts["peer"].get("mode", "normal"), opts["peer"].get("interval_s", 2))
                time.sleep(0 if self.a.dry_run else opts["peer"].get("wait_s", 10))
            m = self.mark()
            rec["mark"] = {k: m[k] for k in ("boot", "mono_ms", "wall")}
            if t["kind"] == "control":
                self.b.sh(f"systemctl restart {UNIT}")
                time.sleep(0 if self.a.dry_run else EVENT_WINDOW_S)
                rec["events"] = self.all_events(m)
                rec["reports"] = self.new_reports(m)
                for n in rec["reports"]:
                    self.fetch_report(n)
            else:
                rec["inject_exit"] = self.fault_script(t["fault"], "inject.sh", 90)
                if rec["inject_exit"] != 0:
                    # Nothing to score: a fault that was not applied is a harness error, not a miss.
                    raise RuntimeError(f"inject.sh exited {rec['inject_exit']} (see fault-io/)")
                t_inj = time.time()
                inv = None
                while time.time() - t_inj < EVENT_WINDOW_S and not self.a.dry_run:
                    inv = next((e for e in self.all_events(m) if e["type"] in INVESTIGATION
                                and e["source"] != "operator"), None)
                    if inv:
                        break
                    time.sleep(5)
                rec["events"] = self.all_events(m)
                rec["detected"] = inv is not None
                if inv is None and not self.a.dry_run:
                    out = self.b.sh(f"edgeagent-ctl --json investigate {UNIT} --note 'c2: no investigation event "
                                    f"within {EVENT_WINDOW_S} s'", check=False)
                    rec["operator_request"] = json.loads(out) if out.strip().startswith("{") else out.strip()
                    t_op = time.time()
                    while time.time() - t_op < 60:
                        inv = next((e for e in self.all_events(m) if e["source"] == "operator"), None)
                        if inv:
                            break
                        time.sleep(3)
                rec["scored_task"] = inv
                rep = None
                t_rep = time.time()
                while inv and time.time() - t_rep < REPORT_WINDOW_S and not self.a.dry_run:
                    if inv["task_id"] + ".json" in self.new_reports(m):
                        rep = self.fetch_report(inv["task_id"] + ".json")
                        if rep:
                            break
                    time.sleep(5)
                rec["report"] = rep.get("task_id") if rep else None
                if rep:
                    rd = rep.get("rd_report") or {}
                    a_ = rd.get("assessment") or {}
                    rec["summary"] = {"mode": rep.get("investigation_mode"), "source": rep.get("diagnosis_source"),
                                      "category": a_.get("category"), "side": a_.get("side"),
                                      "rule_category": (rd.get("rule_assessment") or a_).get("category"),
                                      "counters": rep.get("counters")}
                self.raw_bundle(t["id"], m)
                # Other reports of the window (CPU, memory, service events): kept, not rated.
                for n in self.new_reports(m):
                    if not os.path.exists(os.path.join(self.out, "reports", n)):
                        self.fetch_report(n)
        except Exception as e:  # recorded, then the next task starts from the normal state
            rec["error"] = str(e)
            log(f"  error: {e}")
        finally:
            peer.stop()
            rec["peer_events"] = c1_eval.summarize_peer(peer.events())
            try:
                if not self.b.up():
                    self.wait_up()
                if t["kind"] == "fault":
                    rec["undo_exit"] = self.fault_script(t["fault"], "undo.sh", 120)
                self.undo("N")
            except Exception as e:
                rec["undo_error"] = str(e)
            if m is not None:
                try:
                    self.save_journal(t["id"], m)
                except Exception as e:
                    rec["journal_error"] = str(e)
            rec["finished"] = time.time()
        return rec

    def run(self):
        plan = json.load(open(self.a.plan))
        faults_dir = plan["faults_dir"]
        now = tree_sha256(faults_dir)
        if now != plan["faults_sha256"]:
            raise SystemExit(f"the fault directory changed since the plan ({now} != {plan['faults_sha256']})")
        with open(os.path.join(self.out, "plan.json"), "w") as f:
            json.dump(plan, f, indent=1)
        tasks_path = os.path.join(self.out, "tasks.jsonl")
        done = {json.loads(l)["id"] for l in open(tasks_path) if l.strip()} if os.path.exists(tasks_path) else set()
        if not self.a.dry_run:
            with open(self.cafile, "w") as f:
                f.write(self.b.sh(f"cat {c1_eval.CERT}"))
            self.b.sh("journalctl --rotate >/dev/null 2>&1 || true", check=False)
        if not self.a.dry_run:
            exec_start = self.b.sh("systemctl show agentd.service -p ExecStart --no-pager", check=False)
            if "--investigation-open-steps" not in exec_start and not self.a.allow_fixed:
                raise SystemExit("agentd is not in open mode (--investigation-open-steps); see the C2 document")
            with open(os.path.join(self.out, "board.txt"), "a") as f:
                f.write(time.strftime("%Y-%m-%dT%H:%M:%S ") + exec_start.strip() + "\n")
                f.write(self.b.sh("sha256sum /usr/bin/agentd /usr/bin/edgeagent-ctl; "
                                  "python3 -c 'import ai_worker, hashlib, os; d=os.path.dirname(ai_worker.__file__); "
                                  "print(hashlib.sha256(open(os.path.join(d, \"planner.py\"), \"rb\").read()).hexdigest(), "
                                  "\"planner.py\")'", check=False))
        self.upload_faults(faults_dir)
        only = set(self.a.only.split(",")) if self.a.only else None
        for t in plan["tasks"]:
            if t["id"] in done or (only and t["id"] not in only):
                continue
            log(f"{t['id']}")
            rec = self.run_task(t, faults_dir)
            ev = rec.get("events") or []
            log(f"  events: {[(e['type'], e['source']) for e in ev]}; detected {rec.get('detected')}; "
                f"report {rec.get('report') or rec.get('reports')}; {json.dumps(rec.get('summary', {}))[:220]}")
            if not self.a.dry_run:
                with open(tasks_path, "a") as f:
                    f.write(json.dumps(rec) + "\n")
        if not self.a.dry_run:
            self.b.sh(f"rm -rf {BOARD_FAULT_DIR}", check=False)
        return 0


def cmd_run(a):
    return Runner(a).run()


# --------------------------------------------------------------------------- replay, sheet, score

def tasks_of(run):
    return [json.loads(l) for l in open(os.path.join(run, "tasks.jsonl")) if l.strip()]


def report_of(run, rec):
    if not rec.get("report"):
        return None
    p = os.path.join(run, "reports", rec["report"] + ".json")
    return json.load(open(p)) if os.path.exists(p) else None


def trace_of(run, rec, task_id):
    """agentd's trace records of one task, from the journal kept with the results."""
    p = os.path.join(run, "journal", rec["id"] + ".jsonl")
    out = []
    for line in open(p) if os.path.exists(p) else []:
        try:
            j = json.loads(json.loads(line)["message"])
        except (ValueError, KeyError):
            continue
        if isinstance(j, dict) and j.get("task_id") == task_id:
            out.append(j)
    return out


def cmd_prepare(a):
    """model-fixed (and model-3b) replay input: the fixed workflow's evidence only, the event as agentd
    traced it, and the time the live task had spent before its assessment step (edgeagent-c1-replay)."""
    n = 0
    with open(a.out, "w") as f:
        for rec in sorted(tasks_of(a.run), key=lambda r: r["id"]):
            rep = report_of(a.run, rec)
            if rec["kind"] != "fault" or not rep:
                continue
            tr = trace_of(a.run, rec, rep["task_id"])
            started = next((t for t in tr if t.get("kind") == "task_started"), None)
            cand = next((t for t in tr if t.get("kind") == "candidates"), None)
            if not started:
                print(f"  no task_started trace for {rec['id']}")
                continue
            fixed = [o for o in rep.get("observations") or [] if o.get("origin", "rule") == "rule"]
            # Time before the open phase: the first investigate request, else the candidates record.
            first_open = next((t for t in tr if t.get("kind") == "request" and t.get("phase") == "investigate"), None)
            pre = (first_open or cand or {}).get("t_ms", 0)
            f.write(json.dumps({"id": rec["id"], "task_id": rep["task_id"], "event": started["event"],
                                "observations": fixed, "pre_assessment_ms": pre if isinstance(pre, int) else 0}) + "\n")
            n += 1
    print(f"{n} records -> {a.out}")
    return 0


def render(arm_assessment, observations):
    """One report as the rater sees it: the assessment and the evidence it cites, in one format for
    every arm (no arm name, no source, no grounding notes)."""
    a = arm_assessment or {}
    by_id = {o.get("evidence_id"): o for o in observations}

    def cite(ids):
        lines = []
        for i in ids or []:
            o = by_id.get(i)
            if not o:
                continue
            d = o.get("data") if o.get("status") == "ok" else {"error": o.get("error")}
            text = json.dumps(d, ensure_ascii=False)
            lines.append(f"    - {o.get('tool')}: {text[:600]}{' ...' if len(text) > 600 else ''}")
        return lines

    cause = a.get("most_likely_cause") or {}
    out = [f"- Category: {a.get('category')}   Side: {a.get('side')}   Confidence: {a.get('confidence')}",
           f"- Most likely cause: {cause.get('text')}", "  - Evidence cited:"] + cite(cause.get("evidence_ids"))
    for r in a.get("ruled_out") or []:
        out.append(f"- Ruled out: {r.get('cause')}")
    out.append(f"- Reproduce: {a.get('reproduce')}")
    for c in a.get("next_checks") or []:
        out.append(f"- Next check: {c}")
    return "\n".join(out)


def arm_reports(rep, replay, replay3b):
    rd = rep.get("rd_report") or {}
    obs = rep.get("observations") or []
    arms = {"rule": (rd.get("rule_assessment") or rd.get("assessment"), obs)}
    if rep.get("investigation_mode") == "open":
        arms["model-open"] = (rd.get("assessment"), obs)
    fixed = [o for o in obs if o.get("origin", "rule") == "rule"]
    if replay:
        arms["model-fixed"] = (replay.get("assessment"), fixed)
    if replay3b:
        arms["model-3b"] = (replay3b.get("assessment"), fixed)
    return arms


def load_replay(path):
    if not path:
        return {}
    # edgeagent-c1-replay writes task_id, not the plan's id: index by both.
    out = {}
    for j in (json.loads(l) for l in open(path) if l.strip()):
        for k in ("id", "task_id"):
            if j.get(k):
                out[j[k]] = j
    return out


def replay_for(replay, rec):
    return replay.get(rec["id"]) or replay.get(rec.get("report") or "")


def cmd_sheet(a):
    """The blind rating sheet: one page per fault task with the event, the deterministic facts (the
    same for every arm), the raw bundle's location and the arms' reports as A, B, C... in an order
    fixed by the seed. Identical reports are shown once. key.json (which letter is which arm) is
    for scoring only; the rater must not open it."""
    os.makedirs(a.out, exist_ok=True)
    rng = random.Random(a.seed)
    replay, replay3b = load_replay(a.replay), load_replay(a.replay_3b)
    key, template, index = {}, {}, []
    for rec in sorted(tasks_of(a.run), key=lambda r: r["id"]):
        rep = report_of(a.run, rec)
        if rec["kind"] != "fault" or not rep:
            continue
        texts = {}
        for arm, (asg, obs) in arm_reports(rep, replay_for(replay, rec), replay_for(replay3b, rec)).items():
            if asg:
                texts.setdefault(render(asg, obs), []).append(arm)
        order = list(texts.items())
        rng.shuffle(order)
        letters = {}
        rd = rep.get("rd_report") or {}
        page = [f"# {rec['id']}", "", f"Event: {rec.get('scored_task', {}).get('type')} "
                f"(source {rec.get('scored_task', {}).get('source')})", "",
                f"Raw bundle: raw/{rec['id']}/ (app journal, kernel log, unit state, app log tail)", "",
                "## Facts agentd wrote (the same in every report)", "", f"Summary: {rd.get('summary')}", ""]
        for e in (rd.get("timeline") or [])[:30]:
            page.append(f"- {e.get('t_boot_ms')} ms  [{e.get('source')}] {e.get('what')}")
        for i, (text, arms) in enumerate(order):
            L = chr(ord("A") + i)
            letters[L] = arms
            page += ["", f"## Report {L}", "", text]
        page += ["", "Rate each report 0-3 in ratings.json (0 misleading, 1 no help beyond the raw bundle, "
                 "2 right area or rules out the right things, 3 cause right and usable as written)."]
        with open(os.path.join(a.out, rec["id"] + ".md"), "w") as f:
            f.write("\n".join(page) + "\n")
        key[rec["id"]] = letters
        template[rec["id"]] = {L: {"score": None, "cause_right": None} for L in letters}
        index.append(rec["id"])
    with open(os.path.join(a.out, "key.json"), "w") as f:
        json.dump({"seed": a.seed, "key": key}, f, indent=1)
    rp = os.path.join(a.out, "ratings.json")
    if not os.path.exists(rp):
        with open(rp, "w") as f:
            json.dump(template, f, indent=1)
    print(f"{len(index)} pages -> {a.out} (ratings.json to fill; key.json is not for the rater)")
    return 0


def cmd_score(a):
    """Primary: mean rating per arm (and the derived hybrid). Secondary: score-0 counts, confidently
    wrong, rule abstention, side against the label, D and F."""
    recs = tasks_of(a.run)
    replay, replay3b = load_replay(a.replay), load_replay(a.replay_3b)
    key = json.load(open(os.path.join(a.sheet, "key.json")))["key"]
    ratings = json.load(open(os.path.join(a.sheet, "ratings.json")))
    per = {arm: [] for arm in ARMS + ("hybrid",)}
    zero = {arm: 0 for arm in per}
    conf_wrong = {arm: 0 for arm in per}
    side_ok = {arm: [0, 0] for arm in per}
    abstain = 0
    faults = [r for r in recs if r["kind"] == "fault"]
    controls = [r for r in recs if r["kind"] == "control"]
    for rec in faults:
        rep = report_of(a.run, rec)
        if not rep or rec["id"] not in key:
            continue
        label_p = os.path.join(a.faults, rec["fault"], "label.json")
        label = json.load(open(label_p)) if os.path.exists(label_p) else {}
        arm_score, arm_asg = {}, {}
        for L, arms in key[rec["id"]].items():
            s = (ratings.get(rec["id"], {}).get(L) or {}).get("score")
            for arm in arms:
                arm_score[arm] = s
        arms_here = arm_reports(rep, replay_for(replay, rec), replay_for(replay3b, rec))
        rd = rep.get("rd_report") or {}
        rule = rd.get("rule_assessment") or rd.get("assessment") or {}
        abstain += rule.get("category") == "unknown" or rule.get("confidence") == "low"
        hybrid = "rule" if rule.get("confidence") == "high" and rule.get("category") != "unknown" else "model-open"
        arm_score["hybrid"] = arm_score.get(hybrid)
        for arm, (asg, _obs) in arms_here.items():
            arm_asg[arm] = asg or {}
        arm_asg["hybrid"] = arm_asg.get(hybrid, {})
        for arm, s in arm_score.items():
            if s is None:
                continue
            per[arm].append(s)
            zero[arm] += s == 0
            asg = arm_asg.get(arm) or {}
            conf_wrong[arm] += s == 0 and asg.get("confidence") == "high"
            if label.get("side") and asg:
                side_ok[arm][0] += asg.get("side") == label["side"]
                side_ok[arm][1] += 1
    print(f"fault tasks {len(faults)}, rated {len(per['rule'])}; detected (an investigation event) "
          f"{sum(1 for r in faults if r.get('detected'))}/{len(faults)}; any event "
          f"{sum(1 for r in faults if any(e.get('source') != 'operator' for e in r.get('events') or []))}/{len(faults)}")
    print(f"controls {len(controls)}, with an event: {sum(1 for r in controls if r.get('events'))} (F)")
    print(f"rule abstained (unknown or low confidence): {abstain}")
    for arm in per:
        v = per[arm]
        if not v:
            continue
        so = side_ok[arm]
        print(f"  {arm:12s} mean {sum(v) / len(v):.2f} (n {len(v)})  score-0 {zero[arm]}  confidently wrong "
              f"{conf_wrong[arm]}  side vs label {so[0]}/{so[1]}")
    return 0


# ------------------------------------------------------------------------------------------ main

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("seal")
    s.add_argument("--faults", required=True)
    s = sub.add_parser("plan")
    s.add_argument("--faults", required=True)
    s.add_argument("--runs", type=int, default=2)
    s.add_argument("--controls", type=int, default=6)
    s.add_argument("--seed", type=int, required=True)
    s.add_argument("--out", required=True)
    s = sub.add_parser("run")
    s.add_argument("--plan", required=True)
    s.add_argument("--out", required=True)
    s.add_argument("--board", default="192.168.0.200")
    s.add_argument("--only")
    s.add_argument("--dry-run", action="store_true")
    s.add_argument("--allow-fixed", action="store_true", help="run with agentd in the C1 workflow (rehearsal)")
    s = sub.add_parser("prepare")
    s.add_argument("--run", required=True)
    s.add_argument("--out", required=True)
    s = sub.add_parser("sheet")
    s.add_argument("--run", required=True)
    s.add_argument("--replay")
    s.add_argument("--replay-3b")
    s.add_argument("--seed", type=int, required=True)
    s.add_argument("--out", required=True)
    s = sub.add_parser("score")
    s.add_argument("--run", required=True)
    s.add_argument("--sheet", required=True)
    s.add_argument("--faults", required=True)
    s.add_argument("--replay", help="the model-fixed replay, as for sheet (its side and confidence)")
    s.add_argument("--replay-3b")
    a = ap.parse_args()
    return {"seal": cmd_seal, "plan": cmd_plan, "run": cmd_run, "prepare": cmd_prepare, "sheet": cmd_sheet,
            "score": cmd_score}[a.cmd](a)


if __name__ == "__main__":
    sys.exit(main())
