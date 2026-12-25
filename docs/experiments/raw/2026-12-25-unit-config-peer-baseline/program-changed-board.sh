# On the board: the new agentd, and an ExecStart changed by a drop-in of our own (a shell that execs the same
# program with the same arguments: the app stays healthy, as after an update). Removed at the end.
U=edgeagent-simapp.service; D=/run/systemd/system/$U.d
ev() { journalctl -u agentd -b -o cat --no-pager --since "@$T0" | grep -c '"program_changed"' ; }
ev1() { journalctl -u agentd -b -o cat --no-pager --since "@$T0" | grep '"kind":"task_started"' | grep -c program_changed; }
st() { journalctl -u agentd -b -o cat --no-pager --since "@$T0" | grep app_monitor_state | tail -n 1 | cut -c1-120; }
cp /root/p1b-new/agentd /usr/bin/agentd.new && mv /usr/bin/agentd.new /usr/bin/agentd
cp /root/p1b-new/edgeagent-ctl /usr/bin/edgeagent-ctl.new && mv /usr/bin/edgeagent-ctl.new /usr/bin/edgeagent-ctl
T0=$(date +%s); systemctl restart agentd; sleep 25; sha256sum /usr/bin/agentd | cut -c1-12
echo "1 normal program: events $(ev1), $(st)"
mkdir -p $D; printf '[Service]\nExecStart=\nExecStart=/bin/sh -c "exec /usr/bin/edgeagent-simapp --config /etc/edgeagent-simapp/app.conf"\n' > $D/p1b-test.conf
systemctl daemon-reload; systemctl restart $U; T1=$(date +%s)
i=0; while [ $(ev1) = 0 ] && [ $i -lt 100 ]; do sleep 3; i=$((i+3)); done
echo "2 changed ExecStart: events $(ev1) after $(( $(date +%s) - T1 )) s, app $(systemctl is-active $U), $(st)"
i=0; while [ $i -lt 150 ]; do R=$(grep -l program_changed /var/lib/edgeagent/task-*.json 2>/dev/null | tail -n 1); L=$(ls -t /var/lib/edgeagent/task-*.json | sed -n 1p); [ "$(stat -c %Y $L)" -gt $T1 ] && break; sleep 3; i=$((i+3)); done
echo "report $L"; python3 -c "
import json,sys; r=json.load(open('$L')); d=r['rd_report']; print(' ',r['diagnosis_source'],'|',d['summary']); print('  config:',d['config']['findings']); print('  cause:',d['assessment']['category'],d['assessment']['most_likely_cause']['text'])"
T0=$(date +%s); systemctl restart agentd; sleep 80
echo "3 agentd restarted, 80 s: new events $(ev1), $(st)"
rm -f $D/p1b-test.conf; rmdir $D; systemctl daemon-reload; systemctl restart $U; sleep 75
echo "4 drop-in removed, 75 s: new events $(ev1), $(st), app $(systemctl is-active $U)"
