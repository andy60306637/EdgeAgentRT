#!/usr/bin/env python3
"""agentd's telemetry files -> fixed-shape windows for the encoder (docs/design/telemetry-format.md).

  windows.py check FILE...                         shapes, holes, ranges, size and cost per day
  windows.py show FILE... --at T_MS [--app UNIT]   one window's entities and last step

As a library: load(files) -> list of Session (one per boot and gap-free recorder), Session.window(end_ms, app).
A value that was not measured is None and never 0. Stdlib only.
"""
import argparse
import json
import math
import os
import sys

STEPS = 120
ENTITIES = 16
AGENT = "agentd.service"
SYSTEM = ("cpu_busy", "cpu_iowait", "mem_available_mib", "stall_cpu", "stall_memory", "stall_io", "disk_read_mib_s", "disk_write_mib_s",
          "disk_busy", "net_rx_kib_s", "net_tx_kib_s", "net_errors_s", "tcp_resets_s", "temp_max_c", "processes")
ENTITY = ("cpu_cores", "cpu_system_cores", "anon_mib", "file_mib", "majfault_s", "tasks", "stall_cpu", "stall_memory", "stall_io", "present")
LOG = ("lines", "warnings", "new_templates", "templates")
STATE = ("starts", "stops", "failures", "starting")
STATES = {"starting": None, "started": 0, "stopping": None, "stopped": 1, "not_started": 2, "failed": 2, "restart": 2}


def rate(a, b, dt, scale=1.0):
    """None when a value is missing or the counter went back (the service was started again)."""
    return None if a is None or b is None or b < a else (b - a) / dt / scale


def total(a, b, i, dt, scale):
    """The rate summed over the disks or interfaces that both samples have."""
    if a is None or b is None:
        return None
    r = [rate(a[k][i], b[k][i], dt, scale) for k in b if k in a]
    return None if not r or None in r else sum(r)


