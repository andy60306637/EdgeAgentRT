# on the board: install the build, then agentd's CPU with the recorder off and on (60 s each, after 25 s)
cp -n /usr/bin/agentd /usr/bin/edgeagent-ctl /root/pre-s1/
D=/etc/systemd/system/agentd.service.d; C=/sys/fs/cgroup/system.slice/agentd.service
for b in agentd edgeagent-ctl; do cp /root/s1-new/$b /usr/bin/$b.new && mv /usr/bin/$b.new /usr/bin/$b; done
use() { sed -n 's/^usage_usec //p' $C/cpu.stat; }
measure() { sleep 25; a=$(use); sleep 60; b=$(use); echo "$1: agentd $(( (b - a) / 6000 )) / 100 % of a core, RSS $(sed -n 's/VmRSS:[ \t]*//p' /proc/$(pidof agentd)/status)"; }
systemctl restart agentd; measure "recorder off"
mkdir -p $D
python3 - <<'P'
import re,subprocess
u=open('/usr/lib/systemd/system/agentd.service').read() if __import__('os').path.exists('/usr/lib/systemd/system/agentd.service') else open('/etc/systemd/system/agentd.service').read()
e=re.search(r'^ExecStart=((?:.*\\\n)*.*)$',u,re.M).group(1)
open('/etc/systemd/system/agentd.service.d/s1-telemetry.conf','w').write("# S1: records telemetry (docs/design/telemetry-format.md). Remove this file to stop it.\n[Service]\nExecStart=\nExecStart="+e+" \\\n    --telemetry-dir /var/lib/edgeagent/telemetry\n")
P
systemctl daemon-reload; systemctl restart agentd; measure "recorder on"
systemctl is-active agentd edgeagent-simapp; systemctl show agentd -p NRestarts; ls -la /var/lib/edgeagent/telemetry; journalctl -u agentd -b --since "-2min" -o cat --no-pager | grep -E "telemetry_error|task_started" | cut -c1-200; echo FINISHED
