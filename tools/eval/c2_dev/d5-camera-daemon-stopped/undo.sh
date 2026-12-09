#!/bin/sh
systemctl start nvargus-daemon.service
sleep 7
systemctl restart "$APP_UNIT" || true
