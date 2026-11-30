#!/bin/sh
# Test I: generic all-core integer load (6x yes) for 60 s.
LOG=/root/llm-eval/log/bench.log
echo "=== I_yes6 start up=$(cut -d' ' -f1 /proc/uptime) nvpmodel=$(nvpmodel -q | sed -n 1p)" >> $LOG; sync
pids=""; for i in 1 2 3 4 5 6; do yes > /dev/null & pids="$pids $!"; done
sleep 60; kill $pids
echo "=== I_yes6 end up=$(cut -d' ' -f1 /proc/uptime)" >> $LOG
echo "=== ALL DONE" >> $LOG; sync
