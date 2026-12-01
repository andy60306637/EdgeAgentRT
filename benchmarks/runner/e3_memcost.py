#!/usr/bin/env python3
"""Post-hoc memory cost for E3/E3b runs (added after E3b, not pre-registered).

Why: `llm_mib_mean` in e3_summary.py is the model unit's cgroup memory.current. A start with the
GGUF already in the page cache (any start after the first in a run) charges only ~230 MiB to the
new cgroup, because the file pages stay charged to the parent. The model then costs ~1.6 GB of
MemAvailable while the column shows ~230 MiB, so the column understates the model memory of any
arm that restarts the model.

Two estimates instead, one from below and one from above:
  loaded_est  = loaded_frac x FOOTPRINT. Time loaded (cgroup > 100 MiB, which warm starts still pass)
                times the measured footprint. Leaves out the cache that stays after an unload.
  avail_cost  = IDLE_REF - avail_mean. MemAvailable given up against the idle board. Counts that
                cache (~480 MiB after the first unload) as a cost; whether a workload under pressure
                gets it back is E4's question.
IDLE_REF is the median MemAvailable of the first 5 samples over the managed runs (unloaded at t0).
Samples after the trace's duration_s are left out, as in e3_summary.py.

Usage: e3_memcost.py --traces FILE [--traces FILE...] DIR [DIR...]
"""
import argparse
import glob
import json
import os
import statistics

FOOTPRINT_MIB = 1611  # T06: MemAvailable 3356 -> 1745 MiB with the model loaded (ADR-04)
RESIDENT_MIB = 100    # as in e3_summary.py


def runs(dirs):
    for d in dirs:
        for f in sorted(glob.glob(os.path.join(d, "*.json"))):
            with open(f) as fh:
                x = json.load(fh)
            if isinstance(x, dict) and "samples" in x:
                yield x


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--traces", action="append", required=True)
    ap.add_argument("dirs", nargs="+")
    a = ap.parse_args()
    duration = {}
    for t in a.traces:
        with open(t) as fh:
            duration.update({k: v["duration_s"] for k, v in json.load(fh)["traces"].items()})
    rs = [r for r in runs(a.dirs) if r["trace"] in duration]
    for r in rs:
        r["samples"] = [v for v in r["samples"] if v[0] <= duration[r["trace"]]]
    idle = statistics.median(statistics.median(s[2] for s in r["samples"][:5]) for r in rs if r["arm"] != "R")
    print(f"IDLE_REF {idle:.0f} MiB, FOOTPRINT {FOOTPRINT_MIB} MiB\n")
    print("| trace | arm | loaded_frac | loaded_est | avail_cost |")
    print("|---|---|---|---|---|")
    for r in rs:
        s = r["samples"]
        frac = sum(1 for v in s if v[1] > RESIDENT_MIB) / len(s)
        cost = idle - statistics.mean(v[2] for v in s)
        print(f"| {r['trace']} | {r['arm']} | {frac:.3f} | {frac * FOOTPRINT_MIB:.0f} | {cost:.0f} |")


if __name__ == "__main__":
    main()
