# nginx: master + 2 workers as user nginx, serve a file, reload (SIGHUP) replaces the workers, quit
. "$(dirname "$0")/lib.sh"
trap '[ -f "$D/pid" ] && kill $(cat "$D/pid") 2>/dev/null' EXIT
mkdir www tmp; chmod 777 tmp; echo served > www/f; dd if=/dev/urandom of=www/big bs=1M count=8 2>/dev/null; chmod 644 www/*
conf() {
  cat > nginx.conf <<M
user nginx;
worker_processes 2;
pid $D/pid;
error_log $D/error.log info;
events { worker_connections 64; }
http {
  access_log $D/access.log;
  sendfile on;
  client_body_temp_path $D/tmp/body; proxy_temp_path $D/tmp/proxy; fastcgi_temp_path $D/tmp/fcgi;
  uwsgi_temp_path $D/tmp/uwsgi; scgi_temp_path $D/tmp/scgi;
  server { listen 127.0.0.1:18081; root $D/www; add_header X-Gen $1; }
}
M
}
workers() { pgrep -P "$(cat pid)" | sort | tr '\n' ' '; }
two() { [ "$(workers | wc -w)" = 2 ]; }
U=http://127.0.0.1:18081
conf one
is start '' nginx -c "$D/nginx.conf" -e "$D/error.log"
wait_for 20 two
is serve 'served' curl -s -m 20 $U/f
is sendfile ok sh -c "curl -s -m 60 -o big $U/big && cmp big www/big && echo ok"
is workers '2 nginx' sh -c 'echo $(pgrep -P $(cat pid) | wc -l) $(for p in $(pgrep -P $(cat pid)); do ps -o user= -p $p 2>/dev/null || ps -o pid,user | awk -v p=$p "\$1==p {print \$2}"; done | sort -u)'
old=$(workers)
gen() { curl -s -m 5 -D - -o /dev/null $U/f | grep -q "X-Gen: $1"; }
replaced() { two && for p in $(workers); do case " $old" in *" $p "*) return 1 ;; esac; done; }
reload() { conf two; nginx -c "$D/nginx.conf" -e "$D/error.log" -s reload && wait_for 30 gen two && wait_for 30 replaced && echo ok || { echo "old $old new $(workers)"; tail -20 error.log; }; }
is reload ok reload
is log-lines ok sh -c '[ $(grep -c "GET /f" access.log) -ge 2 ] && echo ok'
quit() { m=$(cat pid); nginx -c "$D/nginx.conf" -e "$D/error.log" -s quit; i=0; while alive $m; do i=$((i+1)); [ $i -lt 100 ] || { tail -20 error.log; return 1; }; sleep 0.1; done; echo "gone $(pgrep -x nginx | wc -l)"; }
is quit 'gone 0' quit
finish
