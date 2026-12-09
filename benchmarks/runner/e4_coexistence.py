#!/usr/bin/env python3
"""E4 coexistence runner (plan §8.1): does the agent hurt the primary video workload?

Four conditions, each one run of edgeagent-e4-workload (a fixed GStreamer pipeline, frame
intervals measured at the sink) with tegrastats sampled every second. Each condition runs once per
workload mode (--modes): capture (frames stay in NVMM, as edgeagent-simapp opens the camera; CPU and
GPU stay almost idle) and process (frames copied to system memory and analysed on the CPU, frames
dropped when the analysis falls behind):

  alone        the workload only: agentd and the model server stopped
  agent_idle   + agentd as installed, no events
  unmanaged    + the model server started by hand and asked back to back (no admission,
               no keep-alive, no agentd): the worst case without management
  managed      + agentd as installed, asked for an investigation every --task-every-s
               seconds: it starts, uses and stops the model by its own rules

Every round runs all four in a rotated order, so a slow drift (temperature, the kernel slab
leak) does not land on one condition; the modes alternate which goes first. Reported per condition: frame rate, p95 and max frame
interval, late frames, RAM used, CPU and GPU load, temperature, VDD_IN power, and how many model
requests or tasks ran (so the conditions' amounts of inference can be compared honestly).

  e4_coexistence.py run --out DIR [--host H] [--source camera|test] [--modes capture,process]
                        [--seconds 300] [--rounds 3]
  e4_coexistence.py summary DIR

The camera source needs the camera to itself: edgeagent-simapp is stopped for the run and started
again afterwards. Reboot the board first (kernel slab leak per camera frame, see
docs/experiments). Use the original PSU. Evaluation only: the workload binary is copied to
/root and removed by hand.
"""

import argparse
import json
import os
import re
import shlex
import statistics
import subprocess
import sys
import time

SSH_OPTS = ["-o", "UserKnownHostsFile=/dev/null", "-o", "StrictHostKeyChecking=no", "-o", "LogLevel=ERROR",
            "-o", "ConnectTimeout=5"]
CONDITIONS = ["alone", "agent_idle", "unmanaged", "managed"]
MODES = ["capture", "process"]
WORKLOAD = "/root/edgeagent-e4-workload"
# For a separate ssh session only: the bracket keeps pkill -f from matching that session's shell.
KILL_LOADGEN = "pkill -f '[e]4-loadgen.sh' || true"
PROMPT = ("You are checking an embedded Linux device. The video service restarted twice in ten minutes. "
          "List three likely causes and the first command you would run for each.")


def ssh(host, script, timeout=120, check=True):
    r = subprocess.run(["ssh", *SSH_OPTS, f"root@{host}", script], capture_output=True, text=True, timeout=timeout)
    if check and r.returncode != 0:
        raise RuntimeError(f"board: {script[:100]}: {r.stderr.strip()[:300]}")
    return r.stdout


def board_facts(host):
    out = ssh(host, "uname -r; cat /proc/uptime; nvpmodel -q 2>/dev/null | tail -n 1; "
                    "systemctl show -p ExecStart --value agentd | tr -s ' ' | cut -c1-600; "
                    "grep -E '^kmalloc-256 ' /proc/slabinfo | awk '{print $3}'; "
                    "sha256sum /usr/bin/agentd " + WORKLOAD, check=False).splitlines()
    keys = ["kernel", "uptime", "power_mode", "agentd_execstart", "kmalloc256_objects", "agentd_sha256", "workload_sha256"]
    return dict(zip(keys, out))


TEGRA = {
    "ram_mb": re.compile(r"RAM (\d+)/\d+MB"),
    "gpu_pct": re.compile(r"GR3D_FREQ (\d+)%"),
    "vdd_in_mw": re.compile(r"VDD_IN (\d+)mW"),
    "temp_cpu_c": re.compile(r"cpu@([\d.]+)C"),
}


def parse_tegrastats(text):
    rows = []
    for line in text.splitlines():
        row = {k: float(m.group(1)) for k, rx in TEGRA.items() if (m := rx.search(line))}
        cpus = re.search(r"CPU \[([^\]]*)\]", line)
        if cpus:
            loads = [int(x.split("%")[0]) for x in cpus.group(1).split(",") if "%" in x]
            if loads:
                row["cpu_pct"] = sum(loads) / len(loads)
        if row:
            rows.append(row)
    return rows


