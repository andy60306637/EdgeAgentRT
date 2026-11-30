#!/bin/sh
# Run S04 on the board for each model: start llama-server (localhost only),
# wait for /health, run the selection benchmark, stop the server.
#
# Usage on the board (after copying this directory, ai_worker/, the schema and cases):
#   S04_PROMPT=v2 S04_CASES=s04_tool_selection.v1.json ./s04_run_on_device.sh <workdir> <model.gguf>[:label] ...
set -eu
WD=$1; shift
cd "$WD"
PROMPT=${S04_PROMPT:-v2}
CASES=${S04_CASES:-s04_tool_selection.v1.json}
OUT="$WD/results-$PROMPT-$(basename "$CASES" .json)"
mkdir -p "$OUT"
for spec in "$@"; do
    model=${spec%%:*}
    label=${spec#*:}; [ "$label" = "$spec" ] && label=$(basename "$model" .gguf)
    mkdir -p "$OUT/$label"
    {
        echo "model=$model"
        echo "sha256=$(sha256sum "$model" | cut -d' ' -f1)"
        echo "llama=$(llama-server --version 2>&1 | grep version)"
        echo "nvpmodel=$(nvpmodel -q | sed -n 1p)"
        echo "cpu_max_khz=$(cat /sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq)"
        echo "prompt=$PROMPT"
        echo "cases=$CASES sha256=$(sha256sum "$WD/$CASES" | cut -d' ' -f1)"
        echo "started=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
    } > "$OUT/$label/env.txt"
    llama-server -m "$model" -ngl 99 -c 4096 -np 1 --host 127.0.0.1 --port 8080 \
        --jinja --no-webui > "$OUT/$label/server.log" 2>&1 &
    spid=$!
    ok=0
    for i in $(seq 1 120); do
        if python3 -c "import urllib.request,sys; sys.exit(0 if urllib.request.urlopen('http://127.0.0.1:8080/health',timeout=2).status==200 else 1)" 2>/dev/null; then ok=1; break; fi
        sleep 1
    done
    if [ $ok = 1 ]; then
        grep -E "MemAvailable" /proc/meminfo > "$OUT/$label/mem_after_load.txt"
        PYTHONPATH="$WD" python3 "$WD/s04_tool_selection.py" --label "$label" \
            --schema "$WD/readonly_tool_call.v1.schema.json" --cases "$WD/$CASES" \
            --prompt "$PROMPT" --out "$OUT/$label" 2>&1 | tee "$OUT/$label/run.log"
    else
        echo "server did not become healthy" | tee "$OUT/$label/run.log"
    fi
    kill $spid 2>/dev/null || true
    wait $spid 2>/dev/null || true
    sleep 3
done
echo "=== S04 ALL DONE"
