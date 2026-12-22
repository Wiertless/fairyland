# php-fpm behind nginx: FastCGI over a unix socket, POST, concurrent requests, reload, quit
. "$(dirname "$0")/lib2.sh"
mkdir www tmp
cat > www/i.php <<'M'
<?php echo "sum ", array_sum(explode(',', $_REQUEST['n'] ?? '1,2,3')), " ", PHP_SAPI, "\n";
M
cat > fpm.conf <<M
[global]
pid = $D/fpm.pid
error_log = $D/fpm.log
[www]
user = nobody
group = nobody
listen = $D/fpm.sock
listen.mode = 0666
pm = dynamic
pm.max_children = 6
pm.start_servers = 2
pm.min_spare_servers = 1
pm.max_spare_servers = 3
M
cat > nginx.conf <<M
user root;
worker_processes 2;
pid $D/ng.pid;
error_log $D/ng.log;
events {}
http {
  access_log off;
  client_body_temp_path $D/tmp/body; fastcgi_temp_path $D/tmp/fcgi; proxy_temp_path $D/tmp/proxy;
  uwsgi_temp_path $D/tmp/uwsgi; scgi_temp_path $D/tmp/scgi;
  server {
    listen 127.0.0.1:18090; root $D/www;
    location ~ \.php\$ { include /etc/nginx/fastcgi_params; fastcgi_param SCRIPT_FILENAME \$document_root\$fastcgi_script_name; fastcgi_pass unix:$D/fpm.sock; }
  }
}
M
cleanups='nginx -c $D/nginx.conf -s quit 2>/dev/null; [ -f $D/fpm.pid ] && kill $(cat $D/fpm.pid)'
is start '' sh -c "php-fpm84 -R -y $D/fpm.conf -d pcre.jit=0 >start.log 2>&1 || cat start.log; nginx -c $D/nginx.conf -e $D/ng.log || tail ng.log"
up 18090; wait_for 20 test -S fpm.sock
U=http://127.0.0.1:18090/i.php
is get 'sum 6 fpm-fcgi' curl -sS -m 20 $U
is post 'sum 42 fpm-fcgi' curl -sS -m 20 -d n=40,2 $U
is concurrent '40' sh -c "for i in \$(seq 40); do curl -sS -m 30 '$U?n=1,1' > r\$i & done; wait; cat r* | grep -c 'sum 2'"
is reload 'sum 6 fpm-fcgi' sh -c "kill -USR2 \$(cat fpm.pid); sleep 2; curl -sS -m 20 $U"
is quit ok sh -c 'p=$(cat fpm.pid); kill -QUIT $p; i=0; while [ -e /proc/$p ] && ! grep -q "^State:.Z" /proc/$p/status; do i=$((i+1)); [ $i -lt 100 ] || exit 1; sleep 0.1; done; echo ok'
finish
