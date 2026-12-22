#!/usr/bin/env python3
"""JIT broker for spike S11 (docs/JIT.md §6): a gdb-remote client for the iPad's debugserver.

Attaches to a pid, services the StikJIT "universal" protocol (brk #0xf00d, x16 = 1: prepare region x0/x1 -> x0,
x16 = 0: detach), passes every other stop on to the process, and exits after the detach. Prepare = `_M<len>,rx`
when x0 is 0, then a one-byte write of 0x69 to every 16 KiB page (as StikJIT's ScriptRunner.swift).
Same behaviour as Scripts/universal.js of https://github.com/StikDebug/StikJIT (MPL-2.0); written from scratch.

Usage: jitbroker.py HOST:PORT PID [--timeout S]   (debugserver from `pymobiledevice3 developer debugserver
start-server --local-port PORT`). Every step logs its time. Exit 0 after a detach, 1 otherwise.
"""
import argparse
import re
import socket
import sys
import time

PAGE = 16384
BATCH = 128  # prepare packets in flight (no-ack mode), as StikJIT


def log(msg):
    print(f"[jitbroker {time.monotonic() - T0:8.3f}] {msg}", flush=True)


T0 = time.monotonic()


def checksum(body: bytes) -> bytes:
    return b"%02x" % (sum(body) & 0xFF)


def frame(body: str) -> bytes:
    b = body.encode()
    return b"$" + b + b"#" + checksum(b)


def decode(body: bytes) -> str:
    """Undo gdb-remote escaping (}x -> x^0x20) and run-length encoding (c*n -> c repeated n-29+1 times)."""
    out = bytearray()
    i = 0
    while i < len(body):
        c = body[i]
        if c == 0x7D and i + 1 < len(body):  # '}'
            out.append(body[i + 1] ^ 0x20)
            i += 2
        elif c == 0x2A and out and i + 1 < len(body):  # '*'
            out.extend(out[-1:] * (body[i + 1] - 29))
            i += 2
        else:
            out.append(c)
            i += 1
    return out.decode("latin-1")


class Remote:
    def __init__(self, sock, deadline):
        self.s = sock
        self.buf = b""
        self.ack = True
        self.deadline = deadline

    def _fill(self):
        left = self.deadline - time.monotonic()
        if left <= 0:
            raise TimeoutError("broker deadline")
        self.s.settimeout(min(left, 30))
        try:
            d = self.s.recv(65536)
        except socket.timeout:
            return  # loop re-checks the deadline
        if not d:
            raise ConnectionError("debugserver closed the connection")
        self.buf += d

    def send(self, body: str):
        self.s.sendall(frame(body))

    def recv(self) -> str:
        """Next packet body; skips acks; logs and skips console output packets ('O...')."""
        while True:
            while True:
                self.buf = self.buf.lstrip(b"+")
                if self.buf.startswith(b"-"):
                    raise ConnectionError("debugserver NAKed a packet")
                i = self.buf.find(b"$")
                j = self.buf.find(b"#", i + 1) if i >= 0 else -1
                if i >= 0 and j >= 0 and len(self.buf) >= j + 3:
                    break
                self._fill()
            body, cs = self.buf[i + 1 : j], self.buf[j + 1 : j + 3]
            self.buf = self.buf[j + 3 :]
            if self.ack:
                self.s.sendall(b"+" if checksum(body) == cs.lower() else b"-")
            text = decode(body)
            if text.startswith("O") and len(text) > 1 and re.fullmatch(r"O([0-9a-fA-F]{2})+", text):
                log("console: " + bytes.fromhex(text[1:]).decode("latin-1").rstrip())
                continue
            return text

    def cmd(self, body: str) -> str:
        self.send(body)
        return self.recv()


def le_hex(v: int) -> str:
    return v.to_bytes(8, "little").hex()


# debugserver reports Mach exceptions as pseudo-signals 0x91.. (EXC_BAD_ACCESS, EXC_BAD_INSTRUCTION, EXC_ARITHMETIC).
# Continuing with that number delivers nothing, so the faulting instruction re-runs forever: hand the process the
# BSD signal the kernel would have raised instead.
IGNORED_EXC = "EXC_BAD_ACCESS|EXC_BAD_INSTRUCTION|EXC_ARITHMETIC"
MACH_EXC_SIGNAL = {0x91: 10, 0x92: 4, 0x93: 8}  # SIGBUS, SIGILL, SIGFPE


def unix_sig(sig):
    return MACH_EXC_SIGNAL.get(sig, sig)


def parse_stop(r: str):
    """T/S stop reply -> (signal, fields dict). W/X (exit) -> (None, {})."""
    if r[:1] in ("W", "X"):
        return None, {}
    if r[:1] not in ("T", "S"):
        raise RuntimeError(f"unexpected stop reply {r[:80]!r}")
    sig = int(r[1:3], 16)
    f = {}
    for part in r[3:].split(";"):
        if ":" in part:
            k, v = part.split(":", 1)
            f[k] = v
    return sig, f


