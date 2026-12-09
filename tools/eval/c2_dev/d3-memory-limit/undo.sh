#!/bin/sh
rm -f "/run/systemd/system/$APP_UNIT.d/c2-memory.conf"
rmdir "/run/systemd/system/$APP_UNIT.d" 2>/dev/null
systemctl daemon-reload
systemctl reset-failed "$APP_UNIT" 2>/dev/null
systemctl restart "$APP_UNIT" || true
