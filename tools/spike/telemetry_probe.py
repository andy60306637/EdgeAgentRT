#!/usr/bin/env python3
"""Telemetry sampling, a prototype of docs/design/telemetry-format.md (S0). Reads only.

  telemetry_probe.py record --seconds 60 [--step 5] --out FILE.jsonl   on the board: one raw record per step, and its cost
  telemetry_probe.py check FILE.jsonl                                  builds the tensors; shape, holes, size

Raw records hold counters as read, with names. Rates, scaling and the fixed shape are made afterwards, so the
shape can change without recording again. Stdlib only.
"""
import argparse
import glob
import json
import math
import os
import sys
import time

CG = "/sys/fs/cgroup"
SLICE = CG + "/system.slice"
ENTITIES = 16
ENTITY_FEATURES = ("cpu_cores", "cpu_system_cores", "anon_mib", "file_mib", "majfault_s", "tasks", "stall_cpu", "stall_memory",
                   "stall_io", "present")
SYSTEM_FEATURES = ("cpu_busy", "cpu_iowait", "mem_available_mib", "stall_cpu", "stall_memory", "stall_io", "disk_read_mib_s",
                   "disk_write_mib_s", "disk_busy", "net_rx_kib_s", "net_tx_kib_s", "net_errors_s", "tcp_resets_s", "temp_max_c",
                   "processes")


def read(path):
    try:
        with open(path) as f:
            return f.read()
    except (OSError, TypeError):  # TypeError: a thermal zone that is powered off answers EAGAIN
        return None


def pairs(text):
    out = {}
    for line in (text or "").splitlines():
        p = line.split()
        if len(p) >= 2 and p[1].lstrip("-").isdigit():
            out[p[0].rstrip(":")] = int(p[1])
    return out


def stall_us(path):
    text = read(path)
    if not text:
        return None
    return int(text.split("\n", 1)[0].rsplit("total=", 1)[1])


def number(path):
    text = read(path)
    return int(text) if text and text.strip().lstrip("-").isdigit() else None


