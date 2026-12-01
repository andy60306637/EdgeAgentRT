#!/usr/bin/env python3
"""Summarise E3 runs (benchmarks/runner/e3_lifecycle.py output). Metric definitions are the ones
pre-registered in docs/experiments/2026-12-01-e3-lifecycle-baselines.md.

  e3_summary.py DIR [--traces benchmarks/scenarios/e3_traces.json]
"""

from __future__ import annotations

import argparse
import glob
import json
import math
import os

RESIDENT_MIB = 100  # the model unit counts as loaded above this cgroup memory


def pct(values: list[float], p: float) -> float | None:
    """Nearest-rank percentile."""
    if not values:
        return None
    v = sorted(values)
    return v[max(0, math.ceil(p / 100 * len(v)) - 1)]


def summarise(run: dict, duration_s: float) -> dict:
    s = [x for x in run["samples"] if x[0] <= duration_s]
    llm = [x[1] for x in s]
    avail = [x[2] for x in s]
    power = [x[3] for x in s if x[3] is not None]
    by_id = {r.get("event_id"): r for r in run["reports"]}
    lat, model_used, absorbed, lost = [], 0, 0, 0
    # E3b: an event merged into a queued one with the same type and resource has no report of its
    # own. Its latency is that of the report that covered it: the earliest one on the same resource,
    # written after the event arrived, whose event was dequeued with coalesced > 0 (agentd trace).
    merged = {m.get("event_id") for m in run["model_trace"]
              if m.get("kind") == "event_dequeued" and m.get("coalesced", 0) > 0}
    resource = {e["event_id"]: e.get("resource") for e in run["injected"]}
    for e in run["injected"]:
        r = by_id.get(e["event_id"])
        if r is None:
            cover = sorted((x["_written_s"] for x in run["reports"] if x.get("event_id") in merged
                            and x.get("resource_id") == e.get("resource") and x["_written_s"] > e["t"]))
            if not cover or e.get("resource") is None:
                lost += 1
                continue
            absorbed += 1
            lat.append(cover[0] - e["t"])
            continue
        lat.append(r["_written_s"] - e["t"])
    starts = [m for m in run["model_trace"] if m.get("kind") == "model_acquire" and m.get("action") == "started"]
    denied = [m for m in run["model_trace"] if m.get("kind") == "model_acquire" and m.get("action") not in
              ("started", "reused", "adopted")]
    for r in run["reports"]:
        if r.get("counters", {}).get("worker_exchanges", 0) > 0:
            model_used += 1
    return {
        "run": run["run"], "trace": run["trace"], "arm": run["arm"],
        "events": len(run["injected"]), "reports": len(run["reports"]), "model_used": model_used,
        "absorbed": absorbed, "lost": lost,
        "llm_mib_mean": round(sum(llm) / len(llm), 1) if llm else None,
        "loaded_frac": round(sum(1 for v in llm if v > RESIDENT_MIB) / len(llm), 3) if llm else None,
        "avail_mean": round(sum(avail) / len(avail)) if avail else None,
        "avail_min": min(avail) if avail else None,
        "cold_starts": len(starts),
        "start_ms_mean": round(sum(m.get("ms", 0) for m in starts) / len(starts)) if starts else None,
        "not_acquired": len(denied),
        "lat_p50": round(pct(lat, 50), 1) if lat else None,
        "lat_p95": round(pct(lat, 95), 1) if lat else None,
        "lat_max": round(max(lat), 1) if lat else None,
        "power_mw": round(sum(power) / len(power)) if power else None,
    }


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("dir")
    ap.add_argument("--traces", default=os.path.join(os.path.dirname(__file__), "..", "scenarios", "e3_traces.json"))
    a = ap.parse_args()
    with open(a.traces) as f:
        spec = json.load(f)["traces"]
    rows = []
    for path in sorted(glob.glob(os.path.join(a.dir, "*.json"))):
        with open(path) as f:
            run = json.load(f)
        if not isinstance(run, dict) or run.get("trace") not in spec:  # summary.json, other traces
            continue
        rows.append(summarise(run, spec[run["trace"]]["duration_s"]))
    order = {"R": 0, "D0": 1, "Q0": 2, "D60": 3, "D300": 4, "A": 5}
    rows.sort(key=lambda r: (list(spec).index(r["trace"]), order.get(r["arm"], 9)))
    cols = ["trace", "arm", "events", "reports", "absorbed", "lost", "model_used", "llm_mib_mean", "loaded_frac", "avail_mean", "avail_min",
            "cold_starts", "start_ms_mean", "not_acquired", "lat_p50", "lat_p95", "lat_max", "power_mw"]
    print("| " + " | ".join(cols) + " |")
    print("|" + "---|" * len(cols))
    for r in rows:
        print("| " + " | ".join("" if r[c] is None else str(r[c]) for c in cols) + " |")
    with open(os.path.join(a.dir, "summary.json"), "w") as f:
        json.dump(rows, f, indent=1)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
