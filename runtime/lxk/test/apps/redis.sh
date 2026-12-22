# redis: set/get, pipelined load, BGSAVE and BGREWRITEAOF (fork), reload from disk, shutdown
. "$(dirname "$0")/lib.sh"
r() { redis-cli -p 16379 "$@"; }
trap 'r shutdown nosave >/dev/null 2>&1' EXIT
start() { redis-server --port 16379 --bind 127.0.0.1 --dir "$D" --daemonize yes --logfile "$D/log" --save "" && wait_for 30 r ping && r ping || tail -20 log; }
is start PONG start
is set-get 'OK bar' sh -c 'echo $(redis-cli -p 16379 set foo bar) $(redis-cli -p 16379 get foo)'
is pipeline '10001' sh -c 'seq 10000 | sed "s/.*/set k& v&/" | redis-cli -p 16379 --pipe >/dev/null && redis-cli -p 16379 dbsize'
saved() { r info persistence | tr -d '\r' | grep -q "^$1_in_progress:0" && r info persistence | tr -d '\r' | grep -q "^$2:ok"; }
bg() { r bgsave; wait_for 30 saved rdb_bgsave rdb_last_bgsave_status && head -c5 dump.rdb || tail -20 log; }
is bgsave 'Background saving started
REDIS' bg
aof() { r config set appendonly yes; sleep 1; wait_for 30 saved aof_rewrite aof_last_bgrewrite_status && r set after aof && ls appendonlydir | grep -c manifest || tail -20 log; }
is aof 'OK
OK
1' aof
reload() { r shutdown nosave; sleep 1; redis-server --port 16379 --bind 127.0.0.1 --dir "$D" --daemonize yes --logfile "$D/log" --save "" --appendonly yes; wait_for 30 r ping; wait_for 30 sh -c 'redis-cli -p 16379 get after | grep -q aof'; echo $(r dbsize) $(r get k77) $(r get after); }
is reload '10002 v77 aof' reload
is shutdown 'gone' sh -c 'redis-cli -p 16379 shutdown nosave; sleep 1; redis-cli -p 16379 ping >/dev/null 2>&1 || echo gone'
finish
