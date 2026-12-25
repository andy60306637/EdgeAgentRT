#!/usr/bin/env python3
"""Text fact sheet, a prototype (S0, docs/experiments/2026-12-26-s0-fact-sheet.md).

A small model compares numbers, orders events and notices what is missing badly. This does it for the model,
deterministically, from the evidence a report already has, and writes sentences. It is the control arm for the
telemetry encoder: the encoder has to beat this, not raw numbers as text.

  fact_sheet.py serve --fd 3 --llm-url URL --records R.jsonl --arm plain|facts   the worker of edgeagent-c1-replay
  fact_sheet.py e2 --trace DIR --llm-url URL --arm plain|facts [--usual FILE]    recorded E2 cases (NAME.fixed.jsonl)
  fact_sheet.py show --records R.jsonl                                           print the sheets
  fact_sheet.py score --records R.jsonl --replay OUT.jsonl                       names the decisive thing? blames a decoy?

Stdlib only; run with the repository in PYTHONPATH.
"""
import argparse
import glob
import json
import os
import re
import socket
import sys

from ai_worker.__main__ import serve
from ai_worker.planner import LlmPlanner

MAX_FACTS = 14
MAX_CHARS = 220
OWN = {"llama-server", "agentd", "python3"}
RULE = """- facts: sentences agentd computed from the evidence: what changed since the normal state, what came first,
  what was not seen, and how a value compares with normal. Read them first. A change explains the event only if
  it fits the other facts; if none fits, say so.
"""
SYSTEMD = {
    "notify_refused": "systemd ignored the application's ready and watchdog messages, because they did not come from the unit's main process",
    "start_limit": "systemd refused to start the unit again (too many starts)",
    "watchdog_timeout": "systemd killed the unit: no watchdog message in time",
    "start_timeout": "systemd stopped the unit: it did not report ready in time",
    "control_process_failed": "a command that runs before the application (ExecStartPre or similar) failed; the application itself did not run",
    "main_process_failed": "the application's process ended with an error",
    "dependency_failed": "a unit this one needs failed",
}


# Does the cause name the thing that was changed (H10: what the peer did)? Written before any run with the sheet.
NAMES = {
    "H01": r"(?i)byte order mark|\bBOM\b", "H02": r"listen_address", "H03": r"conn_idle", "H04": r"data_dir|ProtectSystem",
    "H05": r"/mnt/secure|(?i:tls\b.*(link|not exist|missing|gone))", "H06": r"ExecStart|50-console-log|\btee\b|(?i:main process)",
    "H07": r"PrivateTmp|50-hardening", "H08": r"log-housekeeping|killall", "H09": r"port-monitor", "H10": r"(?i)requests? (have |has )?stopped",
    "H11": r"log4cplus|rootLogger", "H12": r"line 26|(?i:newline|cut short|half)|StartLimit",
}
DECOY = r"60-site|EDGEAGENT_SITE|cw-test|EDGEAGENT_CW_TEST"


def base(path):
    return path.rsplit("/", 1)[-1]


def clip(text, n=MAX_CHARS):
    text = " ".join(str(text).split())
    return text if len(text) <= n else text[:n - 3] + "..."


def data(observations, tool):
    return [o["data"] for o in observations if o.get("tool") == tool and isinstance(o.get("data"), dict)]


def change_facts(cfg):
    """(sentence, the new values it names) for each difference from the snapshot."""
    out = []

    def settings(where, changes, total):
        for c in changes[:4]:
            if c.get("masked"):
                out.append((f"Changed since the normal state: {where}: {c['key']} (value hidden).", [c["key"]]))
                continue
            was, now = c.get("was"), c.get("now")
            what = (f"{c['key']} = {now} was added" if was is None else f"{c['key']} was removed (it was {was})" if now is None
                    else f"{c['key']} is now {now}, it was {was}")
            out.append((f"Changed since the normal state: {where}: {what}.", [v for v in (now, was) if v]))
        if total > 4:
            out.append((f"{where}: {total - 4} more settings changed.", []))

    for f in cfg.get("app_config", []):
        name = base(f["file"])
        if f.get("changed_after_run_start"):
            out.append((f"{name} was written after the investigated run started, so that run used other settings.", []))
        if f.get("new_file"):
            out.append((f"Changed since the normal state: the file {name} exists now; it did not before.", [name]))
        for n in f.get("notes", []):
            out.append((f"{name}: {n}.", []))
        settings(name, f.get("changes", []), f.get("changes_total", len(f.get("changes", []))))
    for p in cfg.get("private_files", []):
        state = "is gone" if p.get("status") == "absent" else (
            f"is now a link to {p.get('target')}, which does not exist" if p.get("target_exists") is False else "changed")
        out.append((f"Changed since the normal state: {p['path']} {state}.", [p["path"], p.get("target") or ""]))
    for u in cfg.get("unit_files", []):
        files = ", ".join(base(x) for x in u.get("added_files", []))
        settings(u["unit"] + (f" (drop-in {files} added)" if files else ""), u.get("changes", []),
                 u.get("changes_total", len(u.get("changes", []))))
    for u in cfg.get("new_units", []):
        run = f"; it runs {u['exec'][0]}" if u.get("exec") else f"; it triggers {u['when']}" if u.get("when") else ""
        out.append((f"New since the normal state: {u['unit']}{run}.", re.findall(r"[\w./-]{6,}", " ".join(u.get("exec", [])))))
    return out


