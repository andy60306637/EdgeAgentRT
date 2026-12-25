. /root/cw_lib.sh; T0=$(( $(date +%s) - 900 ))
python3 - <<'P'
import json,glob,os
fs=sorted(glob.glob('/var/lib/edgeagent/task-*.json'),key=os.path.getmtime)[-2:]
for f in fs:
    r=json.load(open(f)); d=r.get('rd_report') or {}
    print(f, r.get('diagnosis_source'),'|',d.get('summary')); print('  config:',(d.get('config') or {}).get('findings')); print('  cause:',(d.get('assessment') or {}).get('category'),(d.get('assessment') or {}).get('most_likely_cause'))
P
st
