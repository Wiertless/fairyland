# syslog (busybox syslogd on /dev/log, rsyslogd on its own socket), logrotate with a script, run by crond
. "$(dirname "$0")/lib2.sh"
bg syslogd syslogd -n -O "$D/messages"
wait_for 10 test -S /dev/log
is busybox-syslog 'ok' sh -c 'logger -t lxtag hello-syslog; i=0; until grep -q "lxtag: hello-syslog" messages; do i=$((i+1)); [ $i -lt 100 ] || { cat messages; exit 1; }; sleep 0.1; done; echo ok'
kill $pids; pids=; rm -f /dev/log
cat > r.conf <<M
module(load="imuxsock" SysSock.Use="off")
input(type="imuxsock" Socket="$D/rsock")
global(workDirectory="$D")
*.* $D/rlog;RSYSLOG_TraditionalFileFormat
M
bg rsyslogd rsyslogd -n -f "$D/r.conf" -i "$D/rpid"
wait_for 20 test -S rsock
is rsyslog ok sh -c "python3 -c 'import logging, logging.handlers
h = logging.handlers.SysLogHandler(address=\"rsock\"); h.ident = \"py: \"
logging.getLogger().addHandler(h); logging.error(\"to-rsyslog\")'; i=0; until grep -q 'py: to-rsyslog' rlog; do i=\$((i+1)); [ \$i -lt 100 ] || exit 1; sleep 0.1; done; echo ok"
mkdir l; seq 1000 > l/app.log
printf '%s/l/*.log {\n  rotate 3\n  compress\n  create 0640 root root\n  postrotate\n    echo rotated >> %s/post\n  endscript\n}\n' "$D" "$D" > rot.conf
is rotate '1000 0 640 rotated' sh -c 'logrotate -f -s state rot.conf && echo $(zcat l/app.log.1.gz | wc -l) $(wc -c < l/app.log) $(stat -c %a l/app.log) $(cat post)'
mkdir crontabs; echo "* * * * * logrotate -f -s $D/state $D/rot.conf && touch $D/cronran" > crontabs/root
bg crond crond -f -c "$D/crontabs" -L "$D/crond.out"
is cron-rotate 'ok' sh -c 'i=0; until [ -e cronran ]; do i=$((i+1)); [ $i -lt 800 ] || { cat crond.out; exit 1; }; sleep 0.1; done; [ -e l/app.log.2.gz ] && echo ok'
finish
