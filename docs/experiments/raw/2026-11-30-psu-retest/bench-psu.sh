#!/bin/sh
# Re-test with the original PSU on edgeagentrt-image: CPU cap lifted to 1.728 GHz.
cd /root/llm-eval
LOG=/root/llm-eval/log/bench.log
M=Qwen3-0.6B-Q8_0.gguf
for p in /sys/devices/system/cpu/cpufreq/policy*; do echo 1728000 > $p/scaling_max_freq; done
echo "=== cpu max: $(cat /sys/devices/system/cpu/cpufreq/policy*/scaling_max_freq | tr '\n' ' ') nvpmodel=$(nvpmodel -q | sed -n 1p)" >> $LOG
step() { # name limit_s env args...
  name=$1; lim=$2; envs=$3; shift 3
  echo "=== $name start up=$(cut -d' ' -f1 /proc/uptime) env=[$envs] args: $*" >> $LOG; sync
  env $envs llama-bench -m $M "$@" >> $LOG 2>&1 & pid=$!
  ( sleep $lim; kill -9 $pid 2>/dev/null && echo "=== $name KILLED after ${lim}s" >> $LOG ) & w=$!
  wait $pid; rc=$?; kill $w 2>/dev/null
  echo "=== $name end rc=$rc up=$(cut -d' ' -f1 /proc/uptime)" >> $LOG; sync
  sleep 15
}
step F_nocuda_t6_1728 300 "CUDA_VISIBLE_DEVICES=" -ngl 0 -t 6 -p 256 -n 64 -r 3
step D_cuda_ngl0_t6_1728 300 "X=1" -ngl 0 -t 6 -p 256 -n 64 -r 3
echo "=== ALL DONE" >> $LOG; sync
