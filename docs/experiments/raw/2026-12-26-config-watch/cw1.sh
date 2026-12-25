. /root/cw_lib.sh
mkdir -p /root/pre-cw; cp -n /usr/bin/agentd /usr/bin/edgeagent-ctl /var/lib/edgeagent/app-monitor-state.json /root/pre-cw/
for b in agentd edgeagent-ctl; do cp /root/cw-new/$b /usr/bin/$b.new && mv /usr/bin/$b.new /usr/bin/$b; done
T0=$(date +%s); systemctl restart agentd; sleep 20; sha256sum /usr/bin/agentd | cut -c1-12
echo "1 snapshot's configuration, 20 s: config events $(ev), tasks $(all), $(st)"
mkdir -p $D; printf '[Service]\nEnvironment=EDGEAGENT_CW_TEST=1\n' > $D/cw-test.conf; systemctl daemon-reload
systemctl restart $U; T1=$(date +%s)
i=0; while [ $(ev) = 0 ] && [ $i -lt 85 ]; do sleep 2; i=$((i+2)); done
echo "2 started with a changed unit: config events $(ev) after $(( $(date +%s) - T1 )) s, app $(systemctl is-active $U)"
