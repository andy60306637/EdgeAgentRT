#!/bin/sh
for i in 1 2 3 4 5 6; do yes > /dev/null & done
sleep 45
kill $(jobs -p) 2>/dev/null