def reg(rem: Remote, f: dict, n: int, tid: str) -> int:
    v = f.get("%02x" % n) or f.get("%x" % n)
    if v is None:  # not expedited: read it
        v = rem.cmd(f"p{n:x}" + (f";thread:{tid};" if tid else ""))
        if v.startswith("E") or not v:
            raise RuntimeError(f"cannot read register {n}: {v}")
    return int.from_bytes(bytes.fromhex(v[:16]), "little")


def set_reg(rem: Remote, n: int, val: int, tid: str):
    r = rem.cmd(f"P{n:x}={le_hex(val)}" + (f";thread:{tid};" if tid else ""))
    if r != "OK":
        raise RuntimeError(f"P{n:x} -> {r}")


def prepare(rem: Remote, addr: int, length: int) -> int:
    t = time.monotonic()
    if addr == 0:
        r = rem.cmd(f"_M{length:x},rx")
        if not r or r.startswith("E"):
            log(f"_M{length:x},rx failed: {r}")
            return 0
        addr = int(r, 16)
        log(f"allocated rx 0x{addr:x} ({length >> 20} MiB) in {time.monotonic() - t:.3f} s")
    pages = (length + PAGE - 1) // PAGE
    t = time.monotonic()
    bad = 0
    for start in range(0, pages, BATCH):
        n = min(BATCH, pages - start)
        rem.s.sendall(b"".join(frame(f"M{addr + (start + k) * PAGE:x},1:69") for k in range(n)))
        for _ in range(n):
            if rem.recv() != "OK":
                bad += 1
    dt = time.monotonic() - t
    log(f"prepared {pages} pages at 0x{addr:x} in {dt:.3f} s ({dt / max(1, length >> 20) * 1e3:.2f} ms/MiB), {bad} errors")
    return addr if bad == 0 else 0


def run(host, port, pid, timeout) -> int:
    deadline = time.monotonic() + timeout
    log(f"connecting to {host}:{port}")
    sock = socket.create_connection((host, port), timeout=min(30, timeout))
    sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)  # many small request/reply packets
    rem = Remote(sock, deadline)
    if rem.cmd("QStartNoAckMode") == "OK":
        rem.ack = False
    rem.cmd("QThreadSuffixSupported")
    # Let the app's own SIGBUS/SIGILL/SIGFPE handlers see faults: by default debugserver takes these Mach exceptions,
    # and continuing (with any signal) re-runs the faulting instruction (as lldb's ignored-exceptions setting)
    r = rem.cmd(f"QSetIgnoredExceptions:{IGNORED_EXC}")
    if r != "OK":
        log(f"QSetIgnoredExceptions -> {r!r}: faults will loop through the broker")
    t = time.monotonic()
    r = rem.cmd(f"vAttach;{pid:x}")
    if r.startswith("E") or r[:1] not in ("T", "S"):
        log(f"attach to {pid} failed: {r}")
        return 1
    log(f"attached to pid {pid} in {time.monotonic() - t:.3f} s")
    nxt = "c"
    stops = 0
    while True:
        r = rem.cmd(nxt)
        stops += 1
        sig, f = parse_stop(r)
        if sig is None:
            log(f"process exited: {r}")
            return 1
        tid = f.get("thread", "")
        pc = reg(rem, f, 32, tid)
        word = rem.cmd(f"m{pc:x},4")
        insn = int.from_bytes(bytes.fromhex(word), "little") if re.fullmatch(r"[0-9a-fA-F]{8}", word) else 0
        if insn & 0xFFE0001F != 0xD4200000:  # not a brk: hand the signal to the process
            log(f"stop {stops}: signal {sig} at pc 0x{pc:x} (insn {word}), passing it on")
            nxt = f"vCont;S{unix_sig(sig):02x}" + (f":{tid}" if tid else "")
            continue
        imm = (insn >> 5) & 0xFFFF
        if imm != 0xF00D:
            log(f"stop {stops}: brk #0x{imm:x} at 0x{pc:x} is not ours; passing SIGTRAP on")
            nxt = f"vCont;S{sig:02x}" + (f":{tid}" if tid else "")
            continue
        x16 = reg(rem, f, 16, tid)
        set_reg(rem, 32, pc + 4, tid)
        nxt = "c"
        if x16 == 0:
            r = rem.cmd("D")
            log(f"detach -> {r}; total {time.monotonic() - T0:.3f} s")
            return 0 if r == "OK" else 1
        if x16 == 1:
            x0, x1 = reg(rem, f, 0, tid), reg(rem, f, 1, tid)
            log(f"prepare(0x{x0:x}, 0x{x1:x})")
            set_reg(rem, 0, prepare(rem, x0, x1) if x1 else 0, tid)
        else:
            log(f"unknown command x16={x16}; returning 0xE0000069")
            set_reg(rem, 0, 0xE0000069, tid)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("hostport")
    ap.add_argument("pid", type=int)
    ap.add_argument("--timeout", type=float, default=300)
    a = ap.parse_args()
    host, _, port = a.hostport.rpartition(":")
    try:
        sys.exit(run(host or "127.0.0.1", int(port), a.pid, a.timeout))
    except (OSError, RuntimeError, TimeoutError, ValueError) as e:
        log(f"FAIL: {e}")
        sys.exit(1)


if __name__ == "__main__":
    main()
