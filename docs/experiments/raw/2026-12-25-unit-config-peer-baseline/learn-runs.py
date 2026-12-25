"""simapp log-baseline runs with and without the peer (2026-12-25). Plan fixed before the run:
 1 boot run, no peer, 240 s   2 peer 2 s already running at the start, 240 s
 3 peer 2 s joins at 30 s and leaves at 210 s, 260 s   4 peer 10 s already running, 300 s
 5 peer 10 s joins at 30 s, leaves at 150 s, returns at 200 s, 300 s   6 no peer, 240 s
agentd is stopped for the learning runs (its model must not disturb them)."""
import subprocess, sys, time, os
sys.path.insert(0, "/home/andy/proj/EdgeAgentRT/tools/eval")
import c1_eval
from c1_eval import Board, Peer, UNIT, log
OUT = os.path.expanduser("~/c2-p1b/learn")
b = Board("192.168.0.200", False)
ca = os.path.join(OUT, "server.crt")
open(ca, "w").write(b.sh(f"cat {c1_eval.CERT}"))
def ready(t0=0):
    end = time.time() + 120
    boot = b.boot_id()
    while time.time() < end:
        if any("code=I099" in m for *_, m in b.journal(UNIT, boot, t0)): return
        time.sleep(3)
    raise SystemExit("app not ready")
def restart():
    t = b.mono_ms(); b.sh(f"systemctl restart {UNIT}"); ready(t); return time.time()
n = 0
def peer(iv):
    global n; n += 1
    p = Peer("192.168.0.200", ca, f"{OUT}/peer{n}.jsonl"); p.start("normal", iv); return p
def until(t0, s): time.sleep(max(0, t0 + s - time.time()))
old = b.boot_id()
log("since " + b.sh("date -u '+%Y-%m-%d %H:%M:%S'").strip()); log("reboot"); b.sh("(sleep 1; systemctl reboot) >/dev/null 2>&1 &", check=False)
time.sleep(25)
end = time.time() + 300
while time.time() < end:
    try:
        if b.up() and b.boot_id() != old: break
    except Exception: pass
    time.sleep(3)
else: raise SystemExit("board did not come back")
b.sh("systemctl stop agentd"); log("up, agentd stopped"); ready(); t = time.time()
until(t, 240)
p = peer(2); time.sleep(5); log("run 2"); t = restart(); until(t, 240); 
log("run 3"); p.stop(); t = restart(); until(t, 30); p = peer(2); until(t, 210); p.stop(); until(t, 260)
p = peer(10); time.sleep(5); log("run 4"); t = restart(); until(t, 300); p.stop()
log("run 5"); t = restart(); until(t, 30); p = peer(10); until(t, 150); p.stop(); until(t, 200); p = peer(10); until(t, 300); p.stop()
log("run 6"); t = restart(); until(t, 240)
restart(); log("done; run 7 (not learned) is going")
