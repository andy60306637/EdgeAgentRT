#!/usr/bin/env python3
"""M4 recovery end to end on the host: real agentd + real edgeagent-helper over a Unix socket,
with tests/integration/fake_systemctl.sh standing in for systemd.

  recovery_check.py AGENTD HELPER SCENARIO

Scenarios:
  recovered        failed demo-worker -> rule diagnosis -> policy auto -> helper restart -> verified
  policy_denied    the culprit unit is not in agentd's policy: the helper is never called
  helper_denied    agentd's policy allows it, the helper's own allow-list does not
  peer_denied      the helper expects another uid: it refuses agentd
  replay           a request sent twice to the helper directly: the second is refused
  helper_down      no helper listening: outcome failed, nothing restarted, audit kept
"""

from __future__ import annotations

import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
FIXTURE = os.path.join(HERE, "..", "fixtures", "events", "service_failed_demo_worker.json")
WORKER = "edgeagent-demo-worker.service"


def write(path: str, text: str) -> None:
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)


def frame_exchange(sock_path: str, obj: dict) -> dict:
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(10)
    s.connect(sock_path)
    data = json.dumps(obj).encode()
    s.sendall(struct.pack(">I", len(data)) + data)
    hdr = b""
    while len(hdr) < 4:
        hdr += s.recv(4 - len(hdr))
    (n,) = struct.unpack(">I", hdr)
    body = b""
    while len(body) < n:
        body += s.recv(n - len(body))
    s.close()
    return json.loads(body)


def main() -> int:
    agentd, helper, scenario = sys.argv[1], sys.argv[2], sys.argv[3]
    errors: list[str] = []

    def expect(cond: bool, what: str) -> None:
        if not cond:
            errors.append(what)

    with tempfile.TemporaryDirectory() as tmp:
        state = os.path.join(tmp, "units")
        os.mkdir(state)
        write(os.path.join(state, WORKER),
              "Id=%s\nLoadState=loaded\nActiveState=failed\nSubState=failed\nResult=exit-code\n"
              "ExecMainStatus=3\nNRestarts=0\nMainPID=0\n" % WORKER)
        write(os.path.join(state, WORKER + ".after"),
              "Id=%s\nLoadState=loaded\nActiveState=active\nSubState=running\nResult=success\n"
              "ExecMainStatus=0\nNRestarts=0\nMainPID=4242\n" % WORKER)
        env = dict(os.environ, FAKE_SYSTEMCTL_STATE=state)
        fake = os.path.join(HERE, "fake_systemctl.sh")
        sock = os.path.join(tmp, "helper.sock")
        audit = os.path.join(tmp, "audit.jsonl")
        policy = os.path.join(tmp, "policy.json")
        units = {} if scenario == "policy_denied" else {WORKER: "auto"}
        write(policy, json.dumps({"version": 1, "restart_service": {
            "units": units, "cooldown_s": 300, "verify_timeout_s": 5, "stable_s": 1}}))
        hconf = os.path.join(tmp, "helper.json")
        helper_units = ["edgeagent-demo-backend.service"] if scenario == "helper_denied" else [WORKER]
        uid = os.getuid() + (1 if scenario == "peer_denied" else 0)
        write(hconf, json.dumps({"version": 1, "agentd_uid": uid, "units": helper_units, "cooldown_s": 60}))

        hproc = None
        if scenario != "helper_down":
            hproc = subprocess.Popen([helper, "--socket", sock, "--config", hconf, "--systemctl", fake,
                                      "--state-file", os.path.join(tmp, "helper-state.json")],
                                     env=env, stderr=subprocess.PIPE, text=True)
            for _ in range(100):
                if os.path.exists(sock):
                    break
                time.sleep(0.05)
            expect(os.path.exists(sock), "helper socket created")
            if os.path.exists(sock):
                expect((os.stat(sock).st_mode & 0o777) == 0o660, "helper socket is mode 0660")
        try:
            if scenario == "replay":
                req = {"version": 1, "type": "restart_service", "action_id": "t-a1", "task_id": "t",
                       "unit": WORKER, "reason": "failed", "nonce": "0123456789abcdef0123"}
                first = frame_exchange(sock, req)
                write(os.path.join(state, WORKER), open(os.path.join(state, WORKER)).read().replace(
                    "ActiveState=active", "ActiveState=failed"))
                second = frame_exchange(sock, req)
                expect(first.get("status") == "done", f"first request done (got {first})")
                expect(second.get("code") == "replay", f"second request refused as replay (got {second})")
            else:
                cmd = [agentd, "--event", FIXTURE, "--systemctl", fake, "--recovery-policy", policy,
                       "--helper-socket", sock, "--audit-log", audit, "--trace", os.path.join(tmp, "trace.jsonl")]
                proc = subprocess.run(cmd, capture_output=True, text=True, timeout=60, env=env)
                expect(proc.returncode == 0, f"agentd exit 0 (got {proc.returncode}: {proc.stderr[-300:]})")
                report = json.loads(proc.stdout) if proc.stdout.strip() else {}
                rec = report.get("recovery") or {}
                actions = rec.get("actions") or []
                code = actions[0].get("code") if actions else None
                helper_code = (actions[0].get("helper") or {}).get("code") if actions else None
                restarted = os.path.exists(os.path.join(state, "restarts.log"))
                audit_kinds = [json.loads(line)["kind"] for line in open(audit)] if os.path.exists(audit) else []
                if scenario == "recovered":
                    expect(rec.get("status") == "recovered", f"recovery recovered (got {rec})")
                    expect(restarted, "systemctl restart ran")
                    expect(audit_kinds == ["action_requested", "action_finished"], f"audit records {audit_kinds}")
                    v = (actions[0].get("verification") or {}) if actions else {}
                    expect(v.get("status") == "recovered", f"verification recovered (got {v})")
                elif scenario == "policy_denied":
                    expect(rec.get("status") == "denied" and code == "not_in_policy", f"denied by policy ({rec})")
                    expect(not restarted, "nothing restarted")
                    expect(audit_kinds == ["recovery_decision"], f"audit records {audit_kinds}")
                elif scenario in ("helper_denied", "peer_denied"):
                    want = "unit_not_allowed" if scenario == "helper_denied" else "peer_not_allowed"
                    expect(rec.get("status") == "denied" and helper_code == want, f"helper refused {want} ({rec})")
                    expect(not restarted, "nothing restarted")
                elif scenario == "helper_down":
                    expect(rec.get("status") == "failed" and helper_code == "helper_unreachable",
                           f"failed, helper unreachable ({rec})")
                    expect(not restarted, "nothing restarted")
                    expect(audit_kinds == ["action_requested", "action_finished"], f"audit records {audit_kinds}")
                else:
                    errors.append(f"unknown scenario {scenario}")
        finally:
            if hproc:
                hproc.terminate()
                try:
                    _, herr = hproc.communicate(timeout=5)
                except subprocess.TimeoutExpired:
                    hproc.kill()
                    _, herr = hproc.communicate()
                expect(hproc.returncode == 0, f"helper stopped cleanly on SIGTERM (rc {hproc.returncode})")
                expect('"helper_stopped"' in herr, "helper logged its stop")
                expect(not os.path.exists(sock), "helper removed its socket")

    for e in errors:
        print("FAIL:", e, file=sys.stderr)
    if not errors:
        print(f"PASS recovery {scenario}")
    return 1 if errors else 0


if __name__ == "__main__":
    raise SystemExit(main())
