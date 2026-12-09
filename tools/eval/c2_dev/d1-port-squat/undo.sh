#!/bin/sh
systemctl stop c2-port-squat.service 2>/dev/null
systemctl reset-failed c2-port-squat.service 2>/dev/null
systemctl reset-failed "$APP_UNIT" 2>/dev/null
systemctl restart "$APP_UNIT" || true
