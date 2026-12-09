#!/bin/sh
# Another program holds the application's service port when the application starts.
systemctl stop "$APP_UNIT"
systemd-run --unit=c2-port-squat --property=User=nobody python3 -c "
import socket, time
s = socket.socket()
s.bind(('0.0.0.0', $APP_PORT))
s.listen(1)
while True:
    time.sleep(3600)
"
sleep 2
systemctl start "$APP_UNIT" || true
