#!/bin/sh
# E3-lite: llama-server memory growth vs --cache-ram (run on the device, from /root/e2).
# Each condition starts a fresh llama-server, replays the same recorded E2 requests
# (benchmarks/runner/e3_llama_cache_ram.py), then stops the server.
# Usage: sh e3_cache_ram.sh TRACE_DIR OUT_DIR
set -u
TRACES=$1
OUT=$2
MODEL=${MODEL:-/root/llm-eval/qwen2.5-1.5b-instruct-q4_k_m.gguf}
mkdir -p "$OUT"

wait_health() {
    i=0
    while [ $i -lt 60 ]; do
        python3 -c "import urllib.request; urllib.request.urlopen('http://127.0.0.1:8080/health', timeout=2)" 2>/dev/null && return 0
        sleep 1; i=$((i + 1))
    done
    return 1
}

for cond in "default|" "cram0|--cache-ram 0" "cram256|--cache-ram 256"; do
    label=${cond%%|*}
    flags=${cond#*|}
    for p in $(pidof llama-server); do kill "$p"; done
    sleep 3
    sync; echo 3 > /proc/sys/vm/drop_caches
    # shellcheck disable=SC2086
    llama-server -m "$MODEL" -ngl 99 -c 4096 -np 1 --host 127.0.0.1 --port 8080 --jinja --no-webui $flags \
        > "$OUT/llama-server-$label.log" 2>&1 < /dev/null &
    if ! wait_health; then echo "=== E3 $label server did not start"; continue; fi
    sleep 2
    PYTHONPATH=/root/e2 EDGEAGENT_SCHEMA_DIR=/root/e2/schemas \
        python3 benchmarks/runner/e3_llama_cache_ram.py --traces "$TRACES" --label "$label" --out "$OUT/$label.jsonl"
done
for p in $(pidof llama-server); do kill "$p"; done
echo "=== E3 ALL DONE"
