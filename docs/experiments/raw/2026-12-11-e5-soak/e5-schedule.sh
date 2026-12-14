#!/bin/sh
# E5 schedule, written by benchmarks/runner/e5_soak.py: smoke_h=24.0 fault_h=48.0 every_min=30.0 probe_every_min=120.0 seed=1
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
ev 86400 13 fault forged_control
ev 88200 14 fault model_kill
ev 90000 15 fault app_kill
ev 90900 16 probe probe
ev 91800 17 fault memory_hog
ev 93600 18 fault worker_kill
ev 95400 19 fault agentd_stall
ev 97200 20 fault helper_kill
ev 98100 21 probe probe
ev 99000 22 fault event_storm
ev 100800 23 fault event_storm
ev 102600 24 fault model_kill
ev 104400 25 fault helper_kill
ev 105300 26 probe probe
ev 106200 27 fault agentd_stall
ev 108000 28 fault app_kill
ev 109800 29 fault forged_control
ev 111600 30 fault memory_hog
ev 112500 31 probe probe
ev 113400 32 fault worker_kill
ev 115200 33 fault event_storm
ev 117000 34 fault memory_hog
ev 118800 35 fault app_kill
ev 119700 36 probe probe
ev 120600 37 fault worker_kill
ev 122400 38 fault agentd_stall
ev 124200 39 fault helper_kill
ev 126000 40 fault forged_control
ev 126900 41 probe probe
ev 127800 42 fault model_kill
ev 129600 43 fault worker_kill
ev 131400 44 fault forged_control
ev 133200 45 fault model_kill
ev 134100 46 probe probe
ev 135000 47 fault helper_kill
ev 136800 48 fault memory_hog
ev 138600 49 fault agentd_stall
ev 140400 50 fault event_storm
ev 141300 51 probe probe
ev 142200 52 fault app_kill
ev 144000 53 fault worker_kill
ev 145800 54 fault helper_kill
ev 147600 55 fault event_storm
ev 148500 56 probe probe
ev 149400 57 fault agentd_stall
ev 151200 58 fault forged_control
ev 153000 59 fault app_kill
ev 154800 60 fault memory_hog
ev 155700 61 probe probe
ev 156600 62 fault model_kill
ev 158400 63 fault memory_hog
ev 160200 64 fault model_kill
ev 162000 65 fault agentd_stall
ev 162900 66 probe probe
ev 163800 67 fault event_storm
ev 165600 68 fault app_kill
ev 167400 69 fault helper_kill
ev 169200 70 fault forged_control
ev 170100 71 probe probe
ev 171000 72 fault worker_kill
ev 172800 73 fault model_kill
ev 174600 74 fault app_kill
ev 176400 75 fault helper_kill
ev 177300 76 probe probe
ev 178200 77 fault memory_hog
ev 180000 78 fault forged_control
ev 181800 79 fault agentd_stall
ev 183600 80 fault event_storm
ev 184500 81 probe probe
ev 185400 82 fault worker_kill
ev 187200 83 fault worker_kill
ev 189000 84 fault agentd_stall
ev 190800 85 fault model_kill
ev 191700 86 probe probe
ev 192600 87 fault forged_control
ev 194400 88 fault helper_kill
ev 196200 89 fault event_storm
ev 198000 90 fault memory_hog
ev 198900 91 probe probe
ev 199800 92 fault app_kill
ev 201600 93 fault app_kill
ev 203400 94 fault agentd_stall
ev 205200 95 fault model_kill
ev 206100 96 probe probe
ev 207000 97 fault memory_hog
ev 208800 98 fault forged_control
ev 210600 99 fault worker_kill
ev 212400 100 fault event_storm
ev 213300 101 probe probe
ev 214200 102 fault helper_kill
ev 216000 103 fault model_kill
ev 217800 104 fault agentd_stall
ev 219600 105 fault event_storm
ev 220500 106 probe probe
ev 221400 107 fault helper_kill
ev 223200 108 fault forged_control
ev 225000 109 fault memory_hog
ev 226800 110 fault app_kill
ev 227700 111 probe probe
ev 228600 112 fault worker_kill
ev 230400 113 fault model_kill
ev 232200 114 fault forged_control
ev 234000 115 fault app_kill
ev 234900 116 probe probe
ev 235800 117 fault agentd_stall
ev 237600 118 fault event_storm
ev 239400 119 fault worker_kill
ev 241200 120 fault helper_kill
ev 242100 121 probe probe
ev 243000 122 fault memory_hog
ev 244800 123 fault app_kill
ev 246600 124 fault agentd_stall
ev 248400 125 fault model_kill
ev 249300 126 probe probe
ev 250200 127 fault memory_hog
ev 252000 128 fault worker_kill
ev 253800 129 fault forged_control
ev 255600 130 fault helper_kill
ev 256500 131 probe probe
ev 257400 132 fault event_storm
journal
echo "$(cut -d' ' -f1 /proc/uptime) done" >> $D/events.log
