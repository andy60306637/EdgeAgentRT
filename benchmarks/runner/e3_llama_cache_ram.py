#!/usr/bin/env python3
"""E3-lite: llama-server memory growth vs --cache-ram, by replaying real agent requests.

The E2 v2 run showed llama-server RSS growing from 411 to 848 MiB over ~140 requests.
This replays the reasoning requests of recorded E2 model-condition traces against a
running llama-server and samples, after every request:

  - llama-server VmRSS / RssAnon / RssFile (/proc/PID/status)
  - system MemAvailable (/proc/meminfo; on Jetson this also reflects GPU allocations,
    because CPU and GPU share DRAM)
  - request latency and a fingerprint of the model's answer (to check that a cache
    setting does not change results; temperature 0, fixed seed)

Requests are reconstructed approximately from the trace: the event, the tool results
recorded before the request, the phase, and the most recent rejection (rule + detail).
That is enough to reproduce realistic prompt sizes and variety, which is what drives
the prompt cache; it is not a bit-exact replay.

Run on the device (stdlib only; needs ai_worker on PYTHONPATH):
  python3 benchmarks/runner/e3_llama_cache_ram.py --traces DIR --label default --out OUT.jsonl
"""

from __future__ import annotations

import argparse
import glob
import hashlib
import json
import os
import subprocess
import sys
import time

from ai_worker.planner import LlmPlanner


def reconstruct(trace_path: str) -> list[dict]:
    records = [json.loads(line) for line in open(trace_path, encoding="utf-8") if line.strip()]
    event = next((r["event"] for r in records if r.get("kind") == "task_started"), {})
    task_id = next((r["task_id"] for r in records if r.get("task_id")), "task-1")
    out = []
    for i, r in enumerate(records):
        if r.get("kind") != "request":
            continue
        before = records[:i]
        observations = [{"evidence_id": t["evidence_id"], "tool": t["tool"], "status": t["status"],
                         "data": t.get("data") or {}} for t in before if t.get("kind") == "tool"]
        rejection = None
        for p in reversed(before):
            if p.get("kind") == "request":
                break  # only a rejection since the previous request carries over
            if p.get("kind") == "policy" and p.get("detail") and p.get("rule") != "rule_first_evidence":
                rejection = {"tool": "diagnosis", "arguments": {}, "reason": p["rule"], "detail": p["detail"]}
                break
        ctx = {"event": event, "phase": r["phase"], "monitor_event": True, "observations": observations}
        if rejection:
            ctx["last_rejection"] = rejection
        out.append({"version": 1, "type": "reasoning_request", "task_id": task_id, "step": r["step"],
                    "budget": {"deadline_ms": 60000}, "context": ctx})
    return out


def proc_status(pid: int) -> dict:
    vals = {}
    with open(f"/proc/{pid}/status") as f:
        for line in f:
            k, _, v = line.partition(":")
            if k in ("VmRSS", "RssAnon", "RssFile"):
                vals[k] = int(v.split()[0])
    return vals


def mem_available_kb() -> int:
    with open("/proc/meminfo") as f:
        for line in f:
            if line.startswith("MemAvailable:"):
                return int(line.split()[1])
    return -1


def server_pid() -> int:
    out = subprocess.run(["pidof", "llama-server"], capture_output=True, text=True).stdout.split()
    if len(out) != 1:
        sys.exit(f"expected exactly one llama-server, found {out}")
    return int(out[0])


def fingerprint(reply: dict) -> str:
    keep = {k: reply.get(k) for k in ("type", "tool", "arguments", "hypotheses", "code")}
    return hashlib.sha256(json.dumps(keep, sort_keys=True).encode()).hexdigest()[:12]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--traces", required=True, help="directory with *.model.jsonl traces")
    ap.add_argument("--url", default="http://127.0.0.1:8080")
    ap.add_argument("--passes", type=int, default=2)
    ap.add_argument("--label", required=True)
    ap.add_argument("--out", required=True)
    a = ap.parse_args()

    requests = []
    for path in sorted(glob.glob(os.path.join(a.traces, "*.model.jsonl"))):
        requests.extend(reconstruct(path))
    if not requests:
        sys.exit("no requests reconstructed")
    planner = LlmPlanner(a.url)
    pid = server_pid()
    with open(a.out, "w", encoding="utf-8") as f:
        def sample(n: int, extra: dict) -> None:
            row = {"label": a.label, "n": n, "mem_available_kb": mem_available_kb(), **proc_status(pid), **extra}
            f.write(json.dumps(row) + "\n")
            f.flush()

        sample(0, {"phase": "start"})
        n = 0
        for p in range(a.passes):
            for req in requests:
                n += 1
                t0 = time.monotonic()
                reply = planner.decide(req)
                ms = int((time.monotonic() - t0) * 1000)
                sample(n, {"pass": p + 1, "step": req["step"], "phase": req["context"]["phase"],
                           "prompt_chars": len(json.dumps(planner.messages(req["context"]))),
                           "latency_ms": ms, "reply_type": reply.get("type"), "fp": fingerprint(reply)})
        print(f"=== E3 {a.label} DONE {n} requests", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
