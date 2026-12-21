#!/bin/sh
# H on the board: the three "nothing wrong" cases with the agentd from the image (f9ee2d1a, the
# fixed 200 MiB rule) and with the new one (usual sizes), while nvargus-daemon is above 200 MiB.
# agentd's daemon must be stopped and edgeagent-llm running.
set -u
nv() { grep VmRSS /proc/$(pidof nvargus-daemon)/status | tr -s ' ' | cut -d' ' -f2; }
cd /root/bench
for v in old new; do
  A=/usr/bin/agentd; [ $v = old ] && A=/root/f0362f7/agentd
  echo "== $v agentd $(sha256sum $A | cut -c1-16), nvargus $(nv) kB"
  python3 runner/e2_m3_eval.py --cases scenarios/e2_m3_eval.heldout.v5.json --agentd $A --bin-dir /root/e2 \
    --worker "python3 -m ai_worker serve --fd 3 --llm-url http://127.0.0.1:8080" --conditions fixed \
    --only h5-f11-10,h5-f11-11,h5-f11-12 --out /root/gh-check/h-$v 2>&1 | grep -E " OK | BAD |DONE" | cut -c1-200
done
echo "nvargus after: $(nv) kB"
