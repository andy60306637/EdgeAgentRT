#!/usr/bin/env python3
"""Operator approvals (ADR-22) on the host: real agentd --daemon, real edgeagent-ctl, fake systemctl.

  approval_check.py AGENTD CTL SCENARIO

Scenarios:
  pending   backend at "approval": a failed backend gets an approval request (audited, nothing
            restarted). The control socket is mode 0600, and agentd's own user (this test's user;
            on the device also the AI worker's) is refused by edgeagent-ctl, for list, approve and investigate.
  startup   the control socket path: a stale socket of ours is replaced; a regular file is refused;
            --control-socket without --recovery-policy is refused.

The grant path needs a second uid (root), so it is exercised by the unit tests (recovery.approval,
recovery.gates) and on the device (benchmarks/runner/m4_e2e.py A1-A4).
"""

from __future__ import annotations

import json
import os
import select
import socket
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
BACKEND = "edgeagent-demo-backend.service"
WORKER = "edgeagent-demo-worker.service"


def write(path: str, text: str) -> None:
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)


def unit_state(active: str) -> str:
    sub = "failed" if active == "failed" else "running"
    result = "exit-code" if active == "failed" else "success"
    return ("Id=%%s\nLoadState=loaded\nActiveState=%s\nSubState=%s\nResult=%s\nExecMainStatus=%d\n"
            "NRestarts=0\nMainPID=0\n" % (active, sub, result, 7 if active == "failed" else 0))


