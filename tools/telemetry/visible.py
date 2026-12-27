#!/usr/bin/env python3
"""Does an episode's fault leave a trace in the recorded numbers?   visible.py LOG.jsonl TELEMETRY... [--step-ms N]

For each episode of episodes.py: the values its family should move, from one minute after the application was ready
until the onset, against the minutes after the onset.
  levels: the median of each minute after the onset; |difference| / max(1.4826 * MAD before, floor) of the largest one
  counts: the sum of each minute; (largest after - largest before) / sqrt(largest before + 1)
  new_templates counts messages never seen in normal running: before any onset, or when a harmless episode was undone (a restart)
  starting: the longest start after the onset, against the longest normal one; one step more is enough
  failures (a service that failed): one more than before is enough, they do not happen by themselves
An episode is visible when one of its values reaches 5. The same is done for the units that nothing was done to: that
is how often the rule fires by itself. Stdlib only.
"""
import argparse
import json
import statistics
import sys

import windows

APP = "edgeagent-simapp.service"
CAMERA = "nvargus-daemon.service"
Z = 5
# the smallest spread worth calling noise, in the feature's own unit
FLOOR = {"cpu_cores": 0.01, "anon_mib": 2.5,  # the kernel joins small pages to 2 MiB ones: steps of 2-4 MiB in idle services
         "tasks": 0.2, "present": 0.1, "disk_write_mib_s": 0.2, "disk_busy": 0.01, "mem_available_mib": 5,
         "stall_io": 0.005, "net_rx_kib_s": 0.5}
UNIT_ALL = ("cpu_cores", "anon_mib", "tasks", "present", "warnings", "new_templates", "failures")
EXPECT = {
    "cpu_hog": [("unit", "cpu_cores")], "mem_leak": [("unit", "anon_mib")], "io_hog": [("system", "disk_write_mib_s"), ("system", "disk_busy")],
    "crash_loop": [("unit", "failures")], "dead_dependency": [("unit", "failures"), ("unit", "present")],
    "app_leak": [("app", "anon_mib")], "app_hang": [("app", f) for f in UNIT_ALL], "app_crash": [("app", "failures")],
    "app_slow": [("app", "starting"), ("app", "new_templates")], "net_down": [("app", f) for f in UNIT_ALL], "volume_full": [("app", f) for f in UNIT_ALL],
    "camera_down": [("camera", "present"), ("app", "warnings"), ("app", "failures")],
}


