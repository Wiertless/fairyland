# the python checks: check.py SECTION, one PASS/FAIL line per check
import os, sys, time, signal, traceback, subprocess, threading

failed = False

def check(name, want, fn):
    global failed
    print("RUN ", name, flush=True)
    try:
        got = fn()
    except BaseException:
        got = traceback.format_exc(limit=8)
    if got == want:
        print("PASS", name, flush=True)
    else:
        failed = True
        print("FAIL", name, "\n  want:", repr(want), "\n  got: ", got if isinstance(got, str) else repr(got), flush=True)

def sh(*a, **k):
    return subprocess.run(a, capture_output=True, text=True, timeout=30, check=True, **k).stdout

def s_subprocess():
    check("run", "out\n", lambda: sh("echo", "out"))
    check("shell-pipe", "3\n", lambda: sh("seq 3 | wc -l", shell=True))
    check("status", (3, -15), lambda: (subprocess.call("exit 3", shell=True), (lambda p: (p.terminate(), p.wait(10))[1])(subprocess.Popen(["sleep", "30"]))))
    check("communicate", 1000000, lambda: len(subprocess.run(["cat"], input="x" * 1000000, capture_output=True, text=True, timeout=30).stdout))
    def chain():
        a = subprocess.Popen(["seq", "1000"], stdout=subprocess.PIPE)
        b = subprocess.Popen(["grep", "-c", "7"], stdin=a.stdout, stdout=subprocess.PIPE, text=True)
        a.stdout.close()
        return b.communicate(timeout=30)[0], a.wait(10)
    check("popen-chain", ("271\n", 0), chain)
    def timeout():
        try:
            subprocess.run(["sleep", "30"], timeout=0.5)
        except subprocess.TimeoutExpired:
            return "expired"
    check("timeout", "expired", timeout)
    def passfd():
        r, w = os.pipe()
        subprocess.run([sys.executable, "-c", f"import os; os.write({w}, b'via fd')"], pass_fds=[w], timeout=30, check=True)
        os.close(w)
        return os.read(r, 100)
    check("pass_fds", b"via fd", passfd)
    check("new-session", "1\n", lambda: sh(sys.executable, "-c", "import os; print(int(os.getsid(0) == os.getpid()))", start_new_session=True))
    # preexec_fn (and user=) force a real fork+exec instead of posix_spawn/vfork
    check("preexec", "new\n", lambda: sh("pwd", preexec_fn=lambda: os.chdir("/")).replace("/", "new"))
    check("user", "65534 65534\n", lambda: sh("sh", "-c", "echo $(id -u) $(id -g)", user=65534, group=65534, extra_groups=[]))
    def enoent():
        try:
            subprocess.run(["/nonexistent"])
        except FileNotFoundError as e:
            return e.errno
    check("enoent", 2, enoent)

def square(x):
    return x * x

def add(v, lock, n):
    for _ in range(n):
        with lock:
            v.value += 1

def shm_write(name, q):
    from multiprocessing import shared_memory
    s = shared_memory.SharedMemory(name=name)
    s.buf[:5] = b"child"
    s.close()
    q.put(os.getpid())

def echo_conn(c):
    c.send(c.recv()[::-1])

def s_mp(method):
    import multiprocessing as mp
    from multiprocessing import shared_memory
    from concurrent.futures import ProcessPoolExecutor
    ctx = mp.get_context(method)
    def pool():
        with ctx.Pool(4) as p:
            return sum(p.map(square, range(1000), chunksize=10))
    check(method + "-pool", 332833500, pool)
    def lock():
        v, l = ctx.Value("i", 0, lock=False), ctx.Lock()
        ps = [ctx.Process(target=add, args=(v, l, 500)) for _ in range(4)]
        for p in ps:
            p.start()
        for p in ps:
            p.join(60)
        return v.value, [p.exitcode for p in ps]
    check(method + "-lock-value", (2000, [0] * 4), lock)
    def shm():
        s = shared_memory.SharedMemory(create=True, size=100)
        try:
            q = ctx.Queue()
            p = ctx.Process(target=shm_write, args=(s.name, q))
            p.start()
            pid = q.get(timeout=60)
            p.join(60)
            return bytes(s.buf[:5]), pid == p.pid, p.exitcode
        finally:
            s.close()
            s.unlink()
    check(method + "-shared-memory", (b"child", True, 0), shm)
    def pipe():
        a, b = ctx.Pipe()
        p = ctx.Process(target=echo_conn, args=(b,))
        p.start()
        a.send("olleh")
        r = a.recv() if a.poll(60) else None
        p.join(60)
        return r
    check(method + "-pipe", "hello", pipe)
    def executor():
        with ProcessPoolExecutor(2, mp_context=ctx) as e:
            return list(e.map(square, range(5), timeout=60))
    check(method + "-executor", [0, 1, 4, 9, 16], executor)

def s_fork():
    s_mp("fork")

def s_spawn():
    s_mp("spawn")

def s_forkserver():
    s_mp("forkserver")

