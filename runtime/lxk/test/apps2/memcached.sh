# memcached: as a daemon, threads, TCP and a unix socket, concurrent clients
. "$(dirname "$0")/lib2.sh"
cleanups='kill $(cat $D/pid $D/upid 2>/dev/null) 2>/dev/null'
chk daemon memcached -d -u root -t 4 -l 127.0.0.1 -p 11311 -P "$D/pid"
chk unix-daemon memcached -d -u root -s "$D/sock" -P "$D/upid"
up 11311; wait_for 20 test -S sock
cat > c.py <<'M'
import socket, sys, threading
def conn(unix=False):
    if unix:
        s = socket.socket(socket.AF_UNIX); s.connect("sock")
    else:
        s = socket.create_connection(("127.0.0.1", 11311))
    s.settimeout(20)
    return s.makefile("rwb")
def cmd(f, line, data=None, end=None):
    f.write(line.encode() + b"\r\n" + (data + b"\r\n" if data is not None else b"")); f.flush()
    out = [f.readline().strip()]
    while end and out[-1] != end:
        out.append(f.readline().strip())
    return out
f = conn()
big = bytes(range(256)) * 1000
print(cmd(f, "set big 0 0 %d" % len(big), big)[0].decode())
f.write(b"get big\r\n"); f.flush(); f.readline()
print(f.read(len(big)) == big, f.read(2) == b"\r\n", f.readline().strip().decode())
cmd(f, "set n 0 0 1", b"0")
def work():
    g = conn()
    for _ in range(200):
        cmd(g, "incr n 1")
ts = [threading.Thread(target=work) for _ in range(20)]
[t.start() for t in ts]; [t.join() for t in ts]
print(cmd(f, "get n", end=b"END")[1].decode())
u = conn(True)
print(cmd(u, "set k 0 1 1", b"x")[0].decode())
import time; time.sleep(2.5)
print(cmd(u, "get k")[0].decode())
M
is clients 'STORED
True True END
4000
STORED
END' timeout 60 python3 c.py
finish
