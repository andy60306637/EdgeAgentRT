#!/bin/sh
# ~5 Hz power/thermal/memory log, fsync'd so it survives a hard hang.
H=/sys/bus/i2c/drivers/ina3221/1-0040/hwmon/hwmon0
OUT=/root/llm-eval/log/power.log
zone() { for z in /sys/devices/virtual/thermal/thermal_zone*; do [ "$(cat $z/type)" = "$1" ] && echo $z/temp && return; done; }
TC=$(zone cpu-thermal); TG=$(zone gpu-thermal); TJ=$(zone tj-thermal)
echo "# t_up vin_mV iin_mA cpugpu_mA soc_mA cpu_mC gpu_mC tj_mC gpu_load cpu0_kHz memavail_MiB" >> $OUT
n=0
while :; do
  read up _ < /proc/uptime
  echo "$up $(cat $H/in1_input) $(cat $H/curr1_input) $(cat $H/curr2_input) $(cat $H/curr3_input) $(cat $TC) $(cat $TG) $(cat $TJ) $(cat /sys/devices/platform/gpu.0/load) $(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq) $(awk '/MemAvailable/{print int($2/1024)}' /proc/meminfo)" >> $OUT
  n=$((n+1)); [ $((n % 5)) -eq 0 ] && sync
  usleep 150000
done
