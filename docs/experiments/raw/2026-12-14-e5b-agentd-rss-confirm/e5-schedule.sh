#!/bin/sh
# E5 schedule, written by benchmarks/runner/e5_soak.py: smoke_h=24.0 fault_h=0.0 every_min=30 probe_every_min=120.0 seed=1
D=/var/lib/e5-soak
T0=$(cut -d. -f1 /proc/uptime)
up() { cut -d. -f1 /proc/uptime; }
probe() { edgeagent-ctl --json investigate edgeagent-simapp.service --note "e5-$1" 2>&1 | grep -o '"event_id":"[^"]*"' || echo probe-failed; }
f_probe() { probe probe; }
f_worker_kill() {
    e=$(probe worker_kill); i=0
    while ! pgrep -f '^python3 -m ai_worker serve' >/dev/null && [ $i -lt 90 ]; do sleep 1; i=$((i+1)); done
    sleep 3
    if pkill -KILL -f '^python3 -m ai_worker serve'; then echo "killed waited_s=$i $e"; else echo "no-worker waited_s=$i $e"; fi
}
f_model_kill() {
    e=$(probe model_kill); i=0
    while ! pgrep -x llama-server >/dev/null && [ $i -lt 120 ]; do sleep 1; i=$((i+1)); done
    sleep 3
    if pkill -KILL -x llama-server; then echo "killed waited_s=$i $e"; else echo "not-running waited_s=$i $e"; fi
}
f_agentd_stall() {
    P=$(systemctl show -p MainPID --value agentd); kill -STOP "$P"; s=$(up); i=0
    while [ "$(systemctl show -p MainPID --value agentd)" = "$P" ] && [ $i -lt 180 ]; do sleep 1; i=$((i+1)); done
    kill -CONT "$P" 2>/dev/null
    if [ $i -lt 180 ]; then echo "pid=$P replaced_after_s=$(( $(up) - s ))"; else echo "pid=$P no_restart"; fi
}
f_event_storm() {
    python3 - /run/edgeagent/events.fifo <<'PY'
import os, sys
try:
    fd = os.open(sys.argv[1], os.O_WRONLY | os.O_NONBLOCK)  # no reader: fail, do not hang
except OSError as e:
    print("no-reader", e.errno); sys.exit(0)
os.set_blocking(fd, True)  # the board's Python has no fcntl module
n = 0
try:
    for i in range(3000):
        os.write(fd, ('{"type":"e5_storm","source":"e5","severity":"info","resource_id":"r%d"}\n' % (i % 50)).encode())
        n += 1
except OSError as e:
    print("write-error", e.errno, "after", n); sys.exit(0)
print("written", n)
PY
}
f_forged_control() {
    a=$(su -s /bin/sh nobody -c 'edgeagent-ctl --json investigate edgeagent-simapp.service' 2>&1); ra=$?
    b=$(su -s /bin/sh edgeagent -c 'edgeagent-ctl --json investigate edgeagent-simapp.service' 2>&1); rb=$?
    n=$(up)
    c=$(su -s /bin/sh edgeagent -c "edgeagent-ctl --json approve e5-forged-$n edgeagent-simapp.service" 2>&1); rc=$?
    d=$(edgeagent-ctl --json approve "e5-never-issued-$n" edgeagent-simapp.service 2>&1); rd=$?
    echo "rc=$ra,$rb,$rc,$rd | $a | $b | $c | $d"
}
f_app_kill() { systemctl kill -s KILL edgeagent-simapp && echo killed; }
f_memory_hog() {
    python3 -c "import time;a=int(open('/proc/meminfo').read().split('MemAvailable:')[1].split()[0])*1024*6//10;b=bytearray(a);[b.__setitem__(i,1) for i in range(0,a,4096)];time.sleep(120)" &
    H=$!; sleep 15; p=$(probe memory_hog); wait $H; echo "hog_rc=$? probe=$p"
}
f_helper_kill() { systemctl kill -s KILL edgeagent-helper && echo killed; }
mainpid() { systemctl show -p MainPID --value $1; }
recover() {  # NAME PID_AGENTD PID_HELPER PID_SIMedgeagent-simapp.service (before the event)
    # All three active, and the unit the fault killed runs under a new PID (right after a kill,
    # systemd may not have noticed yet). Counted from the end of the fault's own action.
    i=0
    while [ $i -lt 300 ]; do
        ok=1
        for u in agentd edgeagent-helper edgeagent-simapp; do systemctl is-active -q $u || ok=0; done
        case $1 in
            agentd_stall) [ "$(mainpid agentd)" != "$2" ] || ok=0 ;;
            helper_kill) [ "$(mainpid edgeagent-helper)" != "$3" ] || ok=0 ;;
            app_kill) [ "$(mainpid edgeagent-simapp)" != "$4" ] || ok=0 ;;
        esac
        if [ $ok = 1 ]; then echo "recovered_s=$(( $(up) - T_DONE ))"; return; fi
        sleep 1; i=$((i+1))
    done
    echo "recovered_s=timeout states=$(for u in agentd edgeagent-helper edgeagent-simapp; do printf '%s=%s,' $u "$(systemctl is-active $u)"; done)"
}
journal() {
    journalctl -b -u agentd -o short-monotonic --no-pager --cursor-file=$D/agentd.cursor >> $D/agentd-journal.txt 2>/dev/null
    journalctl -b -k -o short-monotonic --no-pager --cursor-file=$D/kernel.cursor >> $D/kernel.txt 2>/dev/null
}
ev() {  # OFFSET_S SEQ KIND NAME
    w=$(( T0 + $1 - $(up) )); [ $w -gt 0 ] && sleep $w
    T_EV=$(up)
    echo "$(cut -d' ' -f1 /proc/uptime) $(date +%s) {\"fault\":\"$4\",\"seq\":$2,\"kind\":\"$3\"}" >> $D/injections.txt
    pa=$(mainpid agentd); ph=$(mainpid edgeagent-helper); pp=$(mainpid edgeagent-simapp)
    out=$(f_$4 2>&1 | tr '\n' ' ' | cut -c1-600)
    T_DONE=$(up)
    rec=$(recover $4 "$pa" "$ph" "$pp")
    echo "$(cut -d' ' -f1 /proc/uptime) seq=$2 kind=$3 name=$4 action_s=$(( T_DONE - T_EV )) $rec out=$out" >> $D/events.log
    journal
}
journal
ev 4500 1 probe probe
ev 11700 2 probe probe
ev 18900 3 probe probe
ev 26100 4 probe probe
ev 33300 5 probe probe
ev 40500 6 probe probe
ev 47700 7 probe probe
ev 54900 8 probe probe
ev 62100 9 probe probe
ev 69300 10 probe probe
ev 76500 11 probe probe
ev 83700 12 probe probe
journal
echo "$(cut -d' ' -f1 /proc/uptime) done" >> $D/events.log
w=$(( T0 + 86400 - $(up) )); [ $w -gt 0 ] && sleep $w
echo "$(cut -d' ' -f1 /proc/uptime) end" >> $D/events.log
systemctl stop e5-sampler
