#!/bin/sh
# Stepwise llama-bench: light -> heavier; each step has a hard time limit.
cd /root/llm-eval
export LD_LIBRARY_PATH=/root/llm-eval/usr/lib:/usr/local/cuda-12.6/lib
export CUDA_VISIBLE_DEVICES=
LOG=/root/llm-eval/log/bench.log
for p in /sys/devices/system/cpu/cpufreq/policy*; do echo 1497600 > $p/scaling_max_freq; done
echo "=== cpu max: $(cat /sys/devices/system/cpu/cpufreq/policy*/scaling_max_freq | tr "\n" " ") nvpmodel=$(nvpmodel -q | sed -n 1p)" >> $LOG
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
step H_nocuda_t6_cpu1497 300 -ngl 0 -t 6 -p 256 -n 64 -r 3
echo "=== ALL DONE" >> $LOG; sync