def sample():
    s = {"t_ms": time.monotonic_ns() // 1000000, "services": {}}
    s["cpu"] = [int(x) for x in read("/proc/stat").split("\n", 1)[0].split()[1:]]
    m = pairs(read("/proc/meminfo"))
    s["mem_available_kb"] = m.get("MemAvailable")
    s["stall"] = {k: stall_us(f"/proc/pressure/{k}") for k in ("cpu", "memory", "io")}
    s["disks"] = {}
    for line in (read("/proc/diskstats") or "").splitlines():
        p = line.split()
        if p[2].startswith(("nvme", "mmcblk", "sd")) and os.path.exists(f"/sys/block/{p[2]}"):
            s["disks"][p[2]] = [int(p[5]), int(p[9]), int(p[12])]  # sectors read, written, ms busy
    s["net"] = {}
    for line in (read("/proc/net/dev") or "").splitlines()[2:]:
        name, rest = line.split(":", 1)
        p = rest.split()
        if name.strip() != "lo":
            s["net"][name.strip()] = [int(p[0]), int(p[8]), int(p[2]) + int(p[3]) + int(p[10]) + int(p[11])]
    tcp = [l.split() for l in (read("/proc/net/snmp") or "").splitlines() if l.startswith("Tcp:")]
    s["tcp_out_rsts"] = int(dict(zip(tcp[0], tcp[1]))["OutRsts"]) if len(tcp) == 2 else None
    temps = [number(p) for p in glob.glob("/sys/class/thermal/thermal_zone*/temp")]
    s["temp_max_mc"] = max((t for t in temps if t is not None), default=None)
    s["processes"] = sum(d.isdigit() for d in os.listdir("/proc"))
    for d in glob.glob(SLICE + "/*.service"):
        mem, cpu = pairs(read(d + "/memory.stat")), pairs(read(d + "/cpu.stat"))
        s["services"][os.path.basename(d)] = {
            "usage_us": cpu.get("usage_usec"), "system_us": cpu.get("system_usec"), "anon": mem.get("anon"), "file": mem.get("file"),
            "majfault": mem.get("pgmajfault"), "tasks": number(d + "/pids.current"),
            "stall": [stall_us(f"{d}/{k}.pressure") for k in ("cpu", "memory", "io")]}
    return s


def record(a):
    n = a.seconds // a.step + 1
    took, cpu0, t0 = [], time.process_time(), time.monotonic()
    with open(a.out, "w") as f:
        for i in range(n):
            time.sleep(max(0, t0 + i * a.step - time.monotonic()))
            b = time.monotonic()
            f.write(json.dumps(sample(), separators=(",", ":")) + "\n")
            took.append((time.monotonic() - b) * 1000)
    cpu = (time.process_time() - cpu0) * 1000 / n
    print(f"{n} samples, median {sorted(took)[n // 2]:.1f} ms, max {max(took):.1f} ms, CPU {cpu:.1f} ms a sample = "
          f"{cpu / (a.step * 10):.2f} % of one core at {a.step} s; {os.path.getsize(a.out) // n} bytes a sample; "
          f"RSS {pairs(read('/proc/self/status')).get('VmHWM', 0) // 1024} MiB")


def rate(a, b, dt, scale=1.0):
    """None when a value is missing or the counter went back (the service was started again)."""
    return None if a is None or b is None or b < a else (b - a) / dt / scale


def build(recs, first=()):
    """(system [T][S], entity [T][E][F], names); None marks a hole, kept apart from 0."""
    peak = {}
    for r in recs:
        for k, v in r["services"].items():
            peak[k] = max(peak.get(k, 0), (v["anon"] or 0) + (v["usage_us"] or 0))
    names = list(first) + [k for k in sorted(peak, key=lambda k: -peak[k]) if k not in first]
    names = names[:ENTITIES]
    system, entity = [], []
    for p, c in zip(recs, recs[1:]):
        dt = (c["t_ms"] - p["t_ms"]) / 1000
        d = [y - x for x, y in zip(p["cpu"], c["cpu"])]
        total = sum(d[:8]) or 1
        pair = lambda key, i: [(p[key][k][i], c[key][k][i]) for k in c[key] if k in p[key]]  # noqa: E731
        add = lambda key, i, scale: sum(max(0, y - x) for x, y in pair(key, i)) / dt / scale  # noqa: E731
        system.append([1 - (d[3] + d[4]) / total, d[4] / total, c["mem_available_kb"] / 1024,
                       *[rate(p["stall"][k], c["stall"][k], dt, 1e6) for k in ("cpu", "memory", "io")],
                       add("disks", 0, 2048), add("disks", 1, 2048), add("disks", 2, 1000),
                       add("net", 0, 1024), add("net", 1, 1024), add("net", 2, 1), rate(p["tcp_out_rsts"], c["tcp_out_rsts"], dt),
                       None if c["temp_max_mc"] is None else c["temp_max_mc"] / 1000, c["processes"]])
        row = []
        for n in names:
            x, y = p["services"].get(n), c["services"].get(n)
            if not y:
                row.append([None] * (len(ENTITY_FEATURES) - 1) + [0])
                continue
            x = x or dict.fromkeys(y, None) | {"stall": [None] * 3}
            mib = lambda v: None if v is None else v / 1048576  # noqa: E731
            row.append([rate(x["usage_us"], y["usage_us"], dt, 1e6), rate(x["system_us"], y["system_us"], dt, 1e6), mib(y["anon"]),
                        mib(y["file"]), rate(x["majfault"], y["majfault"], dt), y["tasks"],
                        *[rate(i, j, dt, 1e6) for i, j in zip(x["stall"], y["stall"])], 1])
        entity.append(row)
    return system, entity, names


def check(a):
    recs = [json.loads(l) for l in open(a.file)]
    system, entity, names = build(recs, ("edgeagent-simapp.service", "agentd.service"))
    flat = [v for r in system for v in r], [v for t in entity for e in t for v in e]
    print(f"system {len(system)}x{len(system[0])}, entity {len(entity)}x{len(entity[0])}x{len(entity[0][0])}; "
          f"holes {sum(v is None for v in flat[0])}/{len(flat[0])} and {sum(v is None for v in flat[1])}/{len(flat[1])}; "
          f"services seen {len({k for r in recs for k in r['services']})}, used {len(names)}")
    bad = [v for f in flat for v in f if v is not None and (math.isnan(v) or math.isinf(v) or v < 0)]
    print(f"NaN, infinite or negative: {len(bad)}")
    for k, col in zip(SYSTEM_FEATURES, zip(*system)):
        v = [x for x in col if x is not None]
        print(f"  {k:20}" + (f"{min(v):10.3f} .. {max(v):10.3f}" if v else "       missing"))
    for e, n in enumerate(names[:4]):
        print(f"  {n}: " + ", ".join(f"{k} {entity[-1][e][j]:.3g}" for j, k in enumerate(ENTITY_FEATURES) if entity[-1][e][j] is not None))


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("record")
    r.add_argument("--seconds", type=int, default=60)
    r.add_argument("--step", type=int, default=5)
    r.add_argument("--out", required=True)
    c = sub.add_parser("check")
    c.add_argument("file")
    a = ap.parse_args()
    return record(a) if a.cmd == "record" else check(a)


if __name__ == "__main__":
    sys.exit(main())
