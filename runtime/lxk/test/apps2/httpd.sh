# Apache httpd, prefork and event: static files, CGI (mod_cgi / mod_cgid), concurrent load, graceful restart, stop
. "$(dirname "$0")/lib2.sh"
mkdir www cgi; echo static > www/f
printf '#!/bin/sh\necho "Content-Type: text/plain"; echo; echo "cgi $QUERY_STRING"\n' > cgi/s; chmod 755 cgi/s
M=/usr/lib/apache2
cleanups='for m in prefork event; do [ -f $D/$m.pid ] && kill $(cat $D/$m.pid) 2>/dev/null; done'
for mpm in prefork event; do
  cgimod=cgi; [ $mpm = prefork ] || cgimod=cgid
  port=18091; [ $mpm = prefork ] || port=18092
  {
    for m in mpm_$mpm authz_core mime alias $cgimod unixd dir; do echo "LoadModule ${m}_module $M/mod_$m.so"; done
    cat <<C
ServerName localhost
Listen 127.0.0.1:$port
User nobody
Group nobody
PidFile $D/$mpm.pid
ErrorLog $D/$mpm.log
DocumentRoot $D/www
TypesConfig /etc/apache2/mime.types
ScriptAlias /cgi/ $D/cgi/
DefaultRuntimeDir $D
<Directory $D>
Require all granted
</Directory>
C
    [ $cgimod = cgi ] || echo "ScriptSock $D/cgisock"
  } > $mpm.conf
  U=http://127.0.0.1:$port
  is $mpm-start '' httpd -f "$D/$mpm.conf"
  chk $mpm-up up $port
  is $mpm-static 'static' curl -sS -m 20 $U/f
  is $mpm-cgi 'cgi a=1' curl -sS -m 20 "$U/cgi/s?a=1"
  is $mpm-load '100' sh -c "for i in \$(seq 100); do curl -sS -m 40 $U/cgi/s?x > $mpm.r\$i & done; wait; cat $mpm.r* | grep -c '^cgi x'"
  is $mpm-graceful 'static' sh -c "kill -USR1 \$(cat $D/$mpm.pid); sleep 2; curl -sS -m 20 $U/f"
  is $mpm-stop ok sh -c "httpd -f $D/$mpm.conf -k stop; i=0; while [ -e $D/$mpm.pid ]; do i=\$((i+1)); [ \$i -lt 150 ] || exit 1; sleep 0.1; done; echo ok"
done
finish
