#!/usr/bin/env python3
"""Host smoke test for edgeagent-simapp (CTest: simapp.smoke).

Runs the real binary on the build host with interface `lo`, the test-pattern video source and
peer_sim as the peer, and checks the product log by code:
  1. normal run: init stages 1..9 in order, peer registered, heartbeat, clean shutdown;
  2. crash at the tls stage: SIGABRT, a ground-truth line, no shutdown line; the next start
     reports the unclean end (W002);
  3. missing interface: the network stage times out (E045) and the app exits with code 3;
  4. a scenario not owned by the trusted uid is refused (W004) and nothing is injected.

  simapp_smoke.py SIMAPP_BINARY PEER_SIM_SCRIPT
"""

import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

FAILS = []


def check(cond, what):
    if not cond:
        FAILS.append(what)
        print("FAIL:", what)


def codes(text):
    return re.findall(r"code=([A-Z]\d{3})", text)


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def write_config(d, port, extra=""):
    path = os.path.join(d, "app.conf")
    with open(path, "w") as f:
        f.write(f"""version = 1.4.2
state_dir = {d}/state
log_file = {d}/log/app.log
log_properties = {d}/none.properties
fault_log = {d}/run/faults.log
scenario = {d}/run/scenario.conf
data_dir = {d}/state/data
video_source = test
interface = lo
listen_address = interface
cert_file = {d}/server.crt
key_file = {d}/server.key
listen_port = {port}
peer_wait_ms = 4000
heartbeat_s = 2
{extra}""")
    return path


def run(binary, conf, seconds, extra_args=()):
    p = subprocess.Popen([binary, "--config", conf, *extra_args], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         text=True)
    try:
        out, _ = p.communicate(timeout=seconds)
    except subprocess.TimeoutExpired:
        p.send_signal(signal.SIGTERM)
        out, _ = p.communicate(timeout=15)
    return p.returncode, out


def main():
    binary, peer_sim = sys.argv[1], sys.argv[2]
    if not shutil.which("openssl"):
        print("SKIP: no openssl CLI")
        return 0
    d = tempfile.mkdtemp(prefix="simapp-smoke-")
    os.makedirs(f"{d}/run")
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", f"{d}/server.key",
                    "-out", f"{d}/server.crt", "-days", "2", "-subj", "/CN=simapp-smoke"],
                   check=True, capture_output=True)
    port = free_port()
    conf = write_config(d, port)

    # 1. normal run with a peer
    app = subprocess.Popen([binary, "--config", conf], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    time.sleep(1.5)
    peer = subprocess.run([sys.executable, peer_sim, "--host", "127.0.0.1", "--port", str(port), "--cafile",
                           f"{d}/server.crt", "--interval", "1", "--duration", "4"], capture_output=True, text=True,
                          timeout=30)
    time.sleep(1)
    app.send_signal(signal.SIGTERM)
    out, _ = app.communicate(timeout=15)
    c = codes(out)
    check(app.returncode == 0, f"normal run exit {app.returncode}")
    order = ["I010", "I019", "I020", "I029", "I030", "I039", "I040", "I049", "I050", "I060", "I069", "I070", "I079",
             "I080", "I089", "I090", "I099"]
    seq = [x for x in c if x in order]
    check(seq == order, f"init order {seq}")
    for need in ("N100", "N110", "H100", "N130", "S901", "S900"):
        check(need in c, f"normal run has {need}")
    check('"registered"' in peer.stdout and '"response"' in peer.stdout, "peer_sim registered and got responses")
    check(not os.path.exists(f"{d}/state/running"), "running marker removed on clean shutdown")
    with open(f"{d}/log/app.log") as f:
        check("code=I099" in f.read(), "rolling file log written")

    # 2. crash at the tls stage
    with open(f"{d}/run/scenario.conf", "w") as f:
        f.write("crash stage=tls signal=abrt\n")
    os.chmod(f"{d}/run/scenario.conf", 0o600)
    rc, out = run(binary, conf, 10, ["--trust-own-scenario"])
    check(rc == -signal.SIGABRT, f"crash exit {rc}")
    check(codes(out)[-1] == "I060", f"crash: last line is the tls stage start, got {codes(out)[-1:]}")
    check("S900" not in codes(out), "crash: no shutdown line")
    with open(f"{d}/run/faults.log") as f:
        check("inject crash stage=tls signal=abrt" in f.read(), "crash: ground truth written")
    os.remove(f"{d}/run/scenario.conf")
    rc, out = run(binary, conf, 6)
    check("W002" in codes(out), "after crash: unclean end reported")

    # 3. missing interface
    conf3 = write_config(d, port, "network_wait_ms = 2000\n")
    with open(conf3) as f:
        text = f.read().replace("interface = lo", "interface = simapp-none0")
    with open(conf3, "w") as f:
        f.write(text)
    rc, out = run(binary, conf3, 15)
    check(rc == 3, f"missing interface exit {rc}")
    check("E045" in codes(out) and "W041" in codes(out), "missing interface: W041 retries and E045")

    # 4. scenario owned by us, without the test flag: refused (as root it would be trusted)
    if os.geteuid() == 0:
        print("SKIP 4: running as root")
        shutil.rmtree(d, ignore_errors=True)
        return 1 if FAILS else 0
    conf = write_config(d, port)
    with open(f"{d}/run/scenario.conf", "w") as f:
        f.write("crash stage=tls signal=abrt\n")
    os.chmod(f"{d}/run/scenario.conf", 0o600)
    rc, out = run(binary, conf, 6)
    check("W004" in codes(out), "untrusted scenario refused")
    check(rc == 0 and "I099" in codes(out), f"untrusted scenario: normal run (exit {rc})")

    shutil.rmtree(d, ignore_errors=True)
    if FAILS:
        print(f"{len(FAILS)} check(s) failed")
        return 1
    print("simapp smoke: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
