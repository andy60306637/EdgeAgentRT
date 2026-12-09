#!/bin/sh
K=/etc/edgeagent-simapp/tls/server.key
[ -f /root/c2-backup/server.key ] && cp -p /root/c2-backup/server.key "$K"
rm -f "$K.new"
systemctl reset-failed "$APP_UNIT" 2>/dev/null
systemctl restart "$APP_UNIT" || true
