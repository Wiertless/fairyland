# SQLite under concurrent writers: processes (rollback journal and WAL), threads
. "$(dirname "$0")/lib2.sh"
for mode in delete wal; do
  sqlite3 $mode.db "pragma journal_mode=$mode; create table t(w, i); create table n(v); insert into n values(0)" >/dev/null
  cat > w.sh <<M
for i in \$(seq 40); do echo "begin immediate; insert into t values(\$1, \$i); update n set v = v + 1; commit;"; done |
  timeout 100 sqlite3 -cmd '.timeout 60000' $mode.db || echo writer \$1 failed
M
  is $mode '320 320 ok' sh -c "for w in 1 2 3 4 5 6 7 8; do sh w.sh \$w & done; wait; echo \$(sqlite3 $mode.db 'select count(*) from t; select v from n; pragma integrity_check')"
done
cat > t.py <<'M'
import sqlite3, threading, multiprocessing
def work(w):
    c = sqlite3.connect("py.db", timeout=60)
    for i in range(50):
        with c:
            c.execute("insert into t values(?, ?)", (w, i))
    c.close()
c = sqlite3.connect("py.db"); c.execute("pragma journal_mode=wal"); c.execute("create table t(w, i)"); c.commit()
ts = [threading.Thread(target=work, args=(w,)) for w in range(4)]
ps = [multiprocessing.get_context("fork").Process(target=work, args=(w,)) for w in range(4, 8)]
[p.start() for p in ps]; [t.start() for t in ts]
[x.join() for x in ts + ps]
print(*c.execute("select count(*), count(distinct w) from t").fetchone(), [p.exitcode for p in ps])
M
is threads-and-forks '400 8 [0, 0, 0, 0]' timeout 100 python3 t.py
finish
