#!/bin/sh
# S05 controlled CPU workload baseline (runs on the board; BusyBox sh).
#
# For each load level k (number of `yes` processes, each saturating one core),
# take N one-second edgeagent-snapshot samples and write one JSON line per sample:
#   {"run":R,"load":K,"sample":I,"snapshot":{...system_snapshot v1...}}
# The report script then checks the collector against the known load:
# busy_pct ~= idle + k/online*100 and each `yes` ~= 100 % of one core.
#
#   s05_cpu_baseline.sh OUT.jsonl [samples=10] [runs=3] [loads="0 1 2 4 6"]
set -eu
OUT=$1
N=${2:-10}
RUNS=${3:-3}
LOADS=${4:-"0 1 2 4 6"}
SNAP=${EDGEAGENT_SNAPSHOT:-edgeagent-snapshot}

: > "$OUT"
{
    echo "# env: $(date -u +%Y-%m-%dT%H:%M:%SZ) $(nvpmodel -q 2>/dev/null | sed -n 1p)"
    echo "# cpu_max_khz: $(cat /sys/devices/system/cpu/cpufreq/policy*/scaling_max_freq | tr '\n' ' ')"
    echo "# online: $(cat /sys/devices/system/cpu/online)  kernel: $(uname -r)"
} > "$OUT.env"

pids=""
stop_load() {
    for p in $pids; do kill "$p" 2>/dev/null || true; done
    for p in $pids; do wait "$p" 2>/dev/null || true; done
    pids=""
}
trap stop_load EXIT INT TERM

run=1
while [ "$run" -le "$RUNS" ]; do
    for k in $LOADS; do
        i=0
        while [ "$i" -lt "$k" ]; do
            yes > /dev/null &
            pids="$pids $!"
            i=$((i + 1))
        done
        sleep 2  # let the scheduler settle before sampling
        s=1
        while [ "$s" -le "$N" ]; do
            snap=$($SNAP --sample-ms 1000 --top 8)
            printf '{"run":%d,"load":%d,"sample":%d,"snapshot":%s}\n' "$run" "$k" "$s" "$snap" >> "$OUT"
            s=$((s + 1))
        done
        stop_load
        sleep 3  # cool-down between levels
    done
    run=$((run + 1))
done
echo "done: $(wc -l < "$OUT") samples -> $OUT"
