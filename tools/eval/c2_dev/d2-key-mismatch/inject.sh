#!/bin/sh
# The TLS private key is replaced by one that does not match the certificate.
set -e
K=/etc/edgeagent-simapp/tls/server.key
mkdir -p /root/c2-backup && chmod 700 /root/c2-backup
[ -f /root/c2-backup/server.key ] || cp -p "$K" /root/c2-backup/server.key
cp -p "$K" "$K.new"
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out "$K.new" 2>/dev/null \
  || openssl genrsa -out "$K.new" 2048 2>/dev/null
mv "$K.new" "$K"
systemctl restart "$APP_UNIT" || true
