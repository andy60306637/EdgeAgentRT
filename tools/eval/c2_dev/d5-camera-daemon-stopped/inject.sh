#!/bin/sh
# The camera daemon (nvargus-daemon) is stopped; the application is restarted without it.
systemctl stop nvargus-daemon.service
systemctl restart "$APP_UNIT" || true
