#!/bin/sh
# Cap the CPU cluster frequency on Jetson Orin Nano 4GB (25W mode).
#
# Sustained SIMD-heavy CPU load (llama.cpp) at the 25W top bin, 1.728 GHz,
# hard-hangs this module (reset_reason=BPMPWDT). The same load capped at
# 1.4976 GHz ran clean, even at higher total power.
# See docs/experiments/2026-11-30-cpu-hang-bisection.md.
# GPU and EMC limits from nvpmodel are left untouched.
#
# Configure in /etc/default/edgeagentrt-cpufreq-cap:
#   CPU_MAX_KHZ=1497600   cap in kHz; "off" or empty disables the cap.
set -u
CPU_MAX_KHZ=1497600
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