def main() -> int:
    agentd, ctl, scenario = sys.argv[1], sys.argv[2], sys.argv[3]
    errors: list[str] = []

    def expect(cond: bool, what: str) -> None:
        if not cond:
            errors.append(what)

    with tempfile.TemporaryDirectory() as tmp:
        state = os.path.join(tmp, "units")
        os.mkdir(state)
        write(os.path.join(state, BACKEND), unit_state("failed") % BACKEND)
        write(os.path.join(state, WORKER), unit_state("active") % WORKER)
        env = dict(os.environ, FAKE_SYSTEMCTL_STATE=state)
        fake = os.path.join(HERE, "fake_systemctl.sh")
        policy = os.path.join(tmp, "policy.json")
        write(policy, json.dumps({"version": 1, "restart_service": {
            "units": {WORKER: "auto", BACKEND: "approval"}, "verify_timeout_s": 5, "stable_s": 1,
            "approval_ttl_s": 600}}))
        audit = os.path.join(tmp, "audit.jsonl")
        control = os.path.join(tmp, "control.sock")
        fifo = os.path.join(tmp, "events.fifo")
        base = [agentd, "--daemon", "--monitors", "none", "--systemctl", fake, "--recovery-policy", policy,
                "--helper-socket", os.path.join(tmp, "no-helper.sock"), "--audit-log", audit,
                "--trace", os.path.join(tmp, "trace.jsonl"), "--event-fifo", fifo]

        if scenario == "startup":
            # A stale socket of ours (left by a crash) is replaced.
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.bind(control)
            s.close()
            proc = subprocess.Popen(base + ["--control-socket", control], stdout=subprocess.DEVNULL,
                                    stderr=subprocess.PIPE, text=True, env=env)
            time.sleep(1.0)
            expect(proc.poll() is None, "agentd starts over a stale socket of its own")
            expect(os.path.exists(control) and (os.stat(control).st_mode & 0o777) == 0o600, "socket recreated 0600")
            proc.terminate()
            proc.wait(timeout=10)
            expect(not os.path.exists(control), "socket removed at stop")
            # Something else at the path: refused.
            write(control, "not a socket")
            p = subprocess.run(base + ["--control-socket", control], capture_output=True, text=True, env=env, timeout=10)
            expect(p.returncode == 2 and "not agentd's socket" in p.stderr, f"regular file refused ({p.returncode}: {p.stderr})")
            expect(open(control).read() == "not a socket", "the file is left alone")
            os.unlink(control)
            # No recovery policy: nothing to approve.
            bare = [a for a in base]
            i = bare.index("--recovery-policy")
            del bare[i:i + 2]
            p = subprocess.run(bare + ["--control-socket", control], capture_output=True, text=True, env=env, timeout=10)
            expect(p.returncode == 2 and "needs --recovery-policy" in p.stderr, f"needs a policy ({p.returncode}: {p.stderr})")
        elif scenario == "pending":
            proc = subprocess.Popen(base + ["--control-socket", control], stdout=subprocess.PIPE,
                                    stderr=subprocess.PIPE, text=True, env=env)
            try:
                for _ in range(100):
                    if os.path.exists(control) and os.path.exists(fifo):
                        break
                    time.sleep(0.05)
                expect(os.path.exists(control), "control socket created")
                expect((os.stat(control).st_mode & 0o777) == 0o600, "control socket is mode 0600")
                with open(fifo, "w") as f:
                    f.write(json.dumps({"type": "service_failed", "source": "test", "severity": "critical",
                                        "resource_id": BACKEND}) + "\n")
                report = {}
                deadline = time.time() + 30
                while time.time() < deadline and not report:
                    r, _, _ = select.select([proc.stdout], [], [], 0.5)
                    if r:
                        line = proc.stdout.readline()
                        if line.strip():
                            report = json.loads(line)
                rec = report.get("recovery") or {}
                actions = rec.get("actions") or []
                a = actions[0] if actions else {}
                expect(rec.get("status") == "pending_approval" and a.get("code") == "approval_required",
                       f"approval requested ({rec})")
                approval_id = a.get("approval_id", "")
                expect(len(approval_id) == 32, f"a 32-hex approval id ({approval_id!r})")
                expect("edgeagent-ctl approve" in a.get("detail", ""), "the report says how to approve")
                expect(not os.path.exists(os.path.join(state, "restarts.log")), "nothing restarted")
                kinds = [json.loads(line)["kind"] for line in open(audit)] if os.path.exists(audit) else []
                expect(kinds == ["approval_requested"], f"audit records {kinds}")
                # agentd's own user cannot list or approve (on the device the AI worker runs as it).
                for args in (["list"], ["approve", approval_id or "0" * 32, BACKEND], ["investigate", BACKEND]):
                    p = subprocess.run([ctl, "--socket", control, "--json"] + args, capture_output=True, text=True,
                                       timeout=10)
                    reply = json.loads(p.stdout) if p.stdout.strip() else {}
                    expect(p.returncode == 1 and reply.get("code") == "peer_not_allowed",
                           f"{args[0]} by agentd's uid refused ({p.returncode}: {p.stdout} {p.stderr})")
                # A broken frame does not take the control thread down.
                s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                s.connect(control)
                s.sendall(b"\xff\xff\xff\xffjunk")
                s.close()
                p = subprocess.run([ctl, "--socket", control, "list"], capture_output=True, text=True, timeout=10)
                expect(p.returncode == 1 and "peer_not_allowed" in p.stdout, f"still serving ({p.stdout})")
                # Usage errors and an absent socket are exit 2.
                p = subprocess.run([ctl, "--socket", control, "approve", "x"], capture_output=True, text=True)
                expect(p.returncode == 2, "usage error is exit 2")
                p = subprocess.run([ctl, "--socket", os.path.join(tmp, "absent.sock"), "list"], capture_output=True,
                                   text=True)
                expect(p.returncode == 2, "connection error is exit 2")
                expect(not os.path.exists(os.path.join(state, "restarts.log")), "still nothing restarted")
                kinds = [json.loads(line)["kind"] for line in open(audit)] if os.path.exists(audit) else []
                expect(kinds == ["approval_requested"], f"no decision audited ({kinds})")
            finally:
                proc.terminate()
                proc.wait(timeout=10)
            trace = [json.loads(line) for line in open(os.path.join(tmp, "trace.jsonl")) if line.strip()]
            ctl_recs = [t for t in trace if t.get("kind") == "control_request"]
            expect(len(ctl_recs) == 4 and all(t.get("code") == "peer_not_allowed" for t in ctl_recs),
                   f"control requests traced ({ctl_recs})")
            expect(any(t.get("kind") == "control_bad_frame" for t in trace), "bad frame traced")
        else:
            errors.append(f"unknown scenario {scenario}")

    for e in errors:
        print("FAIL:", e)
    print("approval_check", scenario, "OK" if not errors else "FAILED")
    return 0 if not errors else 1


if __name__ == "__main__":
    sys.exit(main())
