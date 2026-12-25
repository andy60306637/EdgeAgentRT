U=edgeagent-simapp.service; D=/etc/systemd/system/$U.d
j() { journalctl -u agentd -b -o cat --no-pager --since "@$T0"; }
ev() { j | grep '"kind":"task_started"' | grep -c config_changed; }
all() { j | grep -c '"kind":"task_started"'; }
st() { grep -o '"configs":.*' /var/lib/edgeagent/app-monitor-state.json; }