def s_threads():
    def count():
        n, l = [0], threading.Lock()
        def f():
            for _ in range(20000):
                with l:
                    n[0] += 1
        ts = [threading.Thread(target=f) for _ in range(8)]
        for t in ts:
            t.start()
        for t in ts:
            t.join(60)
        return n[0]
    check("lock", 160000, count)
    def queue():
        from concurrent.futures import ThreadPoolExecutor
        with ThreadPoolExecutor(8) as e:
            return sum(e.map(square, range(1000)))
    check("executor", 332833500, queue)
    def fork_threads():
        ev = threading.Event()
        t = threading.Thread(target=ev.wait)
        t.start()
        out = sh("echo", "x")
        ev.set()
        t.join(10)
        return out
    check("exec-with-threads", "x\n", fork_threads)
    def sig():
        got = []
        signal.signal(signal.SIGALRM, lambda *a: got.append("alrm"))
        signal.setitimer(signal.ITIMER_REAL, 0.2)
        t0 = time.monotonic()
        time.sleep(1)
        return got, time.monotonic() - t0 >= 0.95
    check("signal-sleep", (["alrm"], True), sig)
    def mm():
        import mmap
        with open("m", "w+b") as f:
            f.truncate(65536)
            m = mmap.mmap(f.fileno(), 65536)
            pid = os.fork()
            if not pid:
                m[0:3] = b"kid"
                os._exit(0)
            os.waitpid(pid, 0)
            return m[0:3], os.pread(f.fileno(), 3, 0)
    check("mmap-shared-fork", (b"kid", b"kid"), mm)

def s_asyncio():
    import asyncio
    async def procs():
        async def one(i):
            p = await asyncio.create_subprocess_exec("sh", "-c", f"sleep 0.2; echo {i}; exit {i}", stdout=asyncio.subprocess.PIPE)
            o, _ = await p.communicate()
            return int(o), p.returncode
        return await asyncio.wait_for(asyncio.gather(*map(one, range(8))), 60)
    check("subprocess", [(i, i) for i in range(8)], lambda: asyncio.run(procs()))
    async def echo():
        async def handle(r, w):
            w.write((await r.readline()).upper())
            await w.drain()
            w.close()
        srv = await asyncio.start_server(handle, "127.0.0.1", 0)
        port = srv.sockets[0].getsockname()[1]
        async def client(i):
            r, w = await asyncio.open_connection("127.0.0.1", port)
            w.write(f"c{i}\n".encode())
            d = await r.read()
            w.close()
            return d
        async with srv:
            return await asyncio.wait_for(asyncio.gather(*map(client, range(20))), 60)
    check("streams", [f"C{i}\n".encode() for i in range(20)], lambda: asyncio.run(echo()))
    async def sig():
        loop = asyncio.get_running_loop()
        f = loop.create_future()
        loop.add_signal_handler(signal.SIGUSR1, f.set_result, "usr1")
        os.kill(os.getpid(), signal.SIGUSR1)
        return await asyncio.wait_for(f, 10), await loop.run_in_executor(None, square, 7)
    check("signal-executor", ("usr1", 49), lambda: asyncio.run(sig()))

def s_sockets():
    import socket, socketserver, selectors
    class H(socketserver.StreamRequestHandler):
        def handle(self):
            self.wfile.write(self.rfile.readline()[::-1])
    def serve(cls, addr):
        with cls(addr, H) as srv:
            threading.Thread(target=srv.serve_forever, daemon=True).start()
            c = socket.socket(srv.address_family)
            c.settimeout(20)
            c.connect(srv.server_address)
            c.sendall(b"\nolleh")
            c.shutdown(socket.SHUT_WR)
            d = c.makefile("rb").read()
            c.close()
            srv.shutdown()
            return d
    check("tcp", b"\n", lambda: serve(socketserver.ThreadingTCPServer, ("127.0.0.1", 0)))
    check("unix", b"\n", lambda: serve(socketserver.ThreadingUnixStreamServer, os.path.abspath("sock")))
    check("ipv6", b"ping", lambda: (lambda s: (s.bind(("::1", 0)), s.sendto(b"ping", s.getsockname()), s.settimeout(10), s.recv(10))[3])(socket.socket(socket.AF_INET6, socket.SOCK_DGRAM)))
    def fds():
        a, b = socket.socketpair()
        r, w = os.pipe()
        pid = os.fork()
        if not pid:
            _, got, _, _ = socket.recv_fds(b, 10, 1)
            os.write(got[0], b"passed")
            os._exit(0)
        socket.send_fds(a, [b"x"], [w])
        os.close(w)
        sel = selectors.DefaultSelector()
        sel.register(r, selectors.EVENT_READ)
        d = os.read(r, 10) if sel.select(20) else None
        os.waitpid(pid, 0)
        return d
    check("send_fds", b"passed", fds)
    check("getaddrinfo", "127.0.0.1", lambda: socket.getaddrinfo("localhost", 80, socket.AF_INET)[0][4][0])

def s_sqlite():
    import sqlite3
    def q():
        db = sqlite3.connect("db")
        db.execute("create table t(a)")
        with db:
            db.executemany("insert into t values(?)", [(i,) for i in range(1000)])
        r = []
        t = threading.Thread(target=lambda: r.append(sqlite3.connect("db").execute("select sum(a) from t").fetchone()[0]))
        t.start()
        t.join(30)
        return r
    check("sqlite3", [499500], q)

if __name__ == "__main__":
    globals()["s_" + sys.argv[1]]()
    sys.exit(failed)
