#!/bin/sh
# Optional CPU cluster frequency cap for Jetson Orin Nano 4GB (25W mode).
#
# Default off. On a non-original (weaker) power supply, sustained SIMD-heavy
# CPU load (llama.cpp) at 1.728 GHz hard-hangs the board (reset_reason
# BPMPWDT); capping at 1.4976 GHz avoided it. With the original devkit supply
# the board is stable at 1.728 GHz, so the cap is only a fallback.
# See docs/experiments/2026-11-30-cpu-hang-bisection.md.
# GPU and EMC limits from nvpmodel are left untouched.
#
# Configure in /etc/default/edgeagentrt-cpufreq-cap:
#   CPU_MAX_KHZ=off       no cap (default)
#   CPU_MAX_KHZ=1497600   cap in kHz
set -u
CPU_MAX_KHZ=off
[ -r /etc/default/edgeagentrt-cpufreq-cap ] && . /etc/default/edgeagentrt-cpufreq-cap

case "${CPU_MAX_KHZ:-off}" in
    off|"") echo "cpufreq cap disabled"; exit 0 ;;
    *[!0-9]*) echo "invalid CPU_MAX_KHZ='${CPU_MAX_KHZ}'" >&2; exit 1 ;;
esac

rc=0
for p in /sys/devices/system/cpu/cpufreq/policy*; do
    [ -w "$p/scaling_max_freq" ] || continue
    echo "${CPU_MAX_KHZ}" > "$p/scaling_max_freq" || rc=1
    got=$(cat "$p/scaling_max_freq")
    echo "${p##*/}: cpus=$(cat "$p/related_cpus") scaling_max_freq=${got}"
    [ "$got" -le "${CPU_MAX_KHZ}" ] || rc=1
done
exit $rc