def anomaly_facts(event, observations):
    facts = []
    dev = (data(observations, "get_app_log_deviation") or [{}])[0]
    check = dev.get("check") or {}
    devs = check.get("deviations", [])
    novel = sorted((d for d in devs if d.get("kind") == "novel"), key=lambda d: d.get("first_ms", 0))
    abnormal = [d.get("example", "") for d in novel]
    for cfg in data(observations, "get_unit_config")[:1]:
        for sentence, values in change_facts(cfg):
            hit = next((l for l in abnormal for v in values if len(v) >= 5 and v in l), None)
            facts.append(sentence)
            if hit:
                facts.append(f"That value also appears in a log line normal runs do not have: {clip(hit, 150)}")
        if cfg.get("snapshot", {}).get("status") == "ok" and not facts:
            facts.append("Nothing changed in the configuration, the unit files or the units since the normal state.")
        for m in cfg.get("systemd_messages", []):
            if m["kind"] in SYSTEMD:
                times = f" ({m['count']} times)" if m["count"] > 1 else ""
                facts.append(SYSTEMD[m["kind"]][0].upper() + SYSTEMD[m["kind"]][1:] + times + ".")
        if any(re.search(r"Read-only|Permission denied|Operation not permitted", l) for l in abnormal):
            e = cfg.get("effective", {})
            facts.append(f"The unit's sandbox: ProtectSystem={e.get('ProtectSystem') or 'no'}, ReadWritePaths="
                         f"{e.get('ReadWritePaths') or '(none)'}; other paths are read-only for the application.")
    shown = []
    for d in ([novel[0]] if novel else []) + [d for d in novel if d.get("level") in ("error", "warn")][:1]:
        if d not in shown:
            shown.append(d)
            facts.append(f"{'First' if len(shown) == 1 else 'An error'} log line that normal runs do not have, "
                         f"{d.get('first_ms', 0) / 1000:.1f} s after the start: {clip(d.get('example', ''), 160)}")
    for d in devs:
        if d.get("kind") == "spine_stopped":
            nxt = (d.get("next_expected") or [d.get("template", "")])[0]
            facts.append(f"Not seen: the next normal step, {clip(nxt, 110)}, and {max(0, d.get('missing_steps', 1) - 1)} later ones.")
        elif d.get("kind") == "spine_missing":
            facts.append(f"Not seen, although later steps were: {clip(d.get('template', ''), 110)}")
        elif d.get("kind") == "value_out_of_range" and isinstance(d.get("baseline"), list):
            lo, hi = d["baseline"][:2]
            facts.append(f"{d.get('key')} was {d.get('worst')}; in normal runs it is {lo} to {hi}.")
    normal = [o["tool"][6:].replace("_", " ") for o in observations
              if o.get("tool", "").startswith("probe_") and (o.get("data") or {}).get("status") == "normal"]
    if normal:
        facts.append("Checked and normal: " + ", ".join(dict.fromkeys(normal)) + ".")
    return [clip(f) for f in dict.fromkeys(facts)][:MAX_FACTS]


def resource_facts(event, observations, usual):
    """E2's events: sizes against usual sizes, load, services."""
    facts = []
    for s in data(observations, "get_system_snapshot")[:1]:
        m = s.get("memory", {})
        if m.get("available_kb") and m.get("total_kb"):
            psi = ((s.get("pressure") or {}).get("memory") or {}).get("some_avg10")
            facts.append(f"{m['available_kb'] // 1024} MiB of {m['total_kb'] // 1024} MiB memory is available"
                         + (f"; memory pressure is {psi} %." if psi is not None else "."))
        facts.append(f"All CPU cores together are {s.get('cpu', {}).get('busy_pct')} % busy.")
    for st in data(observations, "get_process_stats"):
        procs = [p for p in st.get("processes", []) if p["comm"] not in OWN]
        if st.get("sort_by") == "cpu":
            busy = [p for p in procs if p.get("cpu_pct_core", 0) >= 50]
            facts += [f"{p['comm']} uses {p['cpu_pct_core']:.0f} % of one CPU core." for p in busy[:2]]
            if not busy:
                facts.append("No process outside the agent uses half a CPU core.")
        else:
            for p in procs[:2]:
                mib = p["rss_kb"] // 1024
                known = usual.get(p["comm"])
                facts.append(f"{p['comm']} holds {mib} MiB; " + (
                    f"it normally holds {known // 1024} MiB, so it is {mib - known // 1024:+d} MiB from normal." if known
                    else "this process does not exist in normal operation."))
    for d in data(observations, "get_service_status"):
        ok = d.get("active_state") == "active" and d.get("result") == "success"
        facts.append(f"{d['service_id']} is {d.get('active_state')}, " + (f"with {d.get('restarts', 0)} restarts." if ok else f"result {d.get('result')}."))
    return [clip(f) for f in dict.fromkeys(facts)][:MAX_FACTS]


