#!/bin/sh
# ~10 min soak at 1.728 GHz (original PSU): CPU-only, full GPU offload, CUDA+CPU, 1.5B model.
cd /root/llm-eval
LOG=/root/llm-eval/log/bench.log
for p in /sys/devices/system/cpu/cpufreq/policy*; do echo 1728000 > $p/scaling_max_freq; done
echo "=== SOAK cpu max: $(cat /sys/devices/system/cpu/cpufreq/policy*/scaling_max_freq | tr '\n' ' ')" >> $LOG
step() { # name limit_s model env args...
  name=$1; lim=$2; m=$3; envs=$4; shift 4
  echo "=== $name start up=$(cut -d' ' -f1 /proc/uptime) model=$m env=[$envs] args: $*" >> $LOG; sync
  env $envs llama-bench -m $m "$@" >> $LOG 2>&1 & pid=$!
  ( sleep $lim; kill -9 $pid 2>/dev/null && echo "=== $name KILLED after ${lim}s" >> $LOG ) & w=$!
  wait $pid; rc=$?; kill $w 2>/dev/null
  echo "=== $name end rc=$rc up=$(cut -d' ' -f1 /proc/uptime)" >> $LOG; sync
  sleep 5
}
Q06=Qwen3-0.6B-Q8_0.gguf; Q15=qwen2.5-1.5b-instruct-q4_k_m.gguf
for round in 1 2; do
  step S${round}_cpu_q06   300 $Q06 "CUDA_VISIBLE_DEVICES=" -ngl 0  -t 6 -p 512 -n 128 -r 5
  step S${round}_gpu_q06   300 $Q06 "X=1"                   -ngl 99 -t 6 -p 512 -n 128 -r 5
  step S${round}_mix_q06   300 $Q06 "X=1"                   -ngl 0  -t 6 -p 512 -n 128 -r 3
  step S${round}_gpu_q15   300 $Q15 "X=1"                   -ngl 99 -t 6 -p 512 -n 128 -r 5
  step S${round}_cpu_q15   300 $Q15 "CUDA_VISIBLE_DEVICES=" -ngl 0  -t 6 -p 512 -n 128 -r 3
done
echo "=== ALL DONE" >> $LOG; sync
