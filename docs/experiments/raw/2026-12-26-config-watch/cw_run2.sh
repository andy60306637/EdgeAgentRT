#!/bin/sh
# host side: report, agentd restart, reboot with the difference in place, then set back
B=~/c2-p1b/b.sh
sleep 25; $B 'sh -s' < ~/c2-p1b/cw_rep.sh
$B '. /root/cw_lib.sh; T0=$(date +%s); systemctl restart agentd; sleep 25; echo "3 agentd restarted, 25 s: config events $(ev), tasks $(all), $(st)"; sync; systemctl reboot'
sleep 30; i=0; until $B true 2>/dev/null || [ $i -gt 30 ]; do sleep 3; i=$((i+1)); done
$B '. /root/cw_lib.sh; T0=0; while [ $(cut -d. -f1 /proc/uptime) -lt 130 ]; do sleep 2; done; echo "4 rebooted, up $(cut -d. -f1 /proc/uptime) s: config events $(ev), tasks $(all), $(st), app $(systemctl is-active $U)"
rm -f $D/cw-test.conf; rmdir $D; systemctl daemon-reload; T0=$(date +%s); systemctl restart $U; sleep 65; echo "5 set back, 65 s: config events $(ev), tasks $(all), $(st), app $(systemctl is-active $U)"
for u in agentd edgeagent-simapp nvargus-daemon; do echo $u $(systemctl is-active $u) $(systemctl show -p NRestarts --value $u); done; grep VmRSS /proc/$(pidof agentd)/status /proc/$(pidof nvargus-daemon)/status; dmesg | grep -ci "out of memory"'
