#!/bin/sh
# Stepwise llama-bench: light -> heavier; each step has a hard time limit.
cd /root/llm-eval
export LD_LIBRARY_PATH=/root/llm-eval/usr/lib:/usr/local/cuda-12.6/lib
LOG=/root/llm-eval/log/bench.log
M=Qwen3-0.6B-Q8_0.gguf
step() { # name limit_s args...
  name=$1; lim=$2; shift 2
  echo "=== $name start up=$(cut -d' ' -f1 /proc/uptime) args: $*" >> $LOG; sync
  ./usr/bin/llama-bench -m $M "$@" >> $LOG 2>&1 & pid=$!
  ( sleep $lim; kill -9 $pid 2>/dev/null && echo "=== $name KILLED after ${lim}s" >> $LOG ) & w=$!
  wait $pid; rc=$?; kill $w 2>/dev/null
  echo "=== $name end rc=$rc up=$(cut -d' ' -f1 /proc/uptime)" >> $LOG; sync
  sleep 15
}
step A_cpu_t2   240 -ngl 0  -t 2 -p 32 -n 16 -r 1
step B_gpu_full 240 -ngl 99 -t 2 -p 32 -n 16 -r 1
step C_cpu_t6   240 -ngl 0  -t 6 -p 32 -n 16 -r 1
echo "=== ALL DONE" >> $LOG; sync
