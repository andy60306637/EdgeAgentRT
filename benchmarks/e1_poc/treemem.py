#!/usr/bin/env python3
"""Sample RSS of a process and all its descendants every 0.5 s until it exits; print peak per command and total."""
import os, sys, time, json
root = int(sys.argv[1]); peak_total = 0; peak_by = {}; seen = {}
def kids():
    m = {}
    for p in os.listdir("/proc"):
        if p.isdigit():
            try:
                s = open(f"/proc/{p}/stat").read(); r = s.rsplit(")", 1)[1].split()
                m.setdefault(int(r[1]), []).append(int(p))
            except Exception: pass
    out, st = [], [root]
    while st:
        x = st.pop(); out.append(x); st += m.get(x, [])
    return out
while os.path.exists(f"/proc/{root}"):
    tot = 0
    for p in kids():
        try:
            st = dict(l.split(":", 1) for l in open(f"/proc/{p}/status"))
            rss = int(st.get("VmRSS", "0 kB").split()[0]); name = st["Name"].strip()
            tot += rss; peak_by[name] = max(peak_by.get(name, 0), rss); seen[p] = name
        except Exception: pass
    peak_total = max(peak_total, tot); time.sleep(0.5)
print(json.dumps({"peak_total_kib": peak_total, "peak_by_name_kib": peak_by, "pids": len(seen)}))
