# supervisord: programs started, restarted after a crash, controlled through its unix socket, shut down
. "$(dirname "$0")/lib2.sh"
cat > s.conf <<M
[supervisord]
logfile=$D/sd.log
pidfile=$D/pid
user=root
childlogdir=$D
[unix_http_server]
file=$D/sock
[supervisorctl]
serverurl=unix://$D/sock
[rpcinterface:supervisor]
supervisor.rpcinterface_factory=supervisor.rpcinterface:make_main_rpcinterface
[program:steady]
command=sh -c 'echo steady-out; exec sleep 300'
[program:flaky]
command=sh -c 'echo x >> $D/runs; [ \$(wc -l < $D/runs) -ge 3 ] && exec sleep 300; sleep 2; exit 1'
startsecs=1
autorestart=true
M
cleanups='kill $(cat $D/pid) 2>/dev/null'
chk start supervisord -c "$D/s.conf"
c() { timeout 30 supervisorctl -c "$D/s.conf" "$@"; }
is restarted '3' sh -c 'i=0; until [ "$(cat runs 2>/dev/null | wc -l)" -ge 3 ]; do i=$((i+1)); [ $i -lt 300 ] || break; sleep 0.1; done; wc -l < runs'
sleep 2
is status 'flaky RUNNING steady RUNNING' sh -c "echo \$(timeout 30 supervisorctl -c $D/s.conf status | awk '{print \$1, \$2}')"
is tail 'steady-out' c tail steady
is stop 'steady: stopped' c stop steady
is start-one 'steady: started' c start steady
is shutdown ok sh -c "timeout 30 supervisorctl -c $D/s.conf shutdown >/dev/null; i=0; while [ -e pid ]; do i=\$((i+1)); [ \$i -lt 200 ] || exit 1; sleep 0.1; done; pgrep -f '^sleep 300' >/dev/null || echo ok"
finish
