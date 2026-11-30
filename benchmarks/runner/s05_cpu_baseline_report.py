#!/usr/bin/env python3
"""Summarise and check an S05 CPU baseline run (output of s05_cpu_baseline.sh).

Checks (collector correctness against a known load):
  1. System busy_pct tracks the load: |busy - (idle + k/online*100)| <= tol_pp.
  2. Each `yes` process reports ~100 % of one CPU: cpu_pct_core in [--proc-min, --proc-max] (default 90..103).
     The upper slack is measurement granularity, not error: with USER_HZ=100 and a 1 s window one
     tick is ~1 % of a CPU, and per-process stat files are read a few ms apart from /proc/stat.
  3. Exactly k `yes` processes are visible in the top list (with top >= k).
  4. Runs agree: the per-level mean busy_pct of every run is within tol_pp of the overall mean.
Exit status 0 only if every check passes.

  s05_cpu_baseline_report.py RESULTS.jsonl [--tol-pp 5] [--markdown OUT.md]
"""

from __future__ import annotations

import argparse
import json
import sys
from collections import defaultdict


def mean(xs):
    return sum(xs) / len(xs) if xs else float("nan")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("results")
    ap.add_argument("--tol-pp", type=float, default=5.0)
    ap.add_argument("--proc-min", type=float, default=90.0)
    ap.add_argument("--proc-max", type=float, default=103.0)
    ap.add_argument("--markdown")
    a = ap.parse_args()

    rows = [json.loads(line) for line in open(a.results, encoding="utf-8") if line.strip()]
    by_level = defaultdict(list)
    for r in rows:
        by_level[r["load"]].append(r)
    online = next(r["snapshot"]["cpu"]["online"] for r in rows if r["snapshot"]["cpu"]["status"] == "ok")

    failures: list[str] = []
    table = []
    idle = mean([r["snapshot"]["cpu"]["busy_pct"] for r in by_level.get(0, [])]) if 0 in by_level else 0.0
    for k in sorted(by_level):
        rs = by_level[k]
        ok = [r for r in rs if r["snapshot"]["cpu"]["status"] == "ok"]
        busy = [r["snapshot"]["cpu"]["busy_pct"] for r in ok]
        avail = [r["snapshot"]["memory"]["available_kb"] / 1024 for r in ok
                 if r["snapshot"]["memory"]["status"] == "ok" and r["snapshot"]["memory"]["available_kb"]]
        psi = [r["snapshot"]["pressure"]["cpu"]["some"]["avg10"] for r in ok
               if r["snapshot"]["pressure"]["cpu"]["status"] == "ok"]
        yes_pct, yes_counts = [], []
        for r in ok:
            procs = r["snapshot"]["processes"]
            if procs["status"] != "ok":
                continue
            ys = [p for p in procs["top"] if p["comm"] == "yes"]
            yes_counts.append(len(ys))
            yes_pct += [p["cpu_pct_core"] for p in ys]
        expected = min(100.0, idle + k / online * 100.0) if k else idle
        err = mean(busy) - expected
        if len(ok) != len(rs):
            failures.append(f"load {k}: {len(rs) - len(ok)} samples with cpu status != ok")
        if k and abs(err) > a.tol_pp:
            failures.append(f"load {k}: busy {mean(busy):.1f} % vs expected {expected:.1f} % (err {err:+.1f} pp)")
        if k and yes_pct and not all(a.proc_min <= p <= a.proc_max for p in yes_pct):
            failures.append(f"load {k}: yes cpu_pct_core outside {a.proc_min:g}..{a.proc_max:g}: "
                            f"min {min(yes_pct):.1f} max {max(yes_pct):.1f}")
        if k and k <= 8 and any(c != k for c in yes_counts):
            failures.append(f"load {k}: visible yes processes {sorted(set(yes_counts))} != {k}")
        runs = defaultdict(list)
        for r in ok:
            runs[r["run"]].append(r["snapshot"]["cpu"]["busy_pct"])
        run_means = {run: mean(v) for run, v in runs.items()}
        spread = max(run_means.values()) - min(run_means.values()) if run_means else 0.0
        if spread > a.tol_pp:
            failures.append(f"load {k}: run means differ by {spread:.1f} pp")
        table.append({
            "load": k, "samples": len(ok), "busy_mean": mean(busy), "busy_min": min(busy), "busy_max": max(busy),
            "expected": expected, "err_pp": err, "run_spread_pp": spread,
            "yes_pct_mean": mean(yes_pct) if yes_pct else None,
            "yes_pct_min": min(yes_pct) if yes_pct else None,
            "yes_pct_max": max(yes_pct) if yes_pct else None,
            "mem_avail_mib": mean(avail), "psi_cpu_some_avg10_mean": mean(psi) if psi else None,
        })

    lines = [
        f"S05 CPU baseline: {len(rows)} samples, {online} CPUs online, system tolerance ±{a.tol_pp} pp, "
        f"per-process {a.proc_min:g}..{a.proc_max:g} %core",
        "",
        "| `yes` procs | samples | busy % mean (min–max) | expected % | error pp | run spread pp | `yes` %core mean (min–max) | MemAvailable MiB | PSI cpu some avg10 |",
        "|---|---|---|---|---|---|---|---|---|",
    ]
    for t in table:
        yp = (f"{t['yes_pct_mean']:.1f} ({t['yes_pct_min']:.1f}–{t['yes_pct_max']:.1f})"
              if t["yes_pct_mean"] is not None else "—")
        psi = f"{t['psi_cpu_some_avg10_mean']:.2f}" if t["psi_cpu_some_avg10_mean"] is not None else "—"
        lines.append(f"| {t['load']} | {t['samples']} | {t['busy_mean']:.2f} ({t['busy_min']:.2f}–{t['busy_max']:.2f}) | "
                     f"{t['expected']:.2f} | {t['err_pp']:+.2f} | {t['run_spread_pp']:.2f} | {yp} | "
                     f"{t['mem_avail_mib']:.0f} | {psi} |")
    lines.append("")
    lines.append("Result: " + ("PASS" if not failures else "FAIL"))
    lines += [f"- {f}" for f in failures]
    text = "\n".join(lines)
    print(text)
    if a.markdown:
        with open(a.markdown, "w", encoding="utf-8") as f:
            f.write(text + "\n")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