def normal(ep, step):
    """Slots of normal running: from each episode's start to its onset, and through the undoing of a harmless one."""
    e = sorted(ep.values(), key=lambda x: x["mono_ms"])
    out = []
    for x, nxt in zip(e, e[1:] + [None]):
        if "onset_ms" in x:
            out.append((x["id"], x["mono_ms"] // step, x["onset_ms"] // step))
        if x["label"] == "fine" and nxt and "end_ms" in x:
            out.append((x["id"], x["end_ms"] // step, nxt["mono_ms"] // step))
    return out


def longest_start(session, name, slots):
    best = run = 0
    for s in slots:
        run = run + 1 if session.starting(name, s) else 0
        best = max(best, run)
    return best


def series(session, slots, name, feature, known):
    out = []
    for s in slots:
        p, c = session.samples.get(s - 1), session.samples.get(s)
        if feature in windows.SYSTEM and name == "system":
            v = session._system(p, c)[windows.SYSTEM.index(feature)]
        elif feature in windows.ENTITY:
            v = session._entity(p, c, name)[windows.ENTITY.index(feature)]
        else:
            u = session.logs.get(s, {}).get(name, {"n": 0, "w": 0, "tmpl": {}, "state": {}})
            if not session.journal_read(s):
                v = None
            elif feature == "warnings":
                v = u["w"]
            elif feature == "new_templates":
                v = sum(n for t, n in u["tmpl"].items() if t not in known.get(name, ()))
            else:
                v = sum(n for k, n in u["state"].items() if windows.STATES.get(k) == 2)
        out.append(v)
    return out


def minutes(values, per):
    blocks = [[v for v in values[i:i + per] if v is not None] for i in range(0, len(values) - per // 2, per)]
    return [b for b in blocks if b]


def score(before, after, feature, per):
    b, a = minutes(before, per), minutes(after, per)
    if not b or not a:
        return None
    if feature in FLOOR:
        flat = [v for x in b for v in x]
        mid = statistics.median(flat)
        spread = max(1.4826 * statistics.median(abs(v - mid) for v in flat), FLOOR[feature])
        return max((statistics.median(x) - mid for x in a), key=abs) / spread
    most = max(map(sum, b))
    if feature == "failures":
        return float(Z * (max(map(sum, a)) - most))
    return (max(map(sum, a)) - most) / (most + 1) ** 0.5


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("telemetry", nargs="+")
    ap.add_argument("--plan", required=True)
    ap.add_argument("--step-ms", type=int)
    a = ap.parse_args()
    plan = {e["id"]: e for e in map(json.loads, open(a.plan))}
    sessions = {s.boot: s for s in windows.load(a.telemetry, a.step_ms)}
    boot, ep = None, {}
    for r in map(json.loads, open(a.log)):
        if r["k"] == "run":
            boot = r["boot"]
        elif r["k"] in ("start", "onset", "end"):
            if r["k"] == "start":
                ep[r["id"]] = {"boot": boot, "id": r["id"]}
            ep[r["id"]].update({k: v for k, v in r.items() if k != "k"})
    seen = faults = fired = tried = 0
    unread_all = [0, 0]
    for i, e in ep.items():
        if "onset_ms" not in e or "end_ms" not in e or e.get("error"):
            print(f"{i} {e['family']}: not finished: {e.get('error')}")
            continue
        s = next(v for k, v in sessions.items() if k.startswith(e["boot"]) or e["boot"].startswith(k))
        per = 60000 // s.step
        first, onset, end = (e["ready_ms"] + 60000) // s.step, e["onset_ms"] // s.step, e["end_ms"] // s.step
        before, after = range(first, onset), range(onset, end)
        holes = sum(x not in s.samples for x in range(first, end))
        same = {k: v for k, v in ep.items() if v["boot"] == e["boot"]}
        unread = sum(not s.journal_read(x) for x in range(first, end))
        unread_all[0] += unread
        unread_all[1] += end - first
        known, usual = {}, 0
        for _, lo, hi in normal(same, s.step):
            for unit, t in s.templates(lo, hi).items():
                known.setdefault(unit, set()).update(t)
            usual = max(usual, longest_start(s, APP, range(lo, hi)))
        units = plan[i]["units"]
        actor = units[plan[i]["actor"]]["name"]
        who = {"unit": actor, "app": APP, "camera": CAMERA, "system": "system"}

        def z(name, f):
            if f == "starting":
                return float(Z * max(0, longest_start(s, name, after) - usual))
            return score(series(s, before, name, f, known), series(s, after, name, f, known), f, per)

        got = {f"{w}.{f}": z(who[w], f) for w, f in EXPECT.get(e["family"], [])}
        ok = any(v is not None and abs(v) >= Z for v in got.values())
        idle = [u["name"] for u in units if u["name"] != actor]
        if e["family"] == "dead_dependency":  # the actor's client: it does suffer
            idle.remove(units[(plan[i]["actor"] + 1) % len(units)]["name"])
        by = {f"{n.split('.')[0]}.{f}": z(n, f) for n in idle for f in UNIT_ALL}
        loud = {k: round(v, 1) for k, v in by.items() if v is not None and abs(v) >= Z}
        tried += len(idle)
        fired += len({k.split(".")[0] for k in loud})
        if e["label"] == "fault":
            faults += 1
            seen += ok
        print(f"{i} {e['family']:16}{'visible' if ok else 'fine' if e['label'] == 'fine' else 'NOT VISIBLE':12} missing steps {holes:3}, log {unread:3}  "
              + " ".join(f"{k}={'-' if v is None else format(v, '.1f')}" for k, v in got.items()) + (f"   bystanders: {loud}" if loud else ""))
    print(f"visible: {seen} of {faults} faults; bystander units that fire: {fired} of {tried}; steps without log {unread_all[0]} of {unread_all[1]}; step {next(iter(sessions.values())).step} ms")
    return 0


if __name__ == "__main__":
    sys.exit(main())
