#!/usr/bin/env python3
"""E1 feasibility PoC: a minimal stdio MCP server offering agentd's read-only tool names and argument
schemas. Prototype only: tools are reimplemented with systemctl/journalctl//proc, not agentd's code."""
import json, os, subprocess, sys, time

UNITS = ["edgeagent-simapp.service", "edgeagent-demo-worker.service", "edgeagent-demo-backend.service",
         "systemd-networkd.service", "nvfancontrol.service"]
LOG = os.environ.get("E1_BRIDGE_LOG", "/root/e1/bridge.log")

TOOLS = [
    {"name": "get_service_status", "description": "State, result, exit status, restarts and limits of a service.",
     "inputSchema": {"type": "object", "properties": {"service_id": {"type": "string", "enum": UNITS}},
                     "required": ["service_id"], "additionalProperties": False}},
    {"name": "get_service_dependencies", "description": "Declared service dependencies and their states.",
     "inputSchema": {"type": "object", "properties": {"service_id": {"type": "string", "enum": UNITS}},
                     "required": ["service_id"], "additionalProperties": False}},
    {"name": "get_service_logs", "description": "Last log lines of the service's current or last run.",
     "inputSchema": {"type": "object", "properties": {"service_id": {"type": "string", "enum": UNITS},
                                                      "lines": {"type": "integer", "minimum": 1, "maximum": 30}},
                     "required": ["service_id", "lines"], "additionalProperties": False}},
    {"name": "get_process_stats", "description": "Top processes by CPU or RSS.",
     "inputSchema": {"type": "object", "properties": {"sort_by": {"type": "string", "enum": ["cpu", "rss"]},
                                                      "limit": {"type": "integer", "minimum": 1, "maximum": 10}},
                     "required": ["sort_by", "limit"], "additionalProperties": False}},
    {"name": "get_system_snapshot", "description": "CPU, memory and load of the whole system.",
     "inputSchema": {"type": "object", "properties": {"sample_ms": {"type": "integer", "minimum": 100, "maximum": 5000}},
                     "required": ["sample_ms"], "additionalProperties": False}},
]


def log(rec):
    with open(LOG, "a") as f:
        f.write(json.dumps(dict(rec, t=time.time())) + "\n")


def sh(argv):
    return subprocess.run(argv, capture_output=True, text=True, timeout=10).stdout


def show(unit, props):
    out = sh(["systemctl", "show", unit, "--no-pager"] + sum([["-p", p] for p in props], []))
    return dict(l.split("=", 1) for l in out.splitlines() if "=" in l)


def run_tool(name, a):
    if name in ("get_service_status", "get_service_dependencies", "get_service_logs") and a.get("service_id") not in UNITS:
        raise ValueError("service_id is not an allowed value")
    if name == "get_service_status":
        return dict(service_id=a["service_id"], **show(a["service_id"], ["LoadState", "ActiveState", "SubState", "Result",
                    "ExecMainStatus", "NRestarts", "MemoryMax", "MemoryHigh", "CPUQuotaPerSecUSec", "TasksMax", "DropInPaths"]))
    if name == "get_service_dependencies":
        p = show(a["service_id"], ["Requires", "Requisite", "BindsTo", "Wants", "PartOf", "After"])
        deps = []
        for rel, v in p.items():
            for d in v.split():
                if d.endswith(".service") and d not in [x["unit"] for x in deps]:
                    st = show(d, ["ActiveState", "SubState", "Result"])
                    deps.append(dict(unit=d, relation=rel.lower(), **st))
        return {"service_id": a["service_id"], "dependencies": deps}
    if name == "get_service_logs":
        n = max(1, min(30, int(a.get("lines", 10))))
        inv = sh(["systemctl", "show", a["service_id"], "-p", "InvocationID", "--value"]).strip()
        lines = sh(["journalctl", "--no-pager", "-q", "-o", "cat", "-n", str(n), "_SYSTEMD_INVOCATION_ID=" + inv,
                    "+", "INVOCATION_ID=" + inv]).splitlines() if inv else []
        return {"service_id": a["service_id"], "untrusted": True, "lines": lines[-n:]}
    if name == "get_process_stats":
        out = sh(["top", "-b", "-n", "1"])  # BusyBox top: sorted by CPU (PoC ignores sort_by)
        return {"sort_by": a.get("sort_by"), "top": out.splitlines()[:4 + int(a.get("limit", 5))]}
    if name == "get_system_snapshot":
        mi = dict(l.split(":", 1) for l in open("/proc/meminfo"))
        return {"loadavg": open("/proc/loadavg").read().split()[:3],
                "mem_total": mi["MemTotal"].strip(), "mem_available": mi["MemAvailable"].strip()}
    raise ValueError("unknown tool")


def reply(i, result=None, error=None):
    m = {"jsonrpc": "2.0", "id": i}
    if error: m["error"] = error
    else: m["result"] = result
    sys.stdout.write(json.dumps(m) + "\n"); sys.stdout.flush()


for line in sys.stdin:
    try:
        msg = json.loads(line)
    except Exception:
        continue
    meth, i = msg.get("method"), msg.get("id")
    log({"in": meth})
    if i is None:
        continue
    if meth == "initialize":
        reply(i, {"protocolVersion": msg.get("params", {}).get("protocolVersion", "2025-06-18"),
                  "capabilities": {"tools": {}}, "serverInfo": {"name": "edge", "version": "0.0.1"}})
    elif meth == "tools/list":
        reply(i, {"tools": TOOLS})
    elif meth == "tools/call":
        p = msg.get("params", {})
        t0 = time.time()
        try:
            data = run_tool(p.get("name"), p.get("arguments") or {})
            reply(i, {"content": [{"type": "text", "text": json.dumps(data)}], "isError": False})
            log({"call": p.get("name"), "args": p.get("arguments"), "ms": round((time.time() - t0) * 1000)})
        except Exception as e:
            reply(i, {"content": [{"type": "text", "text": "error: " + str(e)}], "isError": True})
            log({"call": p.get("name"), "args": p.get("arguments"), "error": str(e)})
    elif meth == "ping":
        reply(i, {})
    else:
        reply(i, error={"code": -32601, "message": "method not found"})
