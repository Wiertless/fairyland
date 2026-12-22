#!/usr/bin/env python3
# Tars a rootfs with the guest's owners and modes, which the build user's copy of it cannot hold.
# Usage: mktar.py ROOT OUT.tar BASE.tar.gz [MANIFEST]
# Owners and modes: MANIFEST ("uid gid octal-mode ./path" lines, stat'ed in the container that installed packages),
# else the BASE archive (the minirootfs). Anything in neither is fairyland's own: root:root with its host mode.
import os
import sys
import tarfile


def rel(name):
    return os.path.normpath(name).lstrip("/")


def main(root, out, base, manifest=None):
    meta = {}
    if manifest:
        with open(manifest, encoding="utf-8", errors="surrogateescape") as f:
            for line in f.read().split("\n"):
                if line:
                    uid, gid, mode, name = line.split(" ", 3)
                    meta[rel(name)] = (int(uid), int(gid), int(mode, 8))
    else:
        with tarfile.open(base) as t:
            for m in t:
                meta[rel(m.name)] = (m.uid, m.gid, m.mode & 0o7777)
    meta.setdefault(".", (0, 0, 0o755))

    def fix(info):
        if not (info.isreg() or info.isdir() or info.issym() or info.islnk()):
            return None  # sockets, FIFOs, devices
        info.uid, info.gid, mode = meta.get(rel(info.name), (0, 0, info.mode))
        info.uname = info.gname = ""
        if not info.issym():
            info.mode = mode
        return info

    with tarfile.open(out, "w", format=tarfile.GNU_FORMAT) as t:
        t.add(root, arcname=".", filter=fix)  # sorted, hard links as such


if __name__ == "__main__":
    main(*sys.argv[1:])
