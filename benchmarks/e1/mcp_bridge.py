#!/usr/bin/env python3
"""E1: stdio MCP server that gives OpenCode agentd's read-only tools (evaluation only).

Equivalence with agentd's constrained ReAct (docs/experiments/2026-12-17-e1-runtime-efficiency.md):

- Tool names, descriptions and argument schemas come from the same schema file ai_worker shows the
  model (readonly_tool_call.v2.schema.json), minus no_tool (OpenCode ends a turn by answering).
- Each call runs edgeagent-e1-tool, which uses agentd's registry: the same validateCall() allow-list
  and ranges, the same ToolExecutor and the same 10 s tool timeout.
- The model sees the same view of a result as in agentd: ai_worker's compact_observation(), with an
  evidence id per call (ev1, ev2, ...).

Logs one line per request to $E1_BRIDGE_LOG (default: none). Stdlib only; newline-delimited JSON-RPC.
"""

from __future__ import annotations

import json
import os
import subprocess
import sys
import time

SCHEMA_DIRS = [os.environ.get("EDGEAGENT_SCHEMA_DIR", ""), "/usr/share/edgeagentrt/schemas",
               os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "schemas")]
TOOL_BIN = os.environ.get("E1_TOOL_BIN", "edgeagent-e1-tool")
LOG = os.environ.get("E1_BRIDGE_LOG", "")

try:
    from ai_worker.planner import compact_observation
except ImportError:  # running from the repository
    sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
    from ai_worker.planner import compact_observation


def load_tools() -> list[dict]:
    for d in SCHEMA_DIRS:
        p = os.path.join(d, "tools", "readonly_tool_call.v2.schema.json")
        if d and os.path.isfile(p):
            schema = json.load(open(p, encoding="utf-8"))
            break
    else:
        raise SystemExit("readonly_tool_call.v2.schema.json not found")
    tools = []
    for branch in schema["oneOf"]:
        name = branch["properties"]["tool"]["const"]
        if name == "no_tool":
            continue
        tools.append({"name": name, "description": branch.get("description", ""),
                      "inputSchema": branch["properties"]["arguments"]})
    return tools


def log(rec: dict) -> None:
    if LOG:
        with open(LOG, "a", encoding="utf-8") as f:
            f.write(json.dumps(dict(rec, t=round(time.time(), 3)), ensure_ascii=False) + "\n")


class Bridge:
    def __init__(self) -> None:
        self.tools = load_tools()
        self.names = {t["name"] for t in self.tools}
        self.calls = 0

    def call(self, name: str, arguments: dict) -> tuple[str, bool]:
        self.calls += 1
        evidence_id = f"ev{self.calls}"
        t0 = time.monotonic()
        if name not in self.names:
            res = {"tool": name, "status": "rejected", "errors": [f"unknown tool '{name}'"]}
        else:
            p = subprocess.run([TOOL_BIN, name, json.dumps(arguments)], capture_output=True, text=True, timeout=30)
            try:
                res = json.loads(p.stdout)
            except json.JSONDecodeError:
                res = {"tool": name, "status": "error", "error": f"tool exited {p.returncode}: {p.stderr[-200:]}"}
        ms = round((time.monotonic() - t0) * 1000)
        log({"call": name, "arguments": arguments, "status": res.get("status"), "ms": ms, "evidence_id": evidence_id})
        if res.get("status") == "rejected":
            # agentd's policy refuses such a proposal and tells the model why (last_rejection).
            return json.dumps({"rejected": "; ".join(res.get("errors", []))}), True
        obs = {"evidence_id": evidence_id, "tool": name, "status": res.get("status"),
               "data": res.get("data"), "error": res.get("error")}
        return json.dumps(compact_observation(obs), ensure_ascii=False), res.get("status") != "ok"

    def handle(self, msg: dict) -> dict | None:
        method, mid = msg.get("method"), msg.get("id")
        log({"in": method})
        if mid is None:
            return None
        if method == "initialize":
            version = (msg.get("params") or {}).get("protocolVersion", "2025-06-18")
            return {"jsonrpc": "2.0", "id": mid, "result": {
                "protocolVersion": version, "capabilities": {"tools": {}},
                "serverInfo": {"name": "edgeagentrt-e1", "version": "1"}}}
        if method == "tools/list":
            return {"jsonrpc": "2.0", "id": mid, "result": {"tools": self.tools}}
        if method == "tools/call":
            p = msg.get("params") or {}
            text, is_error = self.call(p.get("name", ""), p.get("arguments") or {})
            return {"jsonrpc": "2.0", "id": mid,
                    "result": {"content": [{"type": "text", "text": text}], "isError": is_error}}
        if method == "ping":
            return {"jsonrpc": "2.0", "id": mid, "result": {}}
        return {"jsonrpc": "2.0", "id": mid, "error": {"code": -32601, "message": f"method not found: {method}"}}


def main() -> int:
    bridge = Bridge()
    for line in sys.stdin:
        try:
            msg = json.loads(line)
        except json.JSONDecodeError:
            continue
        out = bridge.handle(msg)
        if out is not None:
            sys.stdout.write(json.dumps(out) + "\n")
            sys.stdout.flush()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
