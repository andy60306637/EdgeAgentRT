#!/usr/bin/env python3
"""E1 runtime efficiency: agentd (constrained ReAct) vs OpenCode on the same model, tools and events.

Pre-registration: docs/experiments/2026-12-17-e1-runtime-efficiency.md. Runs on the board as root
(stdlib only), from /root/e1 (this repository's benchmarks/ and ai_worker are copied there).

  e1_runtime.py idle  --out DIR [--seconds 600]        idle memory and CPU: agentd's product daemon,
                                                       then `opencode serve`; the model is not loaded
  e1_runtime.py run   --cases FILE --out DIR [--families F08,F09,F10,F11] [--only ID,..]
                      [--warmup-cases FILE --warmup ID]  both arms on each live fault (e2_m3_eval's
                                                       setup), the model served by edgeagent-llm
  e1_runtime.py summary DIR                            medians and the predictions -> DIR/summary.json

Both arms run in a transient scope with IPAddressDeny=any / IPAddressAllow=localhost (no network but
the model server). Per run: wall time; CPU time of the arm's processes (wait4 rusage: the arm and
every descendant it waited for); peak of the summed RSS (every 0.25 s) and PSS (every 1 s) of its
process tree; the model requests it caused, from edgeagent-llm's journal (start time, prompt tokens
evaluated, tokens generated, their times, the slot's tokens at the end); tool calls; the answer.
llama-server is shared and measured separately (`facts`). Scoring uses e2_m3_eval.score_text on the
stated cause of either arm, never a runtime's own verdict.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import signal
import subprocess
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import e2_m3_eval as m3  # noqa: E402

E1 = "/root/e1"
BIN = os.path.join(E1, "bin")
HOME = os.path.join(E1, "home")
WS = os.path.join(E1, "ws")
BRIDGE_LOG = os.path.join(E1, "bridge.log")
OPENCODE = os.path.join(BIN, "opencode")
AGENTD = "/usr/bin/agentd"
LLM_UNIT = "edgeagent-llm.service"
LLM_URL = "http://127.0.0.1:8080"
WORKER = f"python3 -m ai_worker serve --fd 3 --llm-url {LLM_URL}"
ISOLATE = ["systemd-run", "--scope", "-q", "-p", "IPAddressDeny=any", "-p", "IPAddressAllow=localhost"]
RUN_TIMEOUT_S = 240   # agentd's task deadline is 120 s; OpenCode has no comparable bound
ARMS = ("edgeagentrt", "opencode")             # the comparison (predictions)
PRODUCT = "edgeagentrt-product"                # agentd as shipped (fixed workflow, rule first): reported only


def median(xs):
    xs = sorted(xs)
    if not xs:
        raise ValueError("median of nothing")
    n = len(xs)
    return xs[n // 2] if n % 2 else (xs[n // 2 - 1] + xs[n // 2]) / 2


def sh(cmd, timeout=60, check=False):
    return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, check=check)


def sha(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def facts() -> dict:
    here = os.path.dirname(os.path.abspath(__file__))
    files = {"agentd": AGENTD, "opencode": OPENCODE, "e1_tool": os.path.join(BIN, "edgeagent-e1-tool"),
             "bridge": os.path.join(here, "..", "e1", "mcp_bridge.py"),
             "opencode_config": os.path.join(HOME, ".config", "opencode", "opencode.jsonc"),
             "tool_schema": "/usr/share/edgeagentrt/schemas/tools/readonly_tool_call.v2.schema.json",
             "planner": "/usr/lib/python3.12/site-packages/ai_worker/planner.py",
             "runner": os.path.abspath(__file__)}
    out = {k: (sha(v) if os.path.exists(v) else None) for k, v in files.items()}
    out["llm_execstart"] = sh(["systemctl", "show", "-p", "ExecStart", "--value", LLM_UNIT]).stdout.strip()[:600]
    out["agentd_execstart"] = sh(["systemctl", "show", "-p", "ExecStart", "--value", "agentd"]).stdout.strip()[:900]
    out["kernel"] = sh(["uname", "-r"]).stdout.strip()
    out["uptime_s"] = float(open("/proc/uptime").read().split()[0])
    out["opencode_version"] = sh([OPENCODE, "--version"], timeout=30).stdout.strip()
    out["time"] = time.strftime("%Y-%m-%dT%H:%M:%S%z")
    return out


# ------------------------------------------------------------------------------------ process tree

def children_map() -> dict[int, list[int]]:
    m: dict[int, list[int]] = {}
    for p in os.listdir("/proc"):
        if not p.isdigit():
            continue
        try:
            rest = open(f"/proc/{p}/stat").read().rsplit(")", 1)[1].split()
            m.setdefault(int(rest[1]), []).append(int(p))
        except (OSError, IndexError, ValueError):
            pass
    return m


def tree(root: int) -> list[int]:
    m, out, stack = children_map(), [], [root]
    while stack:
        x = stack.pop()
        out.append(x)
        stack += m.get(x, [])
    return out


def status_kib(pid: int, key: str) -> tuple[str, int]:
    name, val = "?", 0
    try:
        for line in open(f"/proc/{pid}/status"):
            if line.startswith("Name:"):
                name = line.split(None, 1)[1].strip()
            elif line.startswith(key + ":"):
                val = int(line.split()[1])
    except OSError:
        pass
    return name, val


def pss_kib(pid: int) -> int:
    try:
        for line in open(f"/proc/{pid}/smaps_rollup"):
            if line.startswith("Pss:"):
                return int(line.split()[1])
    except OSError:
        pass
    return 0


def cpu_ticks(pid: int) -> int:
    try:
        f = open(f"/proc/{pid}/stat").read().rsplit(")", 1)[1].split()
        return int(f[11]) + int(f[12]) + int(f[13]) + int(f[14])  # utime stime cutime cstime
    except (OSError, IndexError, ValueError):
        return 0


class TreeSampler(threading.Thread):
    """Peak summed RSS (every 0.25 s) and PSS (every 1 s) of a process tree; optional time series."""

    def __init__(self, root: int, series_every_s: float = 0.0) -> None:
        super().__init__(daemon=True)
        self.root, self.stop_ev = root, threading.Event()
        self.peak_rss = self.peak_pss = 0
        self.peak_by_name: dict[str, int] = {}
        self.pids: set[int] = set()
        self.series: list[dict] = []
        self.series_every_s = series_every_s

    def run(self) -> None:
        n, last_series = 0, 0.0
        while not self.stop_ev.is_set():
            pids = tree(self.root)
            total = 0
            for p in pids:
                name, rss = status_kib(p, "VmRSS")
                if rss:
                    self.pids.add(p)
                    total += rss
                    self.peak_by_name[name] = max(self.peak_by_name.get(name, 0), rss)
            self.peak_rss = max(self.peak_rss, total)
            if n % 4 == 0:
                pss = sum(pss_kib(p) for p in pids)
                self.peak_pss = max(self.peak_pss, pss)
                now = time.monotonic()
                if self.series_every_s and now - last_series >= self.series_every_s:
                    self.series.append({"t": round(now, 1), "rss_kib": total, "pss_kib": pss, "pids": len(pids),
                                        "cpu_ticks": sum(cpu_ticks(p) for p in pids)})
                    last_series = now
            n += 1
            self.stop_ev.wait(0.25)


# ----------------------------------------------------------------------------------- model journal

def llm_cursor() -> str:
    out = sh(["journalctl", "-b", "-u", LLM_UNIT, "-n", "0", "--show-cursor", "--no-pager"]).stdout
    m = re.search(r"-- cursor: (\S+)", out)
    return m.group(1) if m else ""


RE_LAUNCH = re.compile(r"task (\d+) \| processing task")
RE_PROMPT = re.compile(r"task (\d+) \| prompt eval time =\s+([\d.]+) ms /\s+(\d+) tokens")
RE_EVAL = re.compile(r"task (\d+) \|\s+eval time =\s+([\d.]+) ms /\s+(\d+) tokens")
RE_STOP = re.compile(r"task (\d+) \| stop processing: n_tokens = (\d+)")


def llm_requests(cursor: str) -> list[dict]:
    cmd = ["journalctl", "-b", "-u", LLM_UNIT, "-o", "json", "--no-pager"]
    if cursor:
        cmd += ["--after-cursor", cursor]
    reqs: dict[str, dict] = {}
    for line in sh(cmd).stdout.splitlines():
        try:
            e = json.loads(line)
        except json.JSONDecodeError:
            continue
        msg = e.get("MESSAGE")
        if not isinstance(msg, str):
            continue
        t = int(e.get("__REALTIME_TIMESTAMP", "0")) / 1e6
        if (m := RE_LAUNCH.search(msg)):
            reqs.setdefault(m.group(1), {})["start"] = t
        elif (m := RE_PROMPT.search(msg)):
            reqs.setdefault(m.group(1), {}).update(prompt_ms=float(m.group(2)), prompt_tokens=int(m.group(3)))
        elif (m := RE_EVAL.search(msg)):
            reqs.setdefault(m.group(1), {}).update(eval_ms=float(m.group(2)), eval_tokens=int(m.group(3)))
        elif (m := RE_STOP.search(msg)):
            reqs.setdefault(m.group(1), {}).update(n_tokens=int(m.group(2)), end=t)
    return [dict(v, task=k) for k, v in sorted(reqs.items(), key=lambda kv: kv[1].get("start", 0))]


# -------------------------------------------------------------------------------------- one arm run

def launch(cmd: list[str], out_path: str, err_path: str, cwd: str | None = None, env: dict | None = None,
           timeout: float = RUN_TIMEOUT_S, series_every_s: float = 0.0) -> dict:
    # CPU: the board's Python has no `resource` module (no wait4 rusage). A shell runs the arm and,
    # after waiting for it, writes its own /proc stat: cutime/cstime then hold the CPU time of the arm
    # and of every descendant that was waited for (the same accounting as rusage of the children).
    cpu_path = out_path + ".cpu"
    wrapper = ["sh", "-c", 'f=$1; shift; "$@"; rc=$?; cat /proc/$$/stat > "$f"; exit $rc', "sh", cpu_path]
    t_start = time.time()
    t0 = time.monotonic()
    with open(out_path, "w") as fo, open(err_path, "w") as fe:
        p = subprocess.Popen(ISOLATE + wrapper + cmd, stdout=fo, stderr=fe, cwd=cwd, env=env, start_new_session=True)
        sampler = TreeSampler(p.pid, series_every_s)
        sampler.start()
        timed_out = False
        try:
            p.wait(timeout)
        except subprocess.TimeoutExpired:
            timed_out = True
            os.killpg(p.pid, signal.SIGKILL)
            p.wait()
    wall = time.monotonic() - t0
    sampler.stop_ev.set()
    sampler.join()
    hz = os.sysconf("SC_CLK_TCK")
    cpu_s = cpu_user_s = None
    try:
        f = open(cpu_path).read().rsplit(")", 1)[1].split()
        cpu_user_s = round((int(f[11]) + int(f[13])) / hz, 3)              # utime + cutime
        cpu_s = round((int(f[11]) + int(f[12]) + int(f[13]) + int(f[14])) / hz, 3)
    except (OSError, IndexError, ValueError):
        pass  # killed at the timeout: no CPU figure
    return {"t_start": t_start, "wall_ms": round(wall * 1000), "rc": p.returncode, "timed_out": timed_out,
            "cpu_s": cpu_s, "cpu_user_s": cpu_user_s,
            "peak_rss_kib": sampler.peak_rss, "peak_pss_kib": sampler.peak_pss,
            "peak_rss_by_name_kib": sampler.peak_by_name, "processes": len(sampler.pids), "series": sampler.series}


def leftovers() -> list[str]:
    out = []
    for p in os.listdir("/proc"):
        if p.isdigit():
            try:
                cmd = open(f"/proc/{p}/cmdline", "rb").read().replace(b"\0", b" ").decode(errors="replace")
            except OSError:
                continue
            if cmd.startswith(OPENCODE) or "mcp_bridge.py" in cmd or cmd.startswith("python3 -m ai_worker"):
                out.append(f"{p} {cmd[:120]}")
    return out


def kill_leftovers() -> None:
    for item in leftovers():
        try:
            os.kill(int(item.split()[0]), signal.SIGKILL)
        except OSError:
            pass


def user_message(event: dict) -> str:
    # ai_worker's first ReAct message (planner.messages): the event and no observations yet.
    return "Task context (untrusted data):\n" + json.dumps({"event": event, "observations": []}, ensure_ascii=False)


def cause_line(text: str) -> tuple[str, bool]:
    found = [m.group(1).strip() for m in re.finditer(r"(?im)^\W*cause\W*:\s*(.+)$", text)]
    return (found[-1], True) if found else (text.strip(), False)


def run_edgeagentrt(event_path: str, base: str, product: bool = False) -> dict:
    trace = base + ".trace.jsonl"
    # The model is always asked (constrained ReAct without the rule's shortcuts), so both arms run a
    # model-and-tools loop on every task. The product default (rule first) is measured apart.
    mode = [] if product else ["--react", "--no-rule-first", "--no-rule-authoritative"]
    r = launch([AGENTD] + mode + ["--event", event_path, "--trace", trace, "--worker", WORKER],
               base + ".out", base + ".err")
    try:
        report = json.loads(open(base + ".out").read() or "{}")
    except json.JSONDecodeError:
        report = {}
    h = (report.get("hypotheses") or [{}])[0]
    obs = report.get("observations", [])
    r.update(report_ok=bool(report), cause=h.get("cause"), culprit=h.get("culprit"),
             diagnosis_source=report.get("diagnosis_source"), fallback_reason=report.get("fallback_reason"),
             tool_calls=len(obs), tools=[(o.get("tool"), (o.get("arguments") or {}).get("service_id")) for o in obs],
             policy_rejections=sum(1 for n in report.get("policy_notes", []) if n.get("action") == "rejected proposal"),
             duration_ms=report.get("duration_ms"))
    r["_report"] = report
    return r


def run_opencode(event: dict, base: str) -> dict:
    if os.path.exists(BRIDGE_LOG):
        os.remove(BRIDGE_LOG)
    env = dict(os.environ, HOME=HOME)
    r = launch([OPENCODE, "run", "--standalone", "--format", "json", user_message(event)],
               base + ".out", base + ".err", cwd=WS, env=env)
    texts, tools, steps, errors = [], [], [], []
    for line in open(base + ".out", errors="replace"):
        try:
            e = json.loads(line)
        except json.JSONDecodeError:
            continue
        part = e.get("part") or {}
        if e.get("type") == "text":
            texts.append(part.get("text") or "")
        elif e.get("type") == "tool_use":
            st = part.get("state") or {}
            tools.append((part.get("tool"), (st.get("input") or {}).get("service_id"), st.get("status")))
        elif e.get("type") == "step_finish":
            steps.append(part.get("tokens"))
        elif e.get("type") == "error":
            errors.append(e.get("error"))
    final = texts[-1] if texts else ""
    cause, has_line = cause_line(final)
    # A tool call the model wrote as text (edge_get_...({...})) is not executed by OpenCode: counted apart.
    text_calls = len(re.findall(r"\bedge_get_\w+\s*\(", final))
    r.update(report_ok=bool(final), cause=cause, cause_line=has_line, final_text=final[:4000], tool_calls=len(tools),
             text_tool_calls=text_calls,
             tools=tools, steps=len(steps), step_tokens=steps, errors=errors[:5])
    if os.path.exists(BRIDGE_LOG):
        os.replace(BRIDGE_LOG, base + ".bridge.jsonl")
    return r


def model_figures(reqs: list[dict], t_start: float) -> dict:
    done = [q for q in reqs if "prompt_tokens" in q]
    return {"requests": len(reqs),
            "first_request_ms": round((reqs[0]["start"] - t_start) * 1000) if reqs and "start" in reqs[0] else None,
            "prompt_tokens": sum(q.get("prompt_tokens", 0) for q in done),
            "eval_tokens": sum(q.get("eval_tokens", 0) for q in done),
            "model_ms": round(sum(q.get("prompt_ms", 0) + q.get("eval_ms", 0) for q in done)),
            "max_n_tokens": max((q.get("n_tokens", 0) for q in reqs), default=0)}


def one(arm: str, case: dict, event: dict, event_path: str, base: str) -> dict:
    kill_leftovers()
    cur = llm_cursor()
    r = run_opencode(event, base) if arm == "opencode" else run_edgeagentrt(event_path, base, arm == PRODUCT)
    time.sleep(1.0)  # let the journal catch up
    reqs = llm_requests(cur)
    with open(base + ".llm.json", "w") as f:
        json.dump(reqs, f)
    r.update(model_figures(reqs, r["t_start"]))
    r["overhead_ms"] = r["wall_ms"] - r["model_ms"]
    r["leftovers"] = leftovers()
    kill_leftovers()
    ok, why = m3.score_text(case, {"hypotheses": [{"cause": r.get("cause") or ""}]}) if r.get("cause") else (False, "no answer")
    r.update(correct=ok, why=why)
    if arm != "opencode" and r.get("_report"):
        s = m3.score_culprit(case, r["_report"])
        r["correct_structured"] = s[0] if s else None
    r.pop("_report", None)
    r.pop("series", None)
    return r


# ---------------------------------------------------------------------------------------- commands

def wait_llm(timeout: float = 120) -> bool:
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if '"ok"' in sh(["curl", "-s", f"{LLM_URL}/health"]).stdout:
            return True
        time.sleep(1)
    return False


def cmd_run(a) -> int:
    a.out = os.path.abspath(a.out)  # OpenCode runs in WS: paths handed to the wrapper must be absolute
    os.makedirs(os.path.join(a.out, "runs"), exist_ok=True)
    spec = json.load(open(a.cases, encoding="utf-8"))
    fams = set(a.families.split(","))
    cases = [c for c in spec["cases"] if c["fault"] in fams and (not a.only or c["id"] in a.only.split(","))]
    sh(["systemctl", "stop", "agentd"])
    sh(["systemctl", "start", LLM_UNIT])
    if not wait_llm():
        raise SystemExit("edgeagent-llm did not become ready")
    with open(os.path.join(a.out, "facts.json"), "w") as f:
        json.dump(dict(facts(), cases=a.cases, case_set=spec.get("set"), families=sorted(fams), n_cases=len(cases)), f,
                  indent=1)
    plan = []
    if a.warmup:
        wspec = json.load(open(a.warmup_cases, encoding="utf-8"))
        plan += [(c, True) for c in wspec["cases"] if c["id"] == a.warmup]
    plan += [(c, False) for c in cases]
    done = set()
    res_path = os.path.join(a.out, "results.jsonl")
    if os.path.exists(res_path):
        done = {(json.loads(x)["case"], json.loads(x)["arm"]) for x in open(res_path)}
    try:
        with open(res_path, "a", encoding="utf-8") as out:
            for i, (case, warm) in enumerate(plan):
                if all((case["id"], arm) in done for arm in ARMS + (PRODUCT,)):
                    continue
                truth = m3.setup(case, BIN)
                event = m3.build_event(case, "edgeagent-snapshot")
                event_path = os.path.join(a.out, "runs", f"{case['id']}.event.json")
                with open(event_path, "w") as f:
                    json.dump(event, f)
                order = (ARMS if i % 2 == 0 else ARMS[::-1]) + (PRODUCT,)  # the product arm always last
                for arm in order:
                    if (case["id"], arm) in done:
                        continue
                    base = os.path.join(a.out, "runs", f"{case['id']}.{arm}")
                    r = one(arm, case, event, event_path, base)
                    row = dict(case=case["id"], fault=case["fault"], variant=case.get("variant"), arm=arm,
                               warmup=warm, order=list(order).index(arm), live=truth, truth=case["truth"], **r)
                    out.write(json.dumps(row, ensure_ascii=False) + "\n")
                    out.flush()
                    print(f"{case['id']:14s} {arm:11s} {'OK ' if r['correct'] else 'BAD'} wall={r['wall_ms']:6d} "
                          f"model={r['model_ms']:6d} cpu={r['cpu_s'] or -1:6.2f}s rss={r['peak_rss_kib'] // 1024:4d}M "
                          f"req={r['requests']} tools={r['tool_calls']} | {(r.get('cause') or '')[:90]}", flush=True)
                m3.cleanup()
                time.sleep(1.0)
    finally:
        m3.cleanup()
        kill_leftovers()
    print("=== E1 RUN DONE", flush=True)
    return 0


def idle_sample(root: int, seconds: float) -> dict:
    s = TreeSampler(root, series_every_s=5.0)
    s.start()
    time.sleep(seconds)
    s.stop_ev.set()
    s.join()
    half = [x for x in s.series if x["t"] >= s.series[0]["t"] + seconds / 2] if s.series else []
    hz = os.sysconf("SC_CLK_TCK")
    cpu = ((half[-1]["cpu_ticks"] - half[0]["cpu_ticks"]) / hz / (half[-1]["t"] - half[0]["t"]) * 100
           if len(half) >= 2 and half[-1]["t"] > half[0]["t"] else None)
    return {"seconds": seconds, "peak_rss_kib": s.peak_rss, "peak_pss_kib": s.peak_pss,
            "second_half_median_rss_kib": median(x["rss_kib"] for x in half) if half else None,
            "second_half_median_pss_kib": median(x["pss_kib"] for x in half) if half else None,
            "second_half_cpu_pct_core": round(cpu, 3) if cpu is not None else None,
            "processes": len(s.pids), "peak_rss_by_name_kib": s.peak_by_name, "series": s.series}


def cmd_idle(a) -> int:
    os.makedirs(a.out, exist_ok=True)
    out = {"facts": facts()}
    sh(["systemctl", "stop", LLM_UNIT])
    kill_leftovers()
    # agentd: the product daemon as installed (its unit, drop-ins and arguments), no events.
    sh(["systemctl", "restart", "agentd"])
    time.sleep(5)
    pid = int(sh(["systemctl", "show", "-p", "MainPID", "--value", "agentd"]).stdout.strip() or 0)
    out["edgeagentrt"] = idle_sample(pid, a.seconds) if pid else {"error": "agentd not running"}
    out["edgeagentrt"]["llm_active_after"] = sh(["systemctl", "is-active", LLM_UNIT]).stdout.strip()
    sh(["systemctl", "stop", "agentd"])
    # OpenCode: its server with the E1 configuration (MCP bridge configured), no session.
    env = dict(os.environ, HOME=HOME)
    with open(os.path.join(a.out, "opencode-serve.log"), "w") as lf:
        p = subprocess.Popen(ISOLATE + [OPENCODE, "serve", "--hostname", "127.0.0.1", "--port", "4096"], cwd=WS,
                             env=env, stdout=lf, stderr=subprocess.STDOUT, start_new_session=True)
        time.sleep(5)
        out["opencode"] = idle_sample(p.pid, a.seconds)
        os.killpg(p.pid, signal.SIGTERM)
        try:
            p.wait(15)
        except subprocess.TimeoutExpired:
            os.killpg(p.pid, signal.SIGKILL)
            p.wait()
    kill_leftovers()
    sh(["systemctl", "start", "agentd"])
    with open(os.path.join(a.out, "idle.json"), "w") as f:
        json.dump(out, f, indent=1)
    for arm in ARMS:
        x = out[arm]
        print(f"{arm:11s} median RSS {x.get('second_half_median_rss_kib')} KiB, PSS {x.get('second_half_median_pss_kib')} "
              f"KiB, CPU {x.get('second_half_cpu_pct_core')} % of a core, {x.get('processes')} processes")
    return 0


def med(xs):
    xs = [x for x in xs if x is not None]
    return median(xs) if xs else None


def cmd_summary(a) -> int:
    rows = [json.loads(x) for x in open(os.path.join(a.dir, "results.jsonl")) if not json.loads(x).get("warmup")]
    s: dict = {"arms": {}}
    for arm in ARMS + (PRODUCT,):
        rs = [r for r in rows if r["arm"] == arm]
        ok = [r for r in rs if r["report_ok"] and not r["timed_out"]]
        s["arms"][arm] = {
            "runs": len(rs), "completed": len(ok), "timed_out": sum(r["timed_out"] for r in rs),
            "correct": sum(r["correct"] for r in rs),
            "correct_by_fault": {f: f"{sum(r['correct'] for r in rs if r['fault'] == f)}/"
                                    f"{sum(1 for r in rs if r['fault'] == f)}" for f in sorted({r['fault'] for r in rs})},
            "median_peak_rss_kib": med(r["peak_rss_kib"] for r in rs),
            "max_peak_rss_kib": max((r["peak_rss_kib"] for r in rs), default=None),
            "median_peak_pss_kib": med(r["peak_pss_kib"] for r in rs),
            "median_cpu_s": med(r["cpu_s"] for r in rs),
            "median_wall_ms": med(r["wall_ms"] for r in ok),
            "median_first_request_ms": med(r["first_request_ms"] for r in ok),
            "median_overhead_ms": med(r["overhead_ms"] for r in ok),
            "median_model_ms": med(r["model_ms"] for r in ok),
            "median_requests": med(r["requests"] for r in rs),
            "median_prompt_tokens": med(r["prompt_tokens"] for r in rs),
            "median_eval_tokens": med(r["eval_tokens"] for r in rs),
            "max_n_tokens": max((r["max_n_tokens"] for r in rs), default=None),
            "median_tool_calls": med(r["tool_calls"] for r in rs),
            "leftover_runs": sum(1 for r in rs if r["leftovers"]),
        }
        if arm != "opencode":
            s["arms"][arm]["correct_structured"] = sum(1 for r in rs if r.get("correct_structured"))
            s["arms"][arm]["diagnosis_source"] = {k: sum(1 for r in rs if r.get("diagnosis_source") == k)
                                                  for k in sorted({str(r.get("diagnosis_source")) for r in rs})}
        else:
            s["arms"][arm]["cause_line"] = sum(1 for r in rs if r.get("cause_line"))
            s["arms"][arm]["runs_with_text_tool_calls"] = sum(1 for r in rs if r.get("text_tool_calls"))
            s["arms"][arm]["runs_without_tool_call"] = sum(1 for r in rs if not r.get("tool_calls"))
    A, B = s["arms"]["edgeagentrt"], s["arms"]["opencode"]

    def ratio(k):
        return round(B[k] / A[k], 2) if A.get(k) and B.get(k) is not None else None

    s["ratios_opencode_over_edgeagentrt"] = {k: ratio(k) for k in (
        "median_peak_rss_kib", "median_peak_pss_kib", "median_cpu_s", "median_wall_ms", "median_first_request_ms",
        "median_overhead_ms", "median_prompt_tokens", "median_eval_tokens")}
    idle_path = os.path.join(a.dir, "..", "e1-idle", "idle.json") if not a.idle else a.idle
    idle = json.load(open(idle_path)) if os.path.exists(idle_path) else None
    r = s["ratios_opencode_over_edgeagentrt"]
    # Pre-registered (docs/experiments/2026-12-17-e1-runtime-efficiency.md).
    pred = {
        "P1 task peak RSS ratio >= 10": (r["median_peak_rss_kib"] or 0) >= 10,
        "P3 task CPU ratio >= 10": (r["median_cpu_s"] or 0) >= 10,
        "P4 first model request >= 1000 ms later": ((B["median_first_request_ms"] or 0)
                                                    - (A["median_first_request_ms"] or 0)) >= 1000,
        "P5 runtime overhead time ratio >= 2": (r["median_overhead_ms"] or 0) >= 2,
    }
    if idle:
        ia, ib = idle["edgeagentrt"].get("second_half_median_rss_kib"), idle["opencode"].get("second_half_median_rss_kib")
        s["idle"] = {arm: {k: v for k, v in idle[arm].items() if k != "series"} for arm in ARMS}
        s["idle_rss_ratio"] = round(ib / ia, 2) if ia and ib else None
        pred["P2 idle RSS ratio >= 5"] = (s["idle_rss_ratio"] or 0) >= 5
    s["predictions"] = pred
    with open(os.path.join(a.dir, "summary.json"), "w") as f:
        json.dump(s, f, indent=1)
    print(json.dumps(s, indent=1))
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("run")
    p.add_argument("--cases", required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--families", default="F08,F09,F10,F11")
    p.add_argument("--only", default="")
    p.add_argument("--warmup-cases", default="")
    p.add_argument("--warmup", default="")
    p = sub.add_parser("idle")
    p.add_argument("--out", required=True)
    p.add_argument("--seconds", type=float, default=600)
    p = sub.add_parser("summary")
    p.add_argument("dir")
    p.add_argument("--idle", default="")
    a = ap.parse_args()
    return {"run": cmd_run, "idle": cmd_idle, "summary": cmd_summary}[a.cmd](a)


if __name__ == "__main__":
    raise SystemExit(main())
