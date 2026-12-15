#!/usr/bin/env python3
"""Off-device test of jitbroker.py against a fake debugserver (gdb-remote over TCP on 127.0.0.1).

Scripted inferior: stop 1 = brk #0xf00d prepare(0, 4 pages); stop 2 = SIGSEGV at a plain instruction (must be
passed on with vCont;S0b); stop 3 = prepare(0x5000000, 1 page) with x0/x1 not expedited (read with `p`);
stop 4 = brk #0xf00d detach. The fake starts in ack mode, uses RLE + escapes in replies, checks every packet.
Run: python3 -I spikes/jit/test_jitbroker.py
"""
import os
import socket
import subprocess
import sys
import threading

HERE = os.path.dirname(os.path.abspath(__file__))
BRK_F00D = 0xD43E01A0
NOP = 0xD503201F
RX = 0x1_2340_0000


def le(v):
    return v.to_bytes(8, "little").hex()


def rle(s):  # compress runs (>3) like debugserver does: c*<n+29>
    out, i = [], 0
    while i < len(s):
        j = i
        while j < len(s) and s[j] == s[i] and j - i < 97:
            j += 1
        n = j - i
        if n > 3 and chr(n - 1 + 29) not in "#$+-*}":
            out.append(s[i] + "*" + chr(n - 1 + 29))
        else:
            out.append(s[i] * n)
        i = j
    return "".join(out)


def frame(body):
    b = body.encode("latin-1")
    return b"$" + b + b"#" + b"%02x" % (sum(b) & 0xFF)


class Fake:
    def __init__(self):
        self.ls = socket.socket()
        self.ls.bind(("127.0.0.1", 0))
        self.ls.listen(1)
        self.port = self.ls.getsockname()[1]
        self.log = []
        self.mem = {}
        self.regs = {}
        self.ack = True
        self.err = None
        self.stops = [
            (5, 0x1000, BRK_F00D, {0: 0, 1: 4 * 16384, 16: 1}, True),
            (11, 0x2000, NOP, {}, True),
            (5, 0x3000, BRK_F00D, {0: 0x5000000, 1: 16384, 16: 1}, False),
            (5, 0x4000, BRK_F00D, {16: 0}, True),
        ]
        self.cur = None
        threading.Thread(target=self.serve, daemon=True).start()

    def stop_reply(self):
        sig, pc, insn, regs, expedite = self.stops.pop(0)
        self.mem[pc] = insn
        self.regs = dict(regs)
        self.regs[32] = pc
        self.cur = (pc, regs)
        fields = f"T{sig:02x}thread:1a2b;"
        shown = regs if expedite else {k: v for k, v in regs.items() if k == 16}
        for n, v in sorted(shown.items()):
            fields += f"{n:02x}:{rle(le(v))};"
        fields += f"20:{le(pc)};"
        return fields

    def handle(self, p):
        self.log.append(p)
        if p == "QStartNoAckMode":
            return "OK"
        if p == "QThreadSuffixSupported" or p.startswith("QSetIgnoredExceptions:"):
            return "OK"
        if p.startswith("vAttach;"):
            assert int(p[8:], 16) == 4242, p
            return "T11thread:1a2b;"
        if p == "c" or p.startswith("vCont;S"):
            return self.stop_reply()
        if p.startswith("m"):
            a, n = p[1:].split(",")
            return self.mem[int(a, 16)].to_bytes(4, "little").hex()
        if p.startswith("_M"):
            return f"{RX:x}"
        if p.startswith("M"):
            a, rest = p[1:].split(",")
            assert rest == "1:69", p
            self.mem[int(a, 16)] = 0x69
            return "OK"
        if p.startswith("p"):
            n = int(p[1:].split(";")[0], 16)
            return rle(le(self.regs[n]))
        if p.startswith("P"):
            n, v = p[1:].split(";")[0].split("=")
            self.regs[int(n, 16)] = int.from_bytes(bytes.fromhex(v), "little")
            return "OK"
        if p == "D":
            return "OK"
        return ""

    def serve(self):
        try:
            c, _ = self.ls.accept()
            buf = b""
            while True:
                d = c.recv(65536)
                if not d:
                    return
                buf += d
                while True:
                    buf = buf.lstrip(b"+")
                    i = buf.find(b"$")
                    j = buf.find(b"#", i)
                    if i < 0 or j < 0 or len(buf) < j + 3:
                        break
                    body, cs = buf[i + 1 : j], buf[j + 1 : j + 3]
                    buf = buf[j + 3 :]
                    assert b"%02x" % (sum(body) & 0xFF) == cs, (body, cs)
                    if self.ack:
                        c.sendall(b"+")
                    p = body.decode()
                    r = self.handle(p)
                    out = frame(r)
                    if p == "QStartNoAckMode":
                        self.ack = False
                    if p == "c":  # console output packet first, as debugserver may send
                        out = frame("O" + b"hi\n".hex()) + out
                    c.sendall(out)
                    if p == "D":
                        return
        except Exception as e:  # noqa: BLE001 - reported by the test
            self.err = e


def main():
    f = Fake()
    r = subprocess.run([sys.executable, "-I", os.path.join(HERE, "jitbroker.py"), f"127.0.0.1:{f.port}", "4242",
                        "--timeout", "20"], capture_output=True, text=True, timeout=30)
    print(r.stdout, end="")
    print(r.stderr, end="", file=sys.stderr)
    ok = True

    def check(cond, what):
        nonlocal ok
        print(("ok   " if cond else "FAIL ") + what)
        ok &= bool(cond)

    check(f.err is None, f"fake server raised nothing ({f.err!r})")
    check(r.returncode == 0, "broker exit 0 after detach")
    log = f.log
    check(log[:4] == ["QStartNoAckMode", "QThreadSuffixSupported",
                      "QSetIgnoredExceptions:EXC_BAD_ACCESS|EXC_BAD_INSTRUCTION|EXC_ARITHMETIC", "vAttach;1092"],
          "handshake + ignored exceptions + attach")
    blessed = sorted(a for a, v in f.mem.items() if v == 0x69)
    check(blessed == sorted([RX + k * 16384 for k in range(4)] + [0x5000000]), f"0x69 written to each 16 KiB page {[hex(a) for a in blessed]}")
    check("_M10000,rx" in log, "rx allocation of 4 pages")
    check(f"P20={le(0x1004)};thread:1a2b;" in log, "pc advanced past first brk")
    check(f"P0={le(RX)};thread:1a2b;" in log, "x0 = allocated rx address")
    check("vCont;S0b:1a2b" in log, "SIGSEGV passed on to the process")
    check("p0;thread:1a2b;" in log and "p1;thread:1a2b;" in log, "x0/x1 read when not expedited")
    check(f"P0={le(0x5000000)};thread:1a2b;" in log, "x0 = given address when x0 != 0")
    check(log[-2:] == [f"P20={le(0x4004)};thread:1a2b;", "D"], "detach after the x16=0 brk")
    check("console: hi" in r.stdout, "console output packets skipped")
    import importlib.util
    spec = importlib.util.spec_from_file_location("jitbroker", os.path.join(HERE, "jitbroker.py"))
    jb = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(jb)
    check((jb.unix_sig(0x91), jb.unix_sig(0x92), jb.unix_sig(11)) == (10, 4, 11), "Mach exception pseudo-signals -> SIGBUS/SIGILL, others unchanged")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