class Session:
    """One boot of one device, as recorded. Files of the same boot are joined; a pause stays a hole."""

    def __init__(self, header):
        self.boot, self.step = header["boot"], header["step_ms"]
        self.wall_offset = header["wall_ms"] - header["t"]
        self.samples, self.logs, self.read, self.units = {}, {}, [], {}
        self._starting, self._read, self._slots = {}, [], set()

    def add(self, r):
        slot = r.get("t", 0) // self.step
        if r["k"] == "s":
            self.samples[slot] = r
        elif r["k"] == "l":
            for unit, u in r["units"].items():
                one = self.logs.setdefault(slot, {}).setdefault(unit, {"n": 0, "w": 0, "tmpl": {}, "state": {}})
                one["n"] += u.get("n", 0)
                one["w"] += u.get("w", 0)
                for key in ("tmpl", "state"):
                    for k, c in u.get(key, {}).items():
                        one[key][k] = one[key].get(k, 0) + c
        elif r["k"] == "j":
            self.read.append((r["from"] // self.step, r["to"] // self.step))
        elif r["k"] == "u":
            self.units = r["units"]

    def templates(self, first=None, last=None):
        """{unit: template ids} written in [first, last) slots: what is known, for new_templates."""
        out = {}
        for slot, units in self.logs.items():
            if (first is None or slot >= first) and (last is None or slot < last):
                for unit, u in units.items():
                    out.setdefault(unit, set()).update(u["tmpl"])
        return out

    def pick(self, slots, app):
        """Slot 0 the application, 1 agentd, then what the application needs, then the largest by memory and CPU."""
        size = {}
        for s in slots:
            for k, v in self.samples.get(s, {"svc": {}})["svc"].items():
                size.setdefault(k, []).append(v)
        mem = {k: max(x[2] or 0 for x in v) for k, v in size.items()}
        cpu = {k: max(x[0] or 0 for x in v) - min(x[0] or 0 for x in v) for k, v in size.items()}
        top = [max(m.values(), default=0) or 1 for m in (mem, cpu)]
        rest = sorted(size, key=lambda k: -(mem[k] / top[0] + cpu[k] / top[1]))
        u = self.units.get(app, {})
        names = [app, AGENT] + [k for k in u.get("needs", []) + u.get("after", []) if k in size] + rest
        return list(dict.fromkeys(names))[:ENTITIES]

    def journal_read(self, slot):
        if len(self._read) != len(self.read):
            self._read = list(self.read)
            self._slots = {x for a, b in self.read for x in range(a, b)}
        return slot in self._slots

    def starting(self, name, slot):
        """1 while the service is between "starting" and what came of it: a slow start has no line of its own."""
        if name not in self._starting:
            busy, on = set(), None
            for s in sorted(self.logs):
                st = self.logs[s].get(name, {"state": {}})["state"]
                if on is not None and not all(self.journal_read(x) for x in range(on, s)):
                    on = None  # how it ended was not read
                if on is not None and any(k in st for k in ("started", "failed", "not_started", "stopped")):
                    busy.update(range(on, s))
                    on = None
                if "starting" in st and "started" not in st:
                    on = s
            self._starting[name] = busy
        return int(slot in self._starting[name])

    def window(self, end_ms, app, known=None, steps=STEPS):
        """{"entities", "system"[T][S], "entity"[T][E][F], "log"[T][E][L], "state"[T][E][4], "relation"[E][E][2]}"""
        last = end_ms // self.step
        slots = list(range(last - steps, last))
        names = self.pick(slots, app)
        out = {"entities": names, "end_ms": end_ms, "system": [], "entity": [], "log": [], "state": []}
        for s in slots:
            p, c = self.samples.get(s - 1), self.samples.get(s)
            out["system"].append(self._system(p, c))
            out["entity"].append([self._entity(p, c, n) for n in names])
            read = self.journal_read(s)
            log, state = [], []
            for n in names:
                u = self.logs.get(s, {}).get(n, {"n": 0, "w": 0, "tmpl": {}, "state": {}})
                new = None if known is None else sum(c for t, c in u["tmpl"].items() if t not in known.get(n, ()))
                log.append([u["n"], u["w"], new, len(u["tmpl"])] if read else [None] * len(LOG))
                st = [0, 0, 0, self.starting(n, s)]
                for k, count in u["state"].items():
                    if STATES.get(k) is not None:
                        st[STATES[k]] += count
                state.append(st if read else [None] * len(STATE))
            out["log"].append(log)
            out["state"].append(state)
        rel = [self.units.get(n, {}) for n in names]
        out["relation"] = [[[int(b in r.get("needs", ())), int(b in r.get("after", ()))] for b in names] for r in rel]
        return out

    def _system(self, p, c):
        if not c:
            return [None] * len(SYSTEM)
        level = [None if c["mem_available_kb"] is None else c["mem_available_kb"] / 1024,
                 None if c["temp_mc"] is None else c["temp_mc"] / 1000, c["processes"]]
        if not p:
            return [None, None, level[0]] + [None] * 10 + level[1:]
        dt = (c["t"] - p["t"]) / 1000
        busy = wait = None
        if p["cpu"] and c["cpu"] and None not in p["cpu"] + c["cpu"]:
            d = [y - x for x, y in zip(p["cpu"], c["cpu"])]
            ticks = sum(d) or 1
            busy, wait = max(0, 1 - (d[3] + d[4]) / ticks), max(0, d[4] / ticks)
        return [busy, wait, level[0], *[rate(a, b, dt, 1e6) for a, b in zip(p["stall"], c["stall"])],
                total(p["disk"], c["disk"], 0, dt, 2048), total(p["disk"], c["disk"], 1, dt, 2048), total(p["disk"], c["disk"], 2, dt, 1000),
                total(p["net"], c["net"], 0, dt, 1024), total(p["net"], c["net"], 1, dt, 1024), total(p["net"], c["net"], 2, dt, 1),
                rate(p["tcp_resets"], c["tcp_resets"], dt), *level[1:]]

    @staticmethod
    def _entity(p, c, name):
        if not c:
            return [None] * len(ENTITY)
        y = c["svc"].get(name)
        if not y:
            return [None] * (len(ENTITY) - 1) + [0]
        x = p["svc"].get(name) if p else None
        dt = (c["t"] - p["t"]) / 1000 if p else 1
        x = x or [None] * 9
        mib = [None if v is None else v / 1048576 for v in y[2:4]]
        return [rate(x[0], y[0], dt, 1e6), rate(x[1], y[1], dt, 1e6), *mib, rate(x[4], y[4], dt), y[5],
                *[rate(a, b, dt, 1e6) for a, b in zip(x[6:], y[6:])], 1]


def load(files, step_ms=None):
    """Sessions in the order of the files; step_ms: coarser steps than recorded (the last sample of each is kept). A cut-off last line (power loss) is skipped, any other bad line is an error."""
    sessions = {}
    for path in files:
        cur = None
        with open(path) as f:
            lines = f.read().split("\n")
        for i, line in enumerate(lines):
            if not line:
                continue
            try:
                r = json.loads(line)
            except ValueError:
                if i == len(lines) - 1:
                    continue
                raise ValueError(f"{path}:{i + 1}: not JSON")
            if r["k"] == "h":
                if r["format"] != "edgeagent-telemetry/0":
                    raise ValueError(f"{path}: format {r['format']}")
                r["step_ms"] = max(r["step_ms"], step_ms or 0)
                cur = sessions.setdefault((r["boot"], r["step_ms"]), Session(r))
            elif cur is None:
                raise ValueError(f"{path}: no header")
            else:
                cur.add(r)
    return list(sessions.values())


def flat(x):
    if isinstance(x, list):
        for y in x:
            yield from flat(y)
    else:
        yield x


def check(files):
    size = sum(os.path.getsize(f) for f in files)
    bad = 0
    for s in load(files):
        lo, hi = min(s.samples), max(s.samples)
        n = hi - lo + 1
        print(f"boot {s.boot}, step {s.step} ms: {len(s.samples)} of {n} steps ({n * s.step / 3600000:.2f} h), "
              f"journal read for {sum(b - a for a, b in s.read)} steps, {len(s.units)} services known")
        w = s.window((hi + 1) * s.step, "edgeagent-simapp.service", s.templates(), min(STEPS, n))
        for part in ("system", "entity", "log", "state", "relation"):
            v = list(flat(w[part]))
            holes = sum(x is None for x in v)
            wrong = sum(x is not None and (math.isnan(x) or math.isinf(x) or x < 0) for x in v)
            bad += wrong
            print(f"  last window, {part}: {len(v)} values, {holes} holes, {wrong} NaN, infinite or negative")
        for i, k in enumerate(SYSTEM):
            v = [r[i] for r in w["system"] if r[i] is not None]
            print(f"    {k:18}" + (f"{min(v):10.3f} .. {max(v):10.3f}" if v else "   missing"))
        print(f"  size: {size / 1048576:.2f} MiB in {len(files)} file(s), {size / (n * s.step / 86400000) / 1048576:.0f} MiB a day")
    return 1 if bad else 0


def show(files, at, app):
    s = next(s for s in load(files) if min(s.samples) * s.step <= at <= (max(s.samples) + 1) * s.step)
    w = s.window(at, app, s.templates())
    for i, n in enumerate(w["entities"]):
        e, l, st = w["entity"][-1][i], [r[i] for r in w["log"]], [r[i] for r in w["state"]]
        print(f"{i:2} {n:42} " + " ".join("-" if v is None else f"{v:.3g}" for v in e),
              "| lines", sum(x[0] or 0 for x in l), "warnings", sum(x[1] or 0 for x in l), "| starts, stops, failures",
              [sum(x[k] or 0 for x in st) for k in range(3)])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("cmd", choices=("check", "show"))
    ap.add_argument("files", nargs="+")
    ap.add_argument("--at", type=int)
    ap.add_argument("--app", default="edgeagent-simapp.service")
    a = ap.parse_args()
    return check(a.files) if a.cmd == "check" else show(a.files, a.at, a.app)


if __name__ == "__main__":
    sys.exit(main())
