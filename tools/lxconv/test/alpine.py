#!/usr/bin/env python3
"""M1 exit test: random Alpine aarch64 binaries, converted, must behave like the originals.

Picks N executables from the S8 census (half of them with x18 sites), installs their packages into a rootfs
with apk.static (run raw under qemu), converts every ELF into a parallel rootfs, then runs each program with
--version (and --help as fallback) twice: original under qemu, converted under lxharness --stomp. Stdout and
exit status must match.

usage (dev toolbox): alpine.py [-n 50] [--seed 1] [--work DIR] [--stomp USEC]
"""
import re
import argparse, csv, json, os, random, resource, shutil, subprocess, sys, urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "../../.."))
LXCONV = os.path.join(ROOT, "tools/lxconv/lxconv")
HARNESS = os.path.join(ROOT, "runtime/harness/lxharness")
CENSUS = os.path.join(ROOT, "tools/census/out")
MIRROR = "https://dl-cdn.alpinelinux.org/alpine/edge"
QEMU = "qemu-aarch64-static"


def pick(n, seed):
    rows = []
    for repo in ("main", "community"):
        p = os.path.join(CENSUS, repo + ".tsv")
        if os.path.exists(p):
            with open(p) as f:
                rows += [r for r in csv.DictReader(f, delimiter="\t")
                         if r["path"].split("/")[-2:-1][0:1] in (["bin"], ["sbin"]) and r["type"] in ("dyn", "exec")
                         and not r["pkg"].startswith(("llvm", "clang"))]  # too big to fetch/convert per run
    rng = random.Random(seed)
    x18 = [r for r in rows if int(r["x18"]) > 0]
    other = [r for r in rows if int(r["x18"]) == 0]
    chosen = rng.sample(x18, n // 2) + rng.sample(other, n - n // 2)
    return sorted(chosen, key=lambda r: r["path"])


def apk_static(work):
    dst = os.path.join(work, "apk.static")
    if os.path.exists(dst):
        return dst
    idx = urllib.request.urlopen(f"{MIRROR}/main/aarch64/APKINDEX.tar.gz", timeout=60).read()
    import io, tarfile
    text = tarfile.open(fileobj=io.BytesIO(idx)).extractfile("APKINDEX").read().decode()
    ver = next(b.split("\nV:")[1].split("\n")[0] for b in text.split("\n\n") if "\nP:apk-tools-static\n" in "\n" + b + "\n")
    data = urllib.request.urlopen(f"{MIRROR}/main/aarch64/apk-tools-static-{ver}.apk", timeout=60).read()
    tmp = os.path.join(work, "apkx")
    os.makedirs(tmp, exist_ok=True)
    subprocess.run(["tar", "xz", "-C", tmp], input=data, check=True, stderr=subprocess.DEVNULL)
    shutil.copy(os.path.join(tmp, "sbin/apk.static"), dst)
    return dst


def is_elf(p):
    """aarch64 ET_EXEC/ET_DYN only (skips .o files and other architectures' objects)."""
    try:
        with open(p, "rb") as f:
            h = f.read(20)
        return len(h) == 20 and h[:4] == b"\x7fELF" and h[16] in (2, 3) and h[18] == 183
    except OSError:
        return False


# Headless: no display/session bus, so GUI programs cannot open windows on the developer's desktop.
HEADLESS = {k: v for k, v in os.environ.items()
            if k not in ("DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY", "DBUS_SESSION_BUS_ADDRESS", "XDG_RUNTIME_DIR")}


def run(cmd, cwd):
    try:
        r = subprocess.run(cmd, cwd=cwd, stdin=subprocess.DEVNULL, capture_output=True, timeout=30, env=HEADLESS,
                           preexec_fn=lambda: resource.setrlimit(resource.RLIMIT_CORE, (0, 0)))
        return r.returncode, r.stdout, r.stderr
    except subprocess.TimeoutExpired:
        return "timeout", b"", b""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-n", type=int, default=50)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--work", default=os.path.join(os.environ.get("TMPDIR", "/tmp"), "lx-alpine"))
    ap.add_argument("--stomp", default="50")
    ap.add_argument("--reuse", action="store_true", help="keep the installed rootfs from the last run (same -n/--seed)")
    a = ap.parse_args()
    os.makedirs(a.work, exist_ok=True)
    raw, lx = os.path.join(a.work, "root"), os.path.join(a.work, "lxroot")
    sel = os.path.join(a.work, "chosen.json")  # the census grows while it runs: keep the pick with the rootfs
    reuse = a.reuse and os.path.isdir(raw) and os.path.exists(sel)
    if reuse:
        with open(sel) as f:
            chosen = json.load(f)
    else:
        chosen = pick(a.n, a.seed)
    pkgs = sorted({r["pkg"] for r in chosen} | {"busybox"})
    shutil.rmtree(lx, ignore_errors=True)
    if not reuse:
        shutil.rmtree(raw, ignore_errors=True)
        apk = apk_static(a.work)
        base = [QEMU, apk, "--root", raw, "--arch", "aarch64", "--allow-untrusted", "--no-scripts", "--usermode",
                "--no-cache", "-X", f"{MIRROR}/main", "-X", f"{MIRROR}/community"]
        subprocess.run(base + ["--initdb", "add", "--quiet", "busybox"], check=True)
        if subprocess.run(base + ["add", "--quiet"] + pkgs).returncode:
            # Conflicting picks (e.g. nmh vs mmh): add one by one, drop what does not install.
            bad = {p for p in pkgs if subprocess.run(base + ["add", "--quiet", p], capture_output=True).returncode}
            print(f"skipped (conflicts): {sorted(bad)}")
            chosen = [r for r in chosen if r["pkg"] not in bad]
        with open(sel, "w") as f:
            json.dump(chosen, f)
    shutil.copytree(raw, lx, symlinks=True)
    # Census counts per path: under qemu a missed svc still works (qemu runs it as a Linux syscall) and a missed
    # x18 site may go unnoticed, so the differential run cannot catch a skipped rewrite. Cross-check instead.
    census = {}
    for repo in ("main", "community"):
        cp = os.path.join(CENSUS, repo + ".tsv")
        if os.path.exists(cp):
            with open(cp) as f:
                for row in csv.DictReader(f, delimiter="\t"):
                    census.setdefault(row["path"], []).append(row)  # several packages can ship one path
    nconv = fails = misses = 0
    for dp, _, fs in os.walk(lx):
        for f in fs:
            p = os.path.join(dp, f)
            if os.path.islink(p) or not is_elf(p):
                continue
            r = subprocess.run([LXCONV, p, p + ".lx"], capture_output=True, text=True)
            if r.returncode:
                print(f"CONVFAIL {os.path.relpath(p, lx)}: {r.stderr.strip()[:300]}")
                fails += 1
                continue
            st = dict(re.findall(r"(svc|mrs tp|msr tp|x18) (\d+)", r.stdout + r.stderr))
            ren = re.search(r"x18 renamed (\d+)", r.stdout + r.stderr)  # renamed sites are not stubs
            if ren:
                st["x18"] = str(int(st.get("x18", 0)) + int(ren.group(1)))
            c = census.get(os.path.relpath(p, lx))
            if c and st:
                for key, col in (("svc", "svc0"), ("x18", "x18"), ("mrs tp", "tpidr_mrs")):
                    want = min(int(row[col]) for row in c)
                    if want > 0 and int(st.get(key, 0)) == 0:
                        print(f"MISS {os.path.relpath(p, lx)}: census {col}={want}, lxconv {key}=0")
                        misses += 1
            os.chmod(p + ".lx", os.stat(p).st_mode)
            os.replace(p + ".lx", p)
            nconv += 1
    print(f"converted {nconv} ELF files ({fails} failed, {misses} census mismatches), packages: {len(pkgs)}")
    ok = 0
    for r in chosen:
        prog = "./" + r["path"]
        res = None
        for flag in ("--version", "--help"):
            want = run([QEMU, "-L", raw, prog, flag], raw)
            got = run([QEMU, "-L", lx, HARNESS, f"--stomp={a.stomp}", prog, flag], lx)
            if want[0] == 0 or flag == "--help":
                break
        got = (got[0], got[1].replace(lx.encode(), raw.encode()), got[2])  # e.g. /proc/self/exe paths
        # the harness reports its stomp count on stderr; only stdout + status are compared
        same = want[:2] == got[:2]
        ok += same
        tag = "PASS" if same else "FAIL"
        print(f"{tag} {r['pkg']:<24} {r['path']:<40} x18={r['x18']:<5} {flag} rc={want[0]}/{got[0]} "
              f"out={len(want[1])}B")
        if not same:
            print("   want:", want[1][:200], want[2][-200:])
            print("   got: ", got[1][:200], got[2][-300:])
    print(f"{ok}/{len(chosen)} match")
    return 0 if ok == len(chosen) and not fails and not misses else 1


if __name__ == "__main__":
    sys.exit(main())
