# chronyd without touching the clock: a local server (-x), then chronyd -Q and chronyc against it
. "$(dirname "$0")/lib2.sh"
printf 'local stratum 8\nallow 127.0.0.1\nport 11123\nbindaddress 127.0.0.1\ncmdport 11323\nbindcmdaddress 127.0.0.1\npidfile %s\n' "$D/pid" > server.conf
mkdir -p /run/chrony; chmod 750 /run/chrony
bg chronyd chronyd -d -x -u root -f "$D/server.conf"
chk up wait_for 30 chronyc -h 127.0.0.1 -p 11323 tracking
is query ok sh -c 'timeout 60 chronyd -Q -t 30 -u root "server 127.0.0.1 port 11123 iburst" "pidfile '"$D"'/qpid" >q.log 2>&1; grep -q "System clock wrong by .* (ignored)" q.log && echo ok || cat q.log'
is tracking '8' sh -c 'timeout 30 chronyc -h 127.0.0.1 -p 11323 tracking | awk "/^Stratum/ {print \$3}"'
finish