class FactPlanner(LlmPlanner):
    facts: dict = {}

    def _complete(self, request, system, user, schema, max_tokens):
        sheet = self.facts.get(request.get("task_id"))
        if sheet:
            user = {"facts": sheet, **user}
            marker = "- Log lines" if "- Log lines" in system else "- The event fields"
            system = system.replace(marker, RULE + marker, 1)
        return super()._complete(request, system, user, schema, max_tokens)


def records(path):
    return [json.loads(l) for l in open(path) if l.strip()]


def e2(a, planner):
    usual = {}
    if a.usual:
        usual = json.load(open(a.usual))["usual_rss_kb"]
    for path in sorted(glob.glob(os.path.join(a.trace, "h5-f11-*.fixed.jsonl"))):
        lines = [json.loads(l) for l in open(path)]
        event = next(l for l in lines if l["kind"] == "task_started")
        req = next(l for l in lines if l["kind"] == "request")
        obs = [{k: v for k, v in l.items() if k in ("evidence_id", "tool", "arguments", "origin", "status", "data", "error")}
               for l in lines if l["kind"] == "tool"]
        tid = event["task_id"]
        planner.facts = {tid: resource_facts(event["event"], obs, usual)} if a.arm == "facts" else {}
        reply = planner.decide({"version": 1, "type": "reasoning_request", "task_id": tid, "step": 1, "correlation_id": "x",
                                "budget": {"deadline_ms": 60000, "remaining_tool_calls": 0},
                                "context": {"phase": "diagnosis", "event": event["event"], "observations": obs,
                                            "culprit_candidates": req["culprit_candidates"]}})
        h = (reply.get("hypotheses") or [{}])[0]
        print(json.dumps({"case": os.path.basename(path)[:9], "arm": a.arm, "culprit": h.get("culprit"), "cause": h.get("cause"),
                          "error": reply.get("error"), "facts": planner.facts.get(tid)}, ensure_ascii=False), flush=True)


def score(a):
    recs = {r["task_id"]: r for r in records(a.records)}
    named = scored = blamed = decoys = 0
    for x in records(a.replay):
        rid = recs[x["task_id"]]["id"]
        text = (x["assessment"].get("most_likely_cause") or {}).get("text", "")
        if rid.endswith("decoy"):
            decoys += 1
            hit = bool(re.search(DECOY, text))
            blamed += hit
        else:
            scored += 1
            hit = bool(re.search(NAMES[rid], text))
            named += hit
        tokens = [t for t in x["trace"] if t.get("kind") == "reply"]
        print(f"{rid:10} {'HIT ' if hit else '-   '} {x['diagnosis_source']:5} {x['assessment']['category']}/{x['assessment']['side']} "
              f"{sum(t.get('duration_ms', 0) for t in tokens)} ms | {text}")
    print(f"names the decisive thing: {named}/{scored}; blames the decoy: {blamed}/{decoys}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("cmd", choices=("serve", "e2", "show", "score"))
    ap.add_argument("--fd", type=int, default=3)
    ap.add_argument("--llm-url")
    ap.add_argument("--records")
    ap.add_argument("--replay")
    ap.add_argument("--trace")
    ap.add_argument("--usual")
    ap.add_argument("--arm", choices=("plain", "facts"), default="facts")
    a = ap.parse_args()
    if a.cmd == "score":
        return score(a)
    sheets = {r["task_id"]: anomaly_facts(r["event"], r["observations"]) for r in records(a.records)} if a.records else {}
    if a.cmd == "show":
        for r in records(a.records):
            print(f"== {r.get('id')} {r['task_id']}", *sheets[r["task_id"]], sep="\n  ")
        return 0
    planner = FactPlanner(a.llm_url)
    if a.cmd == "e2":
        e2(a, planner)
        return 0
    planner.facts = sheets if a.arm == "facts" else {}
    with socket.socket(fileno=a.fd) as sock:
        return serve(sock, planner)


if __name__ == "__main__":
    sys.exit(main())
