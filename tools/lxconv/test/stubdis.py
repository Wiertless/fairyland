#!/usr/bin/env python3
"""Prints the last PT_LOAD (lxconv's stub segment) as `vaddr: hexword` lines + llvm-mc disassembly."""
import struct, subprocess, sys

f = open(sys.argv[1], "rb").read()
phoff, = struct.unpack_from("<Q", f, 32)
phnum, = struct.unpack_from("<H", f, 56)
ph = [struct.unpack_from("<IIQQQQQQ", f, phoff + 56 * i) for i in range(phnum)]
_, _, off, vaddr, _, filesz, _, _ = [p for p in ph if p[0] == 1][-1]
skip = (phnum * 56 + 15) & ~15  # the moved program header table opens the segment
words = [struct.unpack_from("<I", f, off + i)[0] for i in range(skip, filesz - filesz % 4, 4)]
for i, w in enumerate(words):
    r = subprocess.run(["llvm-mc", "--disassemble", "-triple=aarch64", "-mattr=+v8.1a"],
                       input=" ".join(f"0x{b:02x}" for b in struct.pack("<I", w)), capture_output=True, text=True)
    ins = [l.strip() for l in r.stdout.split("\n") if l.strip() and not l.strip().startswith(".text")]
    print(f"{vaddr + skip + 4 * i:x}: {w:08x}  {ins[0] if ins else '<invalid>'}")
