#!/bin/sh
# G live check on the board: agentd's app monitor watches simapp (baseline learned, high_only =
# rss_kib); load the model and watch for app_anomaly. Prints simapp's rss_kib before and after.
set -u
rss() { journalctl -u edgeagent-simapp --since "$1" --no-pager -o cat | grep -o 'rss_kib=[0-9]*' | cut -d= -f2; }
T0=$(date "+%Y-%m-%d %H:%M:%S")
echo "start $T0"
journalctl -u agentd -b --no-pager -o cat | grep app_monitor_state | tail -n 1 | cut -c1-200
B=$(rss "-2min" | sort -n | sed -n '1p;$p' | tr '\n' ' ')
echo "simapp rss_kib min/max in the 2 min before: $B"
free -m | sed -n 2p
systemctl start edgeagent-llm
for i in $(seq 1 90); do python3 -c "import urllib.request as u;u.urlopen('http://127.0.0.1:8080/health',timeout=2)" 2>/dev/null && break; sleep 1; done
echo "model ready after ${i} s"; free -m | sed -n 2p
sleep 150
A=$(rss "$T0" | sort -n | sed -n '1p;$p' | tr '\n' ' ')
echo "simapp rss_kib min/max since the start: $A"
echo "app_anomaly events since the start: $(journalctl -u agentd --since "$T0" --no-pager -o cat | grep -c '"app_anomaly"')"
journalctl -u agentd --since "$T0" --no-pager -o cat | grep -E 'app_anomaly|app_monitor_state|deviat' | cut -c1-240 | tail -n 5
systemctl stop edgeagent-llm
echo "end $(date "+%H:%M:%S")"