def run_condition(host, cond, mode, args, unit, rdir):
    os.makedirs(rdir, exist_ok=True)
    # Set the stage: nothing of the agent's running, then add what the condition needs.
    ssh(host, f"systemctl stop agentd edgeagent-llm; {KILL_LOADGEN}", check=False)
    time.sleep(3)
    if cond in ("agent_idle", "managed"):
        ssh(host, "systemctl start agentd")
    if cond == "unmanaged":
        ssh(host, "systemctl start edgeagent-llm && for i in $(seq 120); do "
                  "curl -sf http://127.0.0.1:8080/health >/dev/null && exit 0; sleep 1; done; exit 1", timeout=180)
    time.sleep(args.settle_s)
    dur = args.seconds
    body = json.dumps({"prompt": PROMPT, "n_predict": 128, "temperature": 0, "cache_prompt": False})
    loadgen = ""
    if cond == "unmanaged":
        # Back to back; one line per finished request.
        loadgen = (f"end=$(( $(cut -d. -f1 /proc/uptime) + {dur} ))\n"
                   f"while [ $(cut -d. -f1 /proc/uptime) -lt $end ]; do\n"
                   f"  curl -sf -m 120 -H content-type:application/json -d {shlex.quote(body)} "
                   f"http://127.0.0.1:8080/completion >/dev/null && echo ok\ndone\n")
    elif cond == "managed":
        loadgen = (f"end=$(( $(cut -d. -f1 /proc/uptime) + {dur} ))\n"
                   f"while [ $(cut -d. -f1 /proc/uptime) -lt $end ]; do\n"
                   f"  edgeagent-ctl --json investigate {shlex.quote(unit)} --note e4-managed; echo; sleep {args.task_every_s}\ndone\n")
    # The load generator is a script file, so a later ssh session can pkill -f it by name.
    ssh(host, f"cat > /tmp/e4-loadgen.sh <<'EOF'\n{loadgen or 'exit 0'}\nEOF")
    script = (f"rm -f /tmp/e4-loadgen.txt /tmp/e4-tegra.txt; "
              f"tegrastats --interval 1000 > /tmp/e4-tegra.txt & TP=$!; "
              f"sh /tmp/e4-loadgen.sh > /tmp/e4-loadgen.txt 2>&1 & LP=$!; "
              f"{WORKLOAD} --source {args.source} --mode {mode} --seconds {dur} --interval-s 10 --label {cond} "
              f"> /tmp/e4-workload.jsonl "
              # By pid: this shell's own command line names the load generator, so pkill -f would match it.
              f"2>/tmp/e4-workload.err; RC=$?; kill $TP; pkill -P $LP; kill $LP 2>/dev/null; echo rc=$RC")
    mono0 = float(ssh(host, "cut -d' ' -f1 /proc/uptime"))
    rc = ssh(host, script, timeout=dur + 300, check=False).strip()
    for name in ("e4-workload.jsonl", "e4-workload.err", "e4-tegra.txt", "e4-loadgen.txt"):
        with open(os.path.join(rdir, name), "w") as f:
            f.write(ssh(host, f"cat /tmp/{name}", check=False))
    tasks = None
    if cond in ("managed", "agent_idle"):
        # By boot and monotonic time: journal wall-clock filters (-S) are unreliable on this board.
        tasks = []
        log = ssh(host, "journalctl -b -u agentd -o short-monotonic --no-pager | grep '\"kind\":\"task_finished\"'",
                  check=False)
        with open(os.path.join(rdir, "agentd-tasks.txt"), "w") as f:
            f.write(log)
        for line in log.splitlines():
            m = re.match(r"\[\s*([\d.]+)\]", line)
            j = line.find("{")
            if m and j >= 0 and mono0 <= float(m.group(1)) <= mono0 + dur + 30:
                try:
                    tasks.append(json.loads(line[j:]))
                except ValueError:
                    pass
    meta = {"condition": cond, "mode": mode, "rc": rc, "start_mono_s": mono0, "seconds": dur, "source": args.source,
            "tasks_finished_approx": None if tasks is None else len(tasks),
            "task_outcomes": None if tasks is None else [t.get("outcome") for t in tasks],
            "task_ms": None if tasks is None else [t.get("t_ms") for t in tasks]}
    with open(os.path.join(rdir, "meta.json"), "w") as f:
        json.dump(meta, f, indent=1)
    return meta


