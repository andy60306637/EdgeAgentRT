#!/bin/sh
# P1 leak test on the board: markers in masked places; learn, change, investigate, search. Restores everything.
U=edgeagent-simapp.service; C=/etc/edgeagent-simapp/app.conf; W=/root/p1-leak; rm -rf $W; mkdir -p $W
DI=/run/systemd/system/$U.d; A=/etc/edgeagentrt/apps.d/edgeagent-simapp.conf; PEM=/etc/edgeagent-simapp/p1-test.pem
cp -p $C $W/app.conf.orig; cp -p $A $W/apps.orig
since=$(date '+%Y-%m-%d %H:%M:%S'); touch $W/mark
set_all() { # $1 = suffix of the markers
  cp -p $W/app.conf.orig $C
  printf 'api_token = ZQMARK%s01x\nbackend_url = https://svc:ZQMARK%s02x@backend.example/api\n' $1 $1 >> $C
  mkdir -p $DI; printf '[Service]\nEnvironment="DB_PASSWORD=ZQMARK%s03x"\n' $1 > $DI/99-p1.conf
  printf 'ZQMARK%s04x\n' $1 > $PEM; chmod 644 $PEM
  systemctl daemon-reload; systemctl reset-failed $U 2>/dev/null; systemctl restart --no-block $U; sleep 6; systemctl is-active $U; }
sed -i 's|^private_files = |private_files = /etc/edgeagent-simapp/p1-test.pem, |' $A; grep ^private $A; systemctl restart agentd
set_all A
edgeagent-ctl baseline learn-config --force --unit $U; echo learn rc $?
python3 - $W/llm.bin <<'P' &
import socket,sys,time
s=socket.socket(socket.AF_PACKET,socket.SOCK_RAW,socket.htons(3)); s.bind(("lo",0)); s.settimeout(1)
f=open(sys.argv[1],"wb"); t=time.time()
while time.time()-t<330:
    try: p=s.recv(70000)
    except socket.timeout: continue
    if len(p)>54 and p[23]==6 and (8080 in (int.from_bytes(p[34:36],"big"),int.from_bytes(p[36:38],"big"))): f.write(p[14+20+(p[46]>>4)*4:]); f.flush()
P
SN=$!
set_all B
edgeagent-ctl --json investigate $U --note 'p1 leak test' | tee $W/inv.json; echo
i=0; while [ $i -lt 60 ]; do R=$(find /var/lib/edgeagent -maxdepth 1 -name 'task-*.json' -newer $W/inv.json | head -n 1); [ -n "$R" ] && break; sleep 2; i=$((i+1)); done
sleep 3; echo "report $R"; kill $SN; cp $R $W/report.json
grep 'VmHWM\|VmRSS' /proc/$(pidof agentd)/status; systemctl show agentd -p MemoryCurrent -p MemoryPeak
journalctl --since "$since" --no-pager -o json > $W/journal.json
edgeagent-ctl baseline show-config --unit $U > $W/show.txt; cp /var/lib/edgeagent/baselines/$U.config.json $W/snap.json
cp /var/lib/edgeagent/history.db* $W/
echo "== files with a marker (the last must be found: control)"
for f in report.json journal.json show.txt snap.json history.db history.db-wal llm.bin inv.json; do echo "$f size $(wc -c < $W/$f) markers $(grep -a -o 'ZQMARK[AB]0[1-4]x' $W/$f | sort | uniq -c | tr '\n' ' ')"; done
echo "control: app.conf $(grep -c ZQMARK $C)"; grep -a -c 'api_token' $W/llm.bin $W/report.json $W/snap.json
# restore
cp -p $W/app.conf.orig $C; rm -f $PEM $DI/99-p1.conf; rmdir $DI 2>/dev/null; cp -p $W/apps.orig $A
systemctl daemon-reload; systemctl restart agentd; systemctl reset-failed $U 2>/dev/null; systemctl restart $U; sleep 3
cmp $C $W/app.conf.orig && cmp $A $W/apps.orig && echo restored; systemctl is-active agentd $U
edgeagent-ctl baseline learn-config --unit $U | tail -n 1
