# MariaDB: install, serve on TCP and a unix socket, queries, concurrent clients, clean shutdown and restart
. "$(dirname "$0")/lib2.sh"
S=$D/sock
cleanups='[ -f $D/pid ] && kill $(cat $D/pid) 2>/dev/null; sleep 1'
opts="--no-defaults --user=root --datadir=$D/data"
is install-db ok sh -c "timeout 500 mariadb-install-db $opts --auth-root-authentication-method=normal >inst.log 2>&1 && echo ok || tail -30 inst.log"
[ $fails = 0 ] || finish
start() { bg server mariadbd $opts --socket=$S --port=13306 --bind-address=127.0.0.1 --pid-file=$D/pid --skip-grant-tables=0; wait_for 120 mariadb-admin --no-defaults -S $S -uroot ping; }
chk start start
[ $fails = 0 ] || finish
q() { timeout 100 mariadb --no-defaults -S $S -uroot -N -B "$@"; }
is insert '10000	50005000' q -e 'create database d; create table d.t(a int primary key, w int default 0) engine=innodb; insert into d.t(a) with recursive r(n) as (select 1 union all select n+1 from r where n<1000) select n from r; insert into d.t(a) select t.a+1000*k.a from d.t t, (select a from d.t where a<=9) k; select count(*), sum(a) from d.t'
concurrent() { for w in 1 2 3 4 5 6; do (q -e "begin; insert into d.t select a+$w*100000, $w from d.t where a<=500; commit" || echo "client $w failed") & done; wait; q -e 'select count(*), count(distinct w) from d.t where w>0'; }
is concurrent '3000	6' concurrent
is tcp '1' timeout 60 mariadb --no-defaults -h 127.0.0.1 -P 13306 --protocol=tcp --skip-ssl -uroot -N -B -e 'select 1'
is dump '1' sh -c "timeout 100 mariadb-dump --no-defaults -S $S -uroot d > dump.sql && grep -c 'CREATE TABLE \`t\`' dump.sql"
is shutdown ok sh -c "timeout 100 mariadb-admin --no-defaults -S $S -uroot shutdown && sleep 2 && grep -q 'Shutdown complete' server.log && echo ok || tail -20 server.log"
chk restart start
is persisted '13000' q -e 'select count(*) from d.t'
q -e shutdown 2>/dev/null
finish
