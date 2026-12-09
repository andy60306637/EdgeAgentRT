#!/bin/sh
# Another program keeps every CPU busy; the application is restarted under that load.
N=$(grep -c ^processor /proc/cpuinfo)
systemd-run --unit=c2-cpu-hog sh -c "i=0; while [ \$i -lt $N ]; do (while :; do :; done) & i=\$((i+1)); done; wait"
sleep 5
systemctl restart "$APP_UNIT" || true
