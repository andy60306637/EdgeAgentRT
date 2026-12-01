#!/bin/sh
# Held-out v2 arms for the 3B comparison (see docs/experiments/2026-12-01-m3-3b-model.md).
cd /root/m3 || exit 1
CASES=benchmarks/scenarios/e2_m3_eval.heldout.v2.json
sha256sum $CASES agentd ai_worker/planner.py ai_worker/__main__.py

start_server() {  # $1 model file, $2 log
  pkill llama-server; while pidof llama-server >/dev/null; do sleep 1; done
  sync; echo 3 > /proc/sys/vm/drop_caches
  echo "mem before load: $(free -m | grep Mem)"
  nohup llama-server -m /root/llm-eval/$1 -ngl 99 -c 4096 -np 1 --host 127.0.0.1 --port 8080 --jinja \
      --no-webui --cache-ram 0 > $2 2>&1 < /dev/null &
  i=0; until wget -qO- http://127.0.0.1:8080/health 2>/dev/null | grep -q ok; do i=$((i+1)); [ $i -gt 120 ] && exit 1; sleep 1; done
  sleep 2
  echo "mem after load ($1): $(free -m | grep Mem)"
}

arm() {  # $1 out dir, $2 max tokens
  echo "=== ARM $1 max_tokens=$2 start $(date)"
  python3 benchmarks/runner/e2_m3_eval.py --cases $CASES --agentd ./agentd --bin-dir /root/m3 \
      --worker "python3 -m ai_worker serve --fd 3 --llm-url http://127.0.0.1:8080 --max-tokens $2" \
      --agentd-arg=--task-deadline-ms --agentd-arg=300000 --timeout 420 --out $1 > $1.log 2>&1
  echo "=== ARM $1 done $(date): $(tail -n 1 $1.log)"
}

start_server qwen2.5-3b-instruct-q4_k_m.gguf /root/m3/llama-server-3b-armA.log
arm heldout2-3b-160 160
start_server qwen2.5-3b-instruct-q4_k_m.gguf /root/m3/llama-server-3b-armB.log
arm heldout2-3b-256 256
start_server qwen2.5-1.5b-instruct-q4_k_m.gguf /root/m3/llama-server-15b-armC.log
arm heldout2-15b-256 256
pkill llama-server
echo "=== ALL ARMS DONE $(date)"
