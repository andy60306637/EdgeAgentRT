#!/bin/sh
# A memory limit on the application's unit, far below what its video pipeline needs.
mkdir -p "/run/systemd/system/$APP_UNIT.d"
printf '[Service]\nMemoryMax=24M\nMemorySwapMax=0\n' > "/run/systemd/system/$APP_UNIT.d/c2-memory.conf"
systemctl daemon-reload
systemctl restart "$APP_UNIT" || true
