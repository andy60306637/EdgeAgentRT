#!/usr/bin/env python3
"""T06 on the host: agentd --model-managed starts the model server through the real
edgeagent-helper (fake systemctl), waits for /health, and stops it again.

  model_check.py AGENTD HELPER SCENARIO

Scenarios:
  started      the task needs the model: start_model, /health 200, worker runs, stop_model at exit
  admission    too little memory for the model: no start, rule fallback model_unavailable
  load_timeout the server never answers /health: stop_model, rule fallback model_unavailable
  not_needed   a task the rule settles: the model is never started
"""

from __future__ import annotations

import http.server
import json
import os
import socket
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
FIXTURES = os.path.join(HERE, "..", "fixtures", "events")
LLM = "edgeagent-llm.service"
WORKER = "edgeagent-demo-worker.service"


class Health(http.server.BaseHTTPRequestHandler):
    def do_GET(self):  # noqa: N802
        body = b'{"status":"ok"}'
        self.send_response(200 if self.path == "/health" else 404)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


def free_port() -> int:
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def write(path: str, text: str) -> None:
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)


def main() -> int:
    agentd, helper, scenario = sys.argv[1], sys.argv[2], sys.argv[3]
    errors: list[str] = []

    def expect(cond: bool, what: str) -> None:
        if not cond:
            errors.append(what)

    with tempfile.TemporaryDirectory() as tmp:
        state = os.path.join(tmp, "units")
        os.mkdir(state)
        write(os.path.join(state, WORKER), "Id=%s\nLoadState=loaded\nActiveState=failed\nSubState=failed\n"
              "Result=exit-code\nExecMainStatus=3\nNRestarts=0\n" % WORKER)
        write(os.path.join(state, LLM), "Id=%s\nLoadState=loaded\nActiveState=inactive\nSubState=dead\n"
              "Result=success\n" % LLM)
        write(os.path.join(state, LLM + ".after"), "Id=%s\nLoadState=loaded\nActiveState=active\nSubState=running\n"
              "Result=success\nMainPID=5555\n" % LLM)
        env = dict(os.environ, FAKE_SYSTEMCTL_STATE=state,
                   PYTHONPATH=os.path.join(HERE, "..", ".."))
        fake = os.path.join(HERE, "fake_systemctl.sh")
        sock = os.path.join(tmp, "helper.sock")
        hconf = os.path.join(tmp, "helper.json")
        write(hconf, json.dumps({"version": 1, "agentd_uid": os.getuid(), "units": [WORKER], "model_unit": LLM,
                                 "model_min_available_mib": 64}))
        port = free_port()
        server = None
        if scenario != "load_timeout":
            server = http.server.HTTPServer(("127.0.0.1", port), Health)
            threading.Thread(target=server.serve_forever, daemon=True).start()
        hproc = subprocess.Popen([helper, "--socket", sock, "--config", hconf, "--systemctl", fake],
                                 env=env, stderr=subprocess.DEVNULL)
        for _ in range(100):
            if os.path.exists(sock):
                break
            time.sleep(0.05)
        try:
            event = os.path.join(FIXTURES, "cpu_runaway.json" if scenario == "not_needed"
                                 else "service_failed_demo_worker.json")
            trace = os.path.join(tmp, "trace.jsonl")
            cmd = [agentd, "--event", event, "--systemctl", fake, "--helper-socket", sock, "--model-managed",
                   "--model-port", str(port), "--trace", trace,
                   "--worker", sys.executable + " -m ai_worker serve --fd 3 --mock --mock-behavior normal"]
            if scenario == "admission":
                cmd += ["--model-need-mib", "1000000"]  # more than any host has
            if scenario == "load_timeout":
                cmd += ["--model-load-timeout-s", "2"]
            proc = subprocess.run(cmd, capture_output=True, text=True, timeout=90, env=env)
            expect(proc.returncode == 0, f"agentd exit 0 ({proc.returncode}: {proc.stderr[-300:]})")
            report = json.loads(proc.stdout) if proc.stdout.strip() else {}
            model = report.get("model") or {}
            log = os.path.join(state, "commands.log")
            commands = open(log).read().split("\n") if os.path.exists(log) else []
            commands = [c for c in commands if c]
            kinds = [json.loads(line).get("kind") for line in open(trace)]
            if scenario == "started":
                expect(model.get("action") == "started", f"model started ({model})")
                expect("worker_started" in kinds, "the worker ran against the started model")
                expect(commands == [f"start {LLM}", f"stop {LLM}"], f"start then stop at exit ({commands})")
                expect("model_unloaded" in kinds, "model unloaded at shutdown (trace)")
                expect(kinds.index("model_acquire") < kinds.index("worker_started"), "model up before the worker")
            elif scenario == "admission":
                expect(model.get("action") == "admission_denied", f"admission denied ({model})")
                expect(report.get("fallback_reason") == "model_unavailable",
                       f"fallback model_unavailable ({report.get('fallback_reason')})")
                expect(not commands, f"nothing started ({commands})")
                expect("worker_started" not in kinds, "the worker was never started")
            elif scenario == "load_timeout":
                expect(model.get("action") == "load_timeout", f"load timeout ({model})")
                expect(report.get("fallback_reason") == "model_unavailable", "fallback model_unavailable")
                expect(commands == [f"start {LLM}", f"stop {LLM}"], f"started, then stopped ({commands})")
                expect("model_backoff" in kinds, "backoff recorded")
            elif scenario == "not_needed":
                expect(not model, f"no model section ({model})")
                expect(not commands, f"nothing started ({commands})")
            else:
                errors.append("unknown scenario")
        finally:
            hproc.terminate()
            hproc.wait(timeout=5)
            if server:
                server.shutdown()

    for e in errors:
        print("FAIL:", e, file=sys.stderr)
    if not errors:
        print(f"PASS model {scenario}")
    return 1 if errors else 0


if __name__ == "__main__":
    raise SystemExit(main())