def summarise_run(rdir):
    meta = json.load(open(os.path.join(rdir, "meta.json")))
    # The camera source prints its own messages to stdout; ours are the JSON lines.
    lines = [json.loads(x) for x in open(os.path.join(rdir, "e4-workload.jsonl")) if x.startswith("{")]
    summ = next((x for x in lines if x["kind"] == "summary"), None)
    tegra = parse_tegrastats(open(os.path.join(rdir, "e4-tegra.txt")).read())
    load = open(os.path.join(rdir, "e4-loadgen.txt")).read()
    out = {"condition": meta["condition"], "mode": meta.get("mode", "capture"),
           "ok": summ is not None and meta["rc"].endswith("rc=0")}
    if summ:
        out.update(fps=summ["fps"], p95_ms=summ["interval_ms"]["p95"], max_ms=summ["interval_ms"]["max"],
                   late=summ["late"], frames=summ["frames"])
        if "proc_ms" in summ:
            out.update(proc_p50_ms=summ["proc_ms"]["p50"], proc_p95_ms=summ["proc_ms"]["p95"])
        windows = [x["fps"] for x in lines if x["kind"] == "window"]
        out["fps_min_window"] = min(windows) if windows else None
    for k in ("ram_mb", "cpu_pct", "gpu_pct", "vdd_in_mw", "temp_cpu_c"):
        vals = [r[k] for r in tegra if k in r]
        if vals:
            out[k + "_mean"] = round(statistics.fmean(vals), 1)
            out[k + "_max"] = max(vals)
    if meta["condition"] == "unmanaged":
        out["model_requests"] = load.count("ok")
    if meta["condition"] == "agent_idle":
        # Must be 0: agentd's own tasks here (e.g. the stopped app reported) would make it not idle.
        out["tasks_finished_approx"] = meta.get("tasks_finished_approx")
        out["ok"] = out["ok"] and not meta.get("tasks_finished_approx")
    if meta["condition"] == "managed":
        out["tasks_requested"] = load.count('"status"')
        out["tasks_finished"] = meta.get("tasks_finished_approx")
        ms = [x for x in (meta.get("task_ms") or []) if x is not None]
        out["task_s_median"] = round(statistics.median(ms) / 1000, 1) if ms else None
        out["task_outcomes"] = meta.get("task_outcomes")
    return out


