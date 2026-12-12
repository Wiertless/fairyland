#!/usr/bin/env python3
"""Checks a strategy-A' wrapped file: ELF intact at 16K, CodeDirectory page hashes, codeLimit = sig offset.
Writes cd.bin and cms.der into OUTDIR for `openssl cms -verify`. usage: csverify.py WRAPPED ORIG_ELF OUTDIR"""
import hashlib, struct, sys

w, elf, out = open(sys.argv[1], "rb").read(), open(sys.argv[2], "rb").read(), sys.argv[3]
assert struct.unpack_from("<I", w)[0] == 0xFEEDFACF, "not Mach-O"
assert w[0x4000:0x4000 + len(elf)] == elf, "ELF not intact at 16K"
ncmds, off, sig = struct.unpack_from("<I", w, 16)[0], 32, None
for _ in range(ncmds):
    cmd, sz = struct.unpack_from("<II", w, off)
    if cmd == 0x1D:
        sig = struct.unpack_from("<II", w, off + 8)
    off += sz
assert sig, "no LC_CODE_SIGNATURE"
sb = w[sig[0]:sig[0] + sig[1]]
magic, _, n = struct.unpack_from(">III", sb)
assert magic == 0xFADE0CC0
blobs = {t: o for t, o in (struct.unpack_from(">II", sb, 12 + 8 * i) for i in range(n))}
cdo = blobs[0]
cdlen = struct.unpack_from(">I", sb, cdo + 4)[0]
cd = sb[cdo:cdo + cdlen]
hoff, _, nspecial, nslots, limit = struct.unpack_from(">IIIII", cd, 16)
assert limit == sig[0], "codeLimit != signature offset"
for i in range(nslots):
    page = w[i * 4096:min((i + 1) * 4096, limit)]
    assert cd[hoff + 32 * i:hoff + 32 * i + 32] == hashlib.sha256(page).digest(), f"page {i} hash"
cms = sb[blobs[0x10000]:]
cmslen = struct.unpack_from(">I", cms, 4)[0]
open(f"{out}/cd.bin", "wb").write(cd)
open(f"{out}/cms.der", "wb").write(cms[8:cmslen])
