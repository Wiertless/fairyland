# postgresql: initdb as the postgres user (su), start, queries, concurrent clients, pgbench, clean stop, restart
. "$(dirname "$0")/lib.sh"
B=/usr/libexec/postgresql17; export PGHOST=$D PGPORT=15432
as() { su -s /bin/sh postgres -c "$1"; }
q() { as "psql -h $D -p 15432 -v ON_ERROR_STOP=1 -qtA -c \"$1\""; }
mkdir data; chown postgres:postgres data "$D"
trap '[ -f "$D/data/postmaster.pid" ] && as "$B/pg_ctl -D $D/data -m immediate stop" >/dev/null 2>&1' EXIT
is initdb ok sh -c "su -s /bin/sh postgres -c '$B/initdb -D $D/data -A trust' >init.log 2>&1 && echo ok || tail -20 init.log"
[ $fails = 0 ] || finish
start() { as "$B/pg_ctl -D $D/data -l $D/log -w -t 60 -o '-c listen_addresses=127.0.0.1 -p 15432 -k $D' start" >start.log 2>&1 && echo ok || { cat start.log; tail -30 log; }; }
is start ok start
[ $fails = 0 ] || finish
is insert '100000|5000050000' q 'create table t(a int primary key, w int default 0); insert into t(a) select generate_series(1,100000); select count(*), sum(a) from t'
is tcp '1' as "psql -h 127.0.0.1 -p 15432 -qtA -c 'select 1'"
concurrent() { for w in 1 2 3 4 5 6; do (q "insert into t select g + $w * 1000000, $w from generate_series(1,2000) g" || echo "client $w failed") & done; wait; q 'select count(*), count(distinct w) from t where w > 0'; }
is concurrent '12000|6' concurrent
is parallel-query '112000' q 'set debug_parallel_query = on; set max_parallel_workers_per_gather = 2; select count(*) from t'
is notify 'n' sh -c "su -s /bin/sh postgres -c \"psql -h $D -p 15432 -qtA -c 'listen c' -c 'notify c' -c 'select 1'\" 2>&1 | grep -c 'Asynchronous notification \"c\"' | sed s/1/n/"
is pgbench ok sh -c "su -s /bin/sh postgres -c 'pgbench -h $D -p 15432 -i -q postgres && pgbench -h $D -p 15432 -c 4 -j 2 -t 50 postgres' >bench.log 2>&1 && grep -q 'processed: 200/200' bench.log && echo ok || tail -20 bench.log"
is stop 'ok' sh -c "su -s /bin/sh postgres -c '$B/pg_ctl -D $D/data -w -t 60 -m fast stop' >/dev/null && grep -q 'database system is shut down' log && [ ! -e data/postmaster.pid ] && echo ok || tail -30 log"
is restart-data '112000' sh -c "su -s /bin/sh postgres -c \"$B/pg_ctl -D $D/data -l $D/log -w -t 60 -o '-c listen_addresses= -p 15432 -k $D' start\" >/dev/null && su -s /bin/sh postgres -c \"psql -h $D -p 15432 -qtAc 'select count(*) from t'\""
[ $fails = 0 ] || { echo "-- log"; tail -30 log; }
finish
