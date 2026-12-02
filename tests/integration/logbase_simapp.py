#!/usr/bin/env python3
"""edgeagent-logbase on real edgeagent-simapp logs (CTest: logbase.simapp).

Learns a baseline from normal runs of the app, then checks held-out normal runs (must be
"normal": no false alarm) and fault runs (each must show its expected deviation).

  logbase_simapp.py SIMAPP LOGBASE PEER_SIM
"""

import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

FAILS = []


def check(cond, what):
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        FAILS.append(what)


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


class Lab:
    def __init__(self, simapp, peer_sim):
        self.simapp, self.peer_sim = simapp, peer_sim
        self.d = tempfile.mkdtemp(prefix="logbase-simapp-")
        os.makedirs(f"{self.d}/run")
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", f"{self.d}/k.pem",
                        "-out", f"{self.d}/c.pem", "-days", "2", "-subj", "/CN=lb"], check=True, capture_output=True)
        self.port = free_port()

    def conf(self, **over):
        c = dict(version="1.4.2", state_dir=f"{self.d}/state", log_file=f"{self.d}/log/app.log",
                 log_properties=f"{self.d}/none", fault_log=f"{self.d}/run/faults.log",
                 scenario=f"{self.d}/run/scenario.conf", data_dir=f"{self.d}/state/data", video_source="test",
                 interface="lo", listen_address="interface", cert_file=f"{self.d}/c.pem", key_file=f"{self.d}/k.pem",
                 listen_port=str(self.port), peer_wait_ms="1500", heartbeat_s="1", stall_s="3",
                 network_wait_ms="2000", slow_frame_per_mille="0")
        c.update(over)
        path = f"{self.d}/app.conf"
        with open(path, "w") as f:
            f.write("".join(f"{k} = {v}\n" for k, v in c.items()))
        return path

    def run(self, seconds, scenario=None, peer=False, **over):
        sc = f"{self.d}/run/scenario.conf"
        if os.path.exists(sc):
            os.remove(sc)
        if scenario:
            with open(sc, "w") as f:
                f.write(scenario + "\n")
            os.chmod(sc, 0o600)
        p = subprocess.Popen([self.simapp, "--config", self.conf(**over), "--trust-own-scenario"],
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if peer:
            time.sleep(0.5)
            subprocess.run([sys.executable, self.peer_sim, "--host", "127.0.0.1", "--port", str(self.port),
                            "--cafile", f"{self.d}/c.pem", "--interval", "1", "--duration", "2"],
                           capture_output=True, timeout=30)
        try:
            out, _ = p.communicate(timeout=seconds)
        except subprocess.TimeoutExpired:
            p.send_signal(signal.SIGTERM)
            out, _ = p.communicate(timeout=15)
        return out


def main():
    simapp, logbase, peer_sim = sys.argv[1:4]
    if not shutil.which("openssl"):
        print("SKIP: no openssl CLI")
        return 0
    lab = Lab(simapp, peer_sim)
    learn_log = ""
    for i in range(6):
        learn_log += lab.run(6, peer=(i % 3 == 0), seed=str(i + 1))
    with open(f"{lab.d}/learn.log", "w") as f:
        f.write(learn_log)
    r = subprocess.run([logbase, "learn", "--out", f"{lab.d}/baseline.json", "--text", f"{lab.d}/learn.log",
                        "--run-start", "code=I010"], capture_output=True, text=True)
    print(r.stdout.strip())
    check(r.returncode == 0, "learned a baseline from 6 normal runs")

    def checked(name, log):
        path = f"{lab.d}/{name}.log"
        with open(path, "w") as f:
            f.write(log)
        r = subprocess.run([logbase, "check", "--baseline", f"{lab.d}/baseline.json", "--text", path,
                            "--run-start", "code=I010"], capture_output=True, text=True)
        try:
            return json.loads(r.stdout)
        except json.JSONDecodeError:
            print(r.stderr)
            return {"verdict": "error", "deviations": []}

    def kinds(res, kind, part=""):
        hit = any(d["kind"] == kind and part in (d.get("template", "") + d.get("to", "")) for d in res["deviations"])
        if not hit:
            print(f"     (no {kind} {part}; got: " +
                  "; ".join(f"{d['kind']}:{(d.get('template') or d.get('to') or '')[:60]}" for d in res["deviations"]) + ")")
        return hit

    for i in range(2):
        res = checked(f"normal{i}", lab.run(6, peer=(i == 0), seed=str(100 + i)))
        check(res["verdict"] == "normal", f"held-out normal run {i}: {res['verdict']} "
              f"{[d['kind'] + ':' + d.get('template', '')[:50] for d in res['deviations']]}")

    res = checked("long", lab.run(14, seed="200"))
    check(res["verdict"] == "normal", f"held-out normal run twice as long: {res['verdict']} "
          f"{[d['kind'] + ':' + d.get('key', '') for d in res['deviations']]}")

    res = checked("slow", lab.run(8, "slow stage=network delay_ms=3000"))
    check(kinds(res, "spine_slow", "I049"), "slow network stage -> spine_slow at I049")

    res = checked("crash", lab.run(6, "crash stage=tls signal=abrt"))
    check(kinds(res, "spine_stopped", "I069") and "I060" in res["spine"].get("last_reached", ""),
          f"crash at tls -> init stops after I060 ({res['spine'].get('last_reached', '')[:60]})")

    res = checked("nonet", lab.run(8, interface="simapp-none0"))
    # (the interface name is changed in the config to fake a dead network on the host, so the config
    # line I019 and the waiting line I040 differ too; init is reported stopped at I040 or I049)
    check(kinds(res, "novel", "E045") and (kinds(res, "spine_stopped", "I040") or kinds(res, "spine_stopped", "I049")),
          "missing interface -> E045 novel, init stopped at the network stage")

    expired = f"{lab.d}/expired.pem"
    made = subprocess.run([sys.executable, "-c", f"""
import datetime
from cryptography import x509
from cryptography.x509.oid import NameOID
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import rsa
k = rsa.generate_private_key(public_exponent=65537, key_size=2048)
n = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "old")])
now = datetime.datetime.now(datetime.timezone.utc)
c = (x509.CertificateBuilder().subject_name(n).issuer_name(n).public_key(k.public_key())
     .serial_number(1).not_valid_before(now - datetime.timedelta(days=400))
     .not_valid_after(now - datetime.timedelta(days=30)).sign(k, hashes.SHA256()))
open("{expired}", "wb").write(c.public_bytes(serialization.Encoding.PEM))
open("{expired}.key", "wb").write(k.private_bytes(serialization.Encoding.PEM,
     serialization.PrivateFormat.TraditionalOpenSSL, serialization.NoEncryption()))
"""], capture_output=True)
    if made.returncode == 0 and os.path.exists(expired):
        res = checked("expired", lab.run(6, cert_file=expired, key_file=expired + ".key"))
        check(kinds(res, "novel", "E066"), "expired certificate -> E066 novel")
    else:
        print("skip expired certificate (cannot build one with this Python's cryptography)")

    res = checked("mislead", lab.run(6, "mislead after_s=3 area=network"))
    check(kinds(res, "novel", "N145"), "misleading network error -> N145 novel")

    res = checked("leak", lab.run(9, "leak after_s=3 rate_mib_s=20 max_mib=150"))
    check(kinds(res, "value_out_of_range", "H100") or kinds(res, "rate_out_of_range", "H100"),
          "memory leak -> heartbeat rss_kib out of range")

    res = checked("hang", lab.run(10, "hang thread=video after_s=3"))
    check(kinds(res, "novel", "H190"), "hung video thread -> H190 novel")

    shutil.rmtree(lab.d, ignore_errors=True)
    print(f"{len(FAILS)} failed" if FAILS else "logbase on simapp: all checks passed")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
