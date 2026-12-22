# service managers: openrc (rc-service start/status/stop of an init script) and s6 (s6-svscan supervising a service)
. "$(dirname "$0")/lib.sh"
cat > /etc/init.d/lxtest <<'M'
#!/sbin/openrc-run
command=/bin/sleep
command_args=300
command_background=yes
pidfile=/run/lxtest.pid
M
chmod +x /etc/init.d/lxtest
mkdir -p /run/openrc; touch /run/openrc/softlevel
trap 'rc-service lxtest stop >/dev/null 2>&1; kill $sv 2>/dev/null' EXIT
is openrc-start 'started' sh -c 'rc-service lxtest start >o.log 2>&1 && kill -0 $(cat /run/lxtest.pid) && echo started || cat o.log'
is openrc-status 'started' sh -c 'rc-service lxtest status 2>&1 | grep -o started'
is openrc-stop 'stopped' sh -c 'p=$(cat /run/lxtest.pid); rc-service lxtest stop >o.log 2>&1 && [ ! -e /run/lxtest.pid ] && { [ ! -e /proc/$p/status ] || grep -q "^State:.Z" /proc/$p/status; } && echo stopped || cat o.log'
mkdir -p scan/one; printf '#!/bin/sh\necho start >> %s/runs\nexec sleep 300\n' "$D" > scan/one/run; chmod +x scan/one/run
s6-svscan scan >s6.log 2>&1 & sv=$!
up() { s6-svstat -o up scan/one 2>/dev/null | grep -q true; }
is s6-up 'true' sh -c 'i=0; until [ -s runs ] && [ "$(s6-svstat -o up scan/one 2>/dev/null)" = true ]; do i=$((i+1)); [ $i -lt 100 ] || { cat s6.log; exit 1; }; sleep 0.1; done; echo true'
is s6-restart '2' sh -c 's6-svc -r -wr -T 10000 scan/one && sleep 0.5; wc -l < runs'
is s6-down 'false' sh -c 's6-svc -d -wD -T 10000 scan/one && s6-svstat -o up scan/one'
svexit() { s6-svscanctl -t scan; i=0; while alive $sv; do i=$((i+1)); [ $i -lt 100 ] || { cat s6.log; return 1; }; sleep 0.1; done; echo gone; }
is s6-exit 'gone' svexit
finish
