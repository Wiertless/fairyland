#!/usr/bin/env python3
"""Self-test for census: builds tiny aarch64 ELFs with known instructions and checks the counts."""
import os, struct, subprocess, sys, tempfile

CODE = [
    0xd4000001,  # svc #0
    0xd4001001,  # svc #0x80
    0xd53bd040,  # mrs x0, tpidr_el0
    0xd51bd041,  # msr tpidr_el0, x1
    0xaa0003f2,  # mov x18, x0        (x18 write)
    0xf9400240,  # ldr x0, [x18]      (x18 read)
    0x8b030041,  # add x1, x2, x3     (nothing)
    0xd4000001,  # data word that looks like svc #0; covered by $d when symbols exist
]
BASE = 0x400000


def elf(with_syms: bool, phys_off=0x1000, vaddr=BASE + 0x1000) -> bytes:
    code = b"".join(struct.pack("<I", w) for w in CODE)
    shstr = b"\0.text\0.symtab\0.strtab\0"
    strtab = b"\0$x\0$d\0"
    sym = lambda name, value: struct.pack("<IBBHQQ", name, 0, 0, 1, value, 0)
    symtab = bytes(24) + sym(1, vaddr) + sym(4, vaddr + 7 * 4)
    blobs = [code, symtab, strtab, shstr] if with_syms else [code, shstr]
    offs, off = [], phys_off
    for b in blobs:
        offs.append(off)
        off += len(b)
    shoff = (off + 7) & ~7
    ph = struct.pack("<IIQQQQQQ", 1, 5, phys_off, vaddr, vaddr, len(code), len(code), 0x10000)
    secs = [bytes(64), struct.pack("<IIQQQQIIQQ", 1, 1, 6, vaddr, offs[0], len(code), 0, 0, 4, 0)]
    if with_syms:
        secs += [struct.pack("<IIQQQQIIQQ", 7, 2, 0, 0, offs[1], len(symtab), 3, 1, 8, 24),
                 struct.pack("<IIQQQQIIQQ", 15, 3, 0, 0, offs[2], len(strtab), 0, 0, 1, 0)]
    secs.append(struct.pack("<IIQQQQIIQQ", 23 if with_syms else 7, 3, 0, 0, offs[-1], len(shstr), 0, 0, 1, 0))
    if not with_syms:
        shstr = b"\0.text\0.shstrtab\0"
        blobs[-1] = shstr
    eh = struct.pack("<16sHHIQQQIHHHHHH", b"\x7fELF\x02\x01\x01" + bytes(9), 2, 183, 1, vaddr, 64, shoff,
                     0, 64, 56, 1, 64, len(secs), len(secs) - 1)
    out = bytearray(eh + ph)
    for o, b in zip(offs, blobs):
        out += bytes(o - len(out)) + b
    out += bytes(shoff - len(out)) + b"".join(secs)
    return bytes(out)


def run(census, data):
    with tempfile.NamedTemporaryFile(delete=False) as f:
        f.write(data)
    try:
        hdr = subprocess.check_output([census, "--header"], text=True).strip().split("\t")
        row = subprocess.check_output([census, f.name], text=True).strip().split("\t")
        return dict(zip(hdr, row))
    finally:
        os.unlink(f.name)


def main():
    census = sys.argv[1] if len(sys.argv) > 1 else "./census"
    r = run(census, elf(True))
    assert r["type"] == "exec" and r["static"] == "1", r
    assert (r["svc0"], r["svc_other"], r["tpidr_mrs"], r["tpidr_msr"]) == ("1", "1", "1", "1"), r
    assert (r["x18"], r["x18_write"], r["mapsyms"], r["textrel"]) == ("2", "1", "1", "0"), r
    assert r["bad_congruence"] == "0" and r["text_bytes"] == str(4 * len(CODE)), r
    r = run(census, elf(False, phys_off=0x1000, vaddr=BASE + 0x2000))  # no $d: data word counted; 16K mismatch
    assert r["svc0"] == "2" and r["mapsyms"] == "0" and r["bad_congruence"] == "1", r
    print("census self-test OK")


if __name__ == "__main__":
    main()
