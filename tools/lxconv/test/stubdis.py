#!/usr/bin/env python3
"""Golden listing of an lxconv output: every executable PT_LOAD as `vaddr: word  disassembly` (llvm-mc).
The last PT_LOAD is lxconv's stub segment (opens with the moved program headers, skipped).
Comparisons use only `vaddr: word`; the text is for humans and differs between LLVM versions."""
import struct, subprocess, sys

f = open(sys.argv[1], "rb").read()
phoff, = struct.unpack_from("<Q", f, 32)
phnum, = struct.unpack_from("<H", f, 56)
ph = [struct.unpack_from("<IIQQQQQQ", f, phoff + 56 * i) for i in range(phnum)]
loads = [p for p in ph if p[0] == 1 and p[1] & 1]
for k, (_, _, off, vaddr, _, filesz, _, _) in enumerate(loads):
    stub = k == len(loads) - 1
    skip = (phnum * 56 + 15) & ~15 if stub else 0
    print("stub segment:" if stub else f"segment {vaddr:x}:")
    words = [struct.unpack_from("<I", f, off + i)[0] for i in range(skip, filesz - filesz % 4, 4)]
    hexs = "\n".join(" ".join(f"0x{b:02x}" for b in struct.pack("<I", w)) for w in words)
    r = subprocess.run(["llvm-mc", "--disassemble", "-triple=aarch64", "-mattr=+v8.1a,+sve"], input=hexs,
                       capture_output=True, text=True)
    ins = [l.strip() for l in r.stdout.split("\n") if l.strip() and not l.strip().startswith(".text")]
    # llvm-mc drops invalid words (with a warning); only trust the text when counts line up
    for i, w in enumerate(words):
        t = ins[i] if len(ins) == len(words) else ""
        print(f"{vaddr + skip + 4 * i:x}: {w:08x}  {t}")
