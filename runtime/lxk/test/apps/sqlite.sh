# sqlite3: a file database, WAL, concurrent writers (fcntl locks across processes), integrity
. "$(dirname "$0")/lib.sh"
q() { sqlite3 -cmd '.timeout 20000' db "$1"; }
is insert '10000|50005000' q 'CREATE TABLE t(a INTEGER, b TEXT); WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM c WHERE x<10000) INSERT INTO t SELECT x, hex(randomblob(20)) FROM c; SELECT count(*), sum(a) FROM t'
writers() { for w in 1 2 3 4; do (i=0; while [ $i -lt 25 ]; do q "INSERT INTO t VALUES(0,'w$w')" || echo "writer $w failed"; i=$((i+1)); done) & done; wait; q "SELECT count(*) FROM t WHERE a=0"; q 'PRAGMA integrity_check'; }
is rollback-journal-writers '100
ok' writers
q 'DELETE FROM t WHERE a=0' >/dev/null
is wal 'wal' q 'PRAGMA journal_mode=WAL'
is wal-writers '100
ok' writers
finish
