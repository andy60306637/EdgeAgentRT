# on the board: final build (config comparison + CPU-time fix)
. /root/cw_lib.sh
bootid=$(cat /proc/sys/kernel/random/boot_id)
echo "0 simapp: $(systemctl show $U -p ActiveEnterTimestamp --value), CPU $(( $(systemctl show $U -p CPUUsageNSec --value) / 1000000000 )) s"
systemctl stop agentd
for b in agentd edgeagent-ctl; do cp /root/cw-final/$b /usr/bin/$b.new && mv /usr/bin/$b.new /usr/bin/$b; done
sha256sum /usr/bin/agentd /usr/bin/edgeagent-ctl | cut -c1-12
T0=$(date +%s); systemctl start agentd; sleep 20
systemctl restart $U; sleep 85
echo "1 normal restart after a long run, 85 s: tasks $(all), $(st)"
journalctl -u $U -b -o cat --no-pager --since "@$T0" | grep Consumed
T0=$(date +%s); mkdir -p $D; printf '[Service]\nEnvironment=EDGEAGENT_CW_TEST=1\n' > $D/cw-test.conf; systemctl daemon-reload
systemctl restart $U; T1=$(date +%s)
i=0; while [ $(ev) = 0 ] && [ $i -lt 85 ]; do sleep 2; i=$((i+2)); done
echo "2 started with a changed unit: config events $(ev) after $(( $(date +%s) - T1 )) s, app $(systemctl is-active $U)"
sleep 15; j | grep '"kind":"task_started"' | grep -o '"data":{.*' | cut -c1-500
T0=$(date +%s); rm -f $D/cw-test.conf; rmdir $D 2>/dev/null; systemctl daemon-reload; systemctl restart $U; sleep 75
echo "3 set back, 75 s: tasks $(all), $(st), app $(systemctl is-active $U)"
for u in agentd $U nvargus-daemon; do echo $u $(systemctl is-active $u) $(systemctl show $u -p NRestarts --value); done
grep VmRSS /proc/$(pidof agentd)/status /proc/$(pidof nvargus-daemon)/status; dmesg | grep -c -i "out of memory"