def summary(out_dir):
    runs = []
    raw = os.path.join(out_dir, "raw")
    for name in sorted(os.listdir(raw)):
        try:
            runs.append({"run": name, **summarise_run(os.path.join(raw, name))})
        except (OSError, ValueError, KeyError) as e:
            runs.append({"run": name, "ok": False, "error": str(e)})
    per = {}
    for mode in MODES:
        for c in CONDITIONS:
            rs = [r for r in runs if r.get("condition") == c and r.get("mode") == mode and r.get("ok")]
            if not rs:
                continue
            v = per.setdefault(mode, {})[c] = {"n": len(rs)}
            for k in ("fps", "fps_min_window", "p95_ms", "max_ms", "late", "proc_p50_ms", "proc_p95_ms", "ram_mb_mean",
                      "ram_mb_max", "cpu_pct_mean", "gpu_pct_mean", "vdd_in_mw_mean", "temp_cpu_c_max",
                      "model_requests", "tasks_requested", "tasks_finished", "task_s_median"):
                vals = [r[k] for r in rs if r.get(k) is not None]
                if vals:
                    v[k] = round(statistics.median(vals), 2)
        base = per.get(mode, {}).get("alone", {}).get("fps")
        for v in per.get(mode, {}).values():
            if base and "fps" in v:
                v["fps_vs_alone_pct"] = round(100.0 * v["fps"] / base, 1)
    result = {"runs": runs, "per_mode_condition_median": per,
              "kpi": "managed fps >= 95% of alone (plan §8.3); P95 interval and late frames reported alongside"}
    with open(os.path.join(out_dir, "summary.json"), "w") as f:
        json.dump(result, f, indent=1)
    print(f"{'mode':8} {'condition':12} {'n':>2} {'fps':>6} {'%alone':>7} {'p95ms':>6} {'maxms':>7} {'late':>5} "
          f"{'proc95':>6} {'RAM MB':>7} {'CPU%':>5} {'GPU%':>5} {'mW':>6} {'req':>4} {'tasks':>5}")
    for mode in MODES:
        for c in CONDITIONS:
            v = per.get(mode, {}).get(c)
            if not v:
                continue
            g = lambda k: "" if v.get(k) is None else str(v[k])  # noqa: E731
            print(f"{mode:8} {c:12} {v['n']:>2} {g('fps'):>6} {g('fps_vs_alone_pct'):>7} {g('p95_ms'):>6} "
                  f"{g('max_ms'):>7} {g('late'):>5} {g('proc_p95_ms'):>6} {g('ram_mb_mean'):>7} {g('cpu_pct_mean'):>5} "
                  f"{g('gpu_pct_mean'):>5} {g('vdd_in_mw_mean'):>6} {g('model_requests'):>4} {g('tasks_finished'):>5}")
    return result


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("run")
    r.add_argument("--host", default="192.168.0.200")
    r.add_argument("--out", required=True)
    r.add_argument("--source", choices=["camera", "test"], default="camera")
    r.add_argument("--seconds", type=int, default=300)
    r.add_argument("--rounds", type=int, default=3)
    r.add_argument("--modes", default="capture,process", help="workload modes, comma separated")
    r.add_argument("--settle-s", type=int, default=20)
    r.add_argument("--task-every-s", type=int, default=60)
    r.add_argument("--unit", default="edgeagent-simapp.service",
                   help="the unit the managed condition asks agentd to investigate")
    r.add_argument("--workload-bin", help="aarch64 edgeagent-e4-workload to copy to the board")
    s = sub.add_parser("summary")
    s.add_argument("dir")
    a = ap.parse_args()
    if a.cmd == "summary":
        summary(a.dir)
        return 0
    os.makedirs(os.path.join(a.out, "raw"), exist_ok=True)
    if a.workload_bin:
        subprocess.run(["scp", "-q", *SSH_OPTS, a.workload_bin, f"root@{a.host}:{WORKLOAD}"], check=True)
        ssh(a.host, f"chmod 755 {WORKLOAD}")
    facts = board_facts(a.host)
    with open(os.path.join(a.out, "board.json"), "w") as f:
        json.dump({"before": facts, "args": vars(a)}, f, indent=1)
    print(json.dumps(facts, indent=1))
    camera = a.source == "camera"
    if camera:
        # agentd first, so it does not report the app being stopped.
        ssh(a.host, "systemctl stop agentd; systemctl stop edgeagent-simapp")
    try:
        modes = [m for m in a.modes.split(",") if m]
        if not modes or any(m not in MODES for m in modes):
            raise SystemExit(f"--modes: from {MODES}")
        for rnd in range(a.rounds):
            order = CONDITIONS[rnd % 4:] + CONDITIONS[:rnd % 4]
            for mode in (modes if rnd % 2 == 0 else modes[::-1]):
                for cond in order:
                    t = time.strftime("%H:%M:%S")
                    meta = run_condition(a.host, cond, mode, a, a.unit,
                                         os.path.join(a.out, "raw", f"r{rnd + 1}-{mode}-{cond}"))
                    print(f"{t} round {rnd + 1} {mode} {cond}: {meta['rc']}", flush=True)
    finally:
        ssh(a.host, f"{KILL_LOADGEN}; systemctl stop edgeagent-llm; systemctl start agentd", check=False)
        if camera:
            ssh(a.host, "systemctl start edgeagent-simapp", check=False)
        with open(os.path.join(a.out, "board.json")) as f:
            b = json.load(f)
        b["after"] = board_facts(a.host)
        with open(os.path.join(a.out, "board.json"), "w") as f:
            json.dump(b, f, indent=1)
    summary(a.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
