# HAProxy in master-worker mode: two backends, round robin, stats socket, reload (the master re-execs itself)
. "$(dirname "$0")/lib2.sh"
for i in 1 2; do mkdir w$i; echo b$i > w$i/f; bg w$i python3 -m http.server -b 127.0.0.1 -d w$i 1808$((i + 4)); done
up 18085; up 18086
cat > h.cfg <<M
global
  stats socket $D/stats level admin
  nbthread 4
defaults
  mode http
  timeout connect 10s
  timeout client 20s
  timeout server 20s
frontend f
  bind 127.0.0.1:18087
  default_backend b
backend b
  balance roundrobin
  server s1 127.0.0.1:18085 check inter 500
  server s2 127.0.0.1:18086 check inter 500
M
cleanups='[ -f $D/pid ] && kill $(cat $D/pid) 2>/dev/null'
chk config haproxy -c -q -f h.cfg
bg haproxy haproxy -W -f "$D/h.cfg" -p "$D/pid"
chk up up 18087
U=http://127.0.0.1:18087/f
is roundrobin '10 b1 10 b2' sh -c "echo \$(for i in \$(seq 20); do curl -sS -m 10 $U; done | sort | uniq -c)"
cat > s.py <<'M'
import socket, sys
s = socket.socket(socket.AF_UNIX); s.settimeout(10); s.connect("stats"); s.sendall(sys.argv[1].encode() + b"\n")
d = b""
while b := s.recv(4096): d += b
print(d.decode())
M
is stats 's1 UP s2 UP' sh -c 'sleep 1; echo $(python3 s.py "show stat" | awk -F, "\$1==\"b\" && \$2~/^s/ {print \$2, \$18}")'
is disable 'b2 b2' sh -c "python3 s.py 'disable server b/s1' >/dev/null; echo \$(curl -sS -m 10 $U; curl -sS -m 10 $U)"
is reload ok sh -c "kill -USR2 \$(cat pid); sleep 3; curl -sS -m 10 $U >/dev/null && python3 s.py 'show info' | grep -q '^Pid:' && grep -qi 'success\|loading success\|New worker' haproxy.log && echo ok"
finish
