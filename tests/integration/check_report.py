#!/usr/bin/env python3
"""Run agentd on an event with a (mock) worker and assert on the task report and trace.

  check_report.py AGENTD EVENT [--worker CMD] [--expect-outcome X] [--expect-source X]
                  [--expect-fallback X] [--expect-note RULE] [--agentd-arg ARG ...]
"""
import argparse
import json
import os
import subprocess
import sys
import tempfile


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("agentd")
    ap.add_argument("event")
    ap.add_argument("--worker")
    ap.add_argument("--expect-outcome")
    ap.add_argument("--expect-source")
    ap.add_argument("--expect-fallback")
    ap.add_argument("--expect-note", action="append", default=[])
    ap.add_argument("--expect-grounding", help="grounding status every hypothesis must have")
    ap.add_argument("--expect-worker-after-tools", action="store_true",
                    help="the worker must start only after the first tool finished (lazy start)")
    ap.add_argument("--expect-no-worker", action="store_true",
                    help="the worker must never start and no reasoning request may be sent")
    ap.add_argument("--agentd-arg", action="append", default=[])
    ap.add_argument("--burn", action="store_true",
                    help="run one `yes` burner during the task so CPU evidence has a clear culprit")
    a = ap.parse_args()

    with tempfile.TemporaryDirectory() as tmp:
        trace = os.path.join(tmp, "trace.jsonl")
        cmd = [a.agentd, "--event", a.event, "--trace", trace] + a.agentd_arg
        if a.worker:
            cmd += ["--worker", a.worker]
        burner = subprocess.Popen(["yes"], stdout=subprocess.DEVNULL) if a.burn else None
        try:
            proc = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
        finally:
            if burner:
                burner.kill()
                burner.wait()
        if proc.returncode != 0:
            print(proc.stderr, file=sys.stderr)
            print(f"agentd exited {proc.returncode}", file=sys.stderr)
            return 1
        report = json.loads(proc.stdout)
        records = [json.loads(line) for line in open(trace, encoding="utf-8")]

    errors = []

    def expect(cond: bool, what: str) -> None:
        if not cond:
            errors.append(what)

    expect(report.get("type") == "task_report", "type is task_report")
    if a.expect_outcome:
        expect(report.get("outcome") == a.expect_outcome, f"outcome {report.get('outcome')} != {a.expect_outcome}")
    if a.expect_source:
        expect(report.get("diagnosis_source") == a.expect_source,
               f"diagnosis_source {report.get('diagnosis_source')} != {a.expect_source}")
    if a.expect_fallback:
        expect(report.get("fallback_reason") == a.expect_fallback,
               f"fallback_reason {report.get('fallback_reason')} != {a.expect_fallback}")
    rules = [n.get("rule") for n in report.get("policy_notes", [])]
    for r in a.expect_note:
        expect(r in rules, f"policy note {r} missing (have {rules})")

    if a.expect_grounding:
        for h in report.get("hypotheses", []):
            got = (h.get("grounding") or {}).get("status")
            expect(got == a.expect_grounding, f"grounding {got} != {a.expect_grounding} for {h.get('cause')!r}")

    if a.expect_worker_after_tools:
        started = [r for r in records if r.get("kind") == "worker_started"]
        tools_done = [r for r in records if r.get("kind") == "tool"]
        expect(len(started) == 1, f"exactly one worker_started record (got {len(started)})")
        if started and tools_done:
            expect(started[0]["mono_ms"] >= tools_done[0]["mono_ms"], "worker started before the first tool finished")

    if a.expect_no_worker:
        expect(not any(r.get("kind") in ("worker_started", "request") for r in records),
               "no worker start and no reasoning request")
        expect((report.get("counters") or {}).get("worker_exchanges") == 0, "zero worker exchanges")

    # Invariants for every run.
    expect(isinstance(report.get("observed_facts"), list) and len(report["observed_facts"]) >= 1,
           "report has observed_facts")
    ids = {o["evidence_id"] for o in report.get("observations", []) if o.get("status") == "ok"}
    expect(len(report.get("observations", [])) >= 1, "at least one tool ran")
    for h in report.get("hypotheses", []):
        for e in h.get("evidence_ids", []):
            expect(e in ids, f"hypothesis cites unknown evidence {e}")
    kinds = [r.get("kind") for r in records]
    expect(kinds[:1] == ["task_started"], "trace starts with task_started")
    expect("task_finished" in kinds, "trace has task_finished")
    expect(all(r.get("correlation_id") == report.get("correlation_id") for r in records),
           "every task record carries the correlation id")
    t = [r["t_ms"] for r in records if "t_ms" in r]
    expect(t == sorted(t), "trace t_ms is monotonic")

    if errors:
        print(json.dumps(report, indent=1, ensure_ascii=False), file=sys.stderr)
        for e in errors:
            print("FAIL:", e, file=sys.stderr)
        return 1
    print(f"ok: outcome={report['outcome']} source={report['diagnosis_source']} "
          f"fallback={report.get('fallback_reason', '-')} notes={rules}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
