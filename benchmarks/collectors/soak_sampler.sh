#!/bin/sh
# E5 soak sampler (plan §8.1/§8.2): one JSON line per interval to $OUT, on the board, so a lost
# host connection loses nothing. BusyBox sh. Started by benchmarks/runner/e5_soak.py as a transient
# unit (systemd-run --unit=e5-sampler), stopped with it.
#
#   soak_sampler.sh OUT_FILE [INTERVAL_S]
#
# Per sample: uptime, MemAvailable, unreclaimable slab, kmalloc-256 objects (the camera path's
# known per-frame leak), the hottest thermal zone, the size of agentd's state directory, and per
# unit: state, restarts, main PID, RSS (and its anonymous part), threads, open file descriptors; the
# same for agentd's Python worker while it runs. Since the E5 confirmation run (2026-12-14) also
# nvargus-daemon and systemd-journald, and the system's anonymous pages, page cache and nvmap total
# (GPU allocations), to attribute MemAvailable.

OUT=${1:?usage: soak_sampler.sh OUT_FILE [INTERVAL_S]}
INTERVAL=${2:-60}
UNITS="agentd edgeagent-helper edgeagent-simapp edgeagent-llm edgeagent-capture nvargus-daemon systemd-journald"

meminfo() { awk -v k="$1:" '$1 == k { print $2 }' /proc/meminfo; }

unit_json() {
    u=$1
    props=$(systemctl show -p ActiveState -p NRestarts -p MainPID "$u.service" 2>/dev/null)
    state=$(echo "$props" | sed -n 's/^ActiveState=//p')
    restarts=$(echo "$props" | sed -n 's/^NRestarts=//p')
    pid=$(echo "$props" | sed -n 's/^MainPID=//p')
    rss=0; anon=0; thr=0; fds=0
    if [ -n "$pid" ] && [ "$pid" != 0 ] && [ -d "/proc/$pid" ]; then
        rss=$(awk '/^VmRSS:/ { print $2 }' "/proc/$pid/status")
        anon=$(awk '/^RssAnon:/ { print $2 }' "/proc/$pid/status")
        thr=$(awk '/^Threads:/ { print $2 }' "/proc/$pid/status")
        fds=$(ls "/proc/$pid/fd" 2>/dev/null | wc -l)
    fi
    printf '"%s":{"state":"%s","restarts":%s,"pid":%s,"rss_kib":%s,"anon_kib":%s,"threads":%s,"fds":%s}' \
        "$u" "${state:-unknown}" "${restarts:-0}" "${pid:-0}" "${rss:-0}" "${anon:-0}" "${thr:-0}" "${fds:-0}"
}

# agentd's Python worker is a child process started on demand, not a unit.
worker_json() {
    pid=$(pgrep -f '^python3 -m ai_worker serve' | head -n 1)
    rss=0; thr=0; fds=0; state=absent
    if [ -n "$pid" ] && [ -d "/proc/$pid" ]; then
        state=running
        rss=$(awk '/^VmRSS:/ { print $2 }' "/proc/$pid/status")
        thr=$(awk '/^Threads:/ { print $2 }' "/proc/$pid/status")
        fds=$(ls "/proc/$pid/fd" 2>/dev/null | wc -l)
    fi
    printf '"ai_worker":{"state":"%s","restarts":0,"pid":%s,"rss_kib":%s,"threads":%s,"fds":%s}' \
        "$state" "${pid:-0}" "${rss:-0}" "${thr:-0}" "${fds:-0}"
}

while :; do
    up=$(cut -d' ' -f1 /proc/uptime)
    slab=$(awk '$1 == "kmalloc-256" { print $2 }' /proc/slabinfo 2>/dev/null)
    temp=$(cat /sys/class/thermal/thermal_zone*/temp 2>/dev/null | sort -n | tail -n 1)
    state_kib=$(du -sk /var/lib/edgeagent 2>/dev/null | cut -f1)
    units=""
    for u in $UNITS; do
        [ -n "$units" ] && units="$units,"
        units="$units$(unit_json "$u")"
    done
    units="$units,$(worker_json)"
    nvmap=$(awk '$1 == "total" { sub(/K$/, "", $2); print $2 }' /sys/kernel/debug/nvmap/iovmm/clients 2>/dev/null)
    printf '{"uptime_s":%s,"wall_s":%s,"mem_available_kib":%s,"sunreclaim_kib":%s,"kmalloc256":%s,"temp_mc":%s,"state_dir_kib":%s,"anon_pages_kib":%s,"cached_kib":%s,"nvmap_kib":%s,"units":{%s}}\n' \
        "$up" "$(date +%s)" "$(meminfo MemAvailable)" "$(meminfo SUnreclaim)" "${slab:-0}" "${temp:-0}" \
        "${state_kib:-0}" "$(meminfo AnonPages)" "$(meminfo Cached)" "${nvmap:-0}" "$units" >> "$OUT"
    sleep "$INTERVAL"
done
