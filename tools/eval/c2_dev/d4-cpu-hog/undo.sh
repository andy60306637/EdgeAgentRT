#!/bin/sh
systemctl stop c2-cpu-hog.service 2>/dev/null
systemctl reset-failed c2-cpu-hog.service 2>/dev/null
systemctl restart "$APP_UNIT" || true
