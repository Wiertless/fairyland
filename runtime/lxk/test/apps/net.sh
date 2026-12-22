# curl against a local python server (GET/POST/404/parallel/keep-alive), rsync local and daemon
. "$(dirname "$0")/lib.sh"
trap 'kill $hp $rp 2>/dev/null' EXIT
mkdir www; seq 500000 > www/big; echo hello > www/h
cat > srv.py <<'M'
import http.server, functools
class H(http.server.SimpleHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def do_POST(self):
        b = self.rfile.read(int(self.headers["Content-Length"]))[::-1]
        self.send_response(200); self.send_header("Content-Length", str(len(b))); self.end_headers(); self.wfile.write(b)
    def log_message(self, *a): pass
http.server.ThreadingHTTPServer(("127.0.0.1", 18080), functools.partial(H, directory="www")).serve_forever()
M
python3 srv.py >srv.log 2>&1 & hp=$!
U=http://127.0.0.1:18080
wait_for 60 curl -s $U/h || { bad server; cat srv.log; finish; }
is get hello curl -s $U/h
is big ok sh -c "curl -s -o big $U/big && cmp big www/big && echo ok"
is post 'cba' curl -s -d abc $U/
is 404 'rc=22 404' sh -c "curl -s -f -o /dev/null -w '%{http_code}' $U/nope >c; echo rc=\$? \$(cat c)"
is parallel '8' sh -c "curl -s -Z $(for i in 1 2 3 4 5 6 7 8; do printf '%s ' -o p$i $U/big; done) && for f in p?; do cmp \$f www/big && echo; done | wc -l"
is keepalive '1 200;0 200;' curl -s -o /dev/null -o /dev/null -w '%{num_connects} %{http_code};' $U/h $U/h
is rsync-local 'b c|b' sh -c 'mkdir -p s && touch s/b s/c && rsync -a s/ t/ && a=$(ls t | paste -sd" ") && rm s/c && rsync -a --delete s/ t/ && echo "$a|$(ls t)"'
printf 'use chroot = no\nuid = root\ngid = root\n[m]\npath = %s\nread only = no\n' "$D/www" > rsyncd.conf
rsync --daemon --no-detach --config=rsyncd.conf --port=18873 --address=127.0.0.1 >rsyncd.log 2>&1 & rp=$!
wait_for 20 rsync rsync://127.0.0.1:18873/m/h || cat rsyncd.log
is rsync-daemon ok sh -c 'rsync -a rsync://127.0.0.1:18873/m/ got/ && cmp got/big www/big && rsync -a s/b rsync://127.0.0.1:18873/m/pushed && [ -f www/pushed ] && echo ok'
finish
