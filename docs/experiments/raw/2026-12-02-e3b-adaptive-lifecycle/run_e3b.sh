#!/bin/sh
cd /root/m3/e3
python3 e3_lifecycle.py --traces e3_traces.json --out e3b --arms A,Q0 --only low:A,high:A,burst:A,burst:Q0
python3 e3_lifecycle.py --traces e3b_traces.json --out e3b --arms Q0,D60,A,D300,R
echo "=== E3B ALL DONE"
