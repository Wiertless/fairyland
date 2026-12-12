#!/usr/bin/env python3
"""S8 census driver: stream Alpine aarch64 packages, run ./census on every ELF inside, summarize.

  census.py scan [--branch edge] [--repos main community] [-j 16] [--limit N]   -> out/<repo>.tsv
  census.py summary                                                              -> markdown on stdout

Packages are downloaded one at a time per worker, scanned and deleted; nothing is kept.
Re-running `scan` resumes: packages already listed in out/<repo>.done are skipped.
"""
import argparse, collections, io, os, re, shutil, subprocess, sys, tarfile, tempfile, urllib.request
from multiprocessing import Pool

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "out")
CENSUS = os.path.join(HERE, "census")
MIRROR = "https://dl-cdn.alpinelinux.org/alpine"
# Packages that hold no aarch64 code worth scanning (docs, translations, split debug info, firmware blobs, fonts).
SKIP = re.compile(r"-(doc|lang|dbg|pyc)$|^linux-firmware|-firmware$|^font-|^texmf-dist")
SPAN_LIMIT = 128 << 20


def index(branch, repo):
    url = f"{MIRROR}/{branch}/{repo}/aarch64/APKINDEX.tar.gz"
    with urllib.request.urlopen(url, timeout=60) as r:
        t = tarfile.open(fileobj=io.BytesIO(r.read()))
    text = t.extractfile("APKINDEX").read().decode()
    for block in text.split("\n\n"):
        f = dict(l.split(":", 1) for l in block.splitlines() if len(l) > 2 and l[1] == ":")
        if "P" in f and f.get("A") != "noarch" and not SKIP.search(f["P"]):
            yield f["P"], f["V"]


def scan_pkg(job):
    branch, repo, name, ver = job
    url = f"{MIRROR}/{branch}/{repo}/aarch64/{name}-{ver}.apk"
    with tempfile.TemporaryDirectory(dir=os.path.join(OUT, "tmp")) as tmp:
        apk = os.path.join(tmp, "pkg.apk")
        try:
            with urllib.request.urlopen(url, timeout=60) as r, open(apk, "wb") as f:
                shutil.copyfileobj(r, f, 1 << 20)
        except Exception as e:
            return job, None, f"download: {e}"
        paths = []
        try:
            with tarfile.open(apk, "r:gz", ignore_zeros=True) as t:
                for i, m in enumerate(t):
                    if not m.isreg() or m.size < 64:
                        continue
                    src = t.extractfile(m)
                    if src.read(4) != b"\x7fELF":
                        continue
                    p = os.path.join(tmp, str(i))
                    with open(p, "wb") as f:
                        f.write(b"\x7fELF")
                        shutil.copyfileobj(src, f, 1 << 20)
                    paths.append((p, m.name))
        except Exception as e:
            return job, None, f"extract: {e}"
        if not paths:
            return job, [], None
        res = subprocess.run([CENSUS] + [p for p, _ in paths], capture_output=True, text=True)
        names = dict(paths)
        rows = []
        for line in res.stdout.splitlines():
            cols = line.split("\t")
            cols[0] = names[cols[0]]
            rows.append("\t".join([repo, name] + cols))
        return job, rows, res.stderr.strip() or None


def cmd_scan(a):
    os.makedirs(os.path.join(OUT, "tmp"), exist_ok=True)
    hdr = "repo\tpkg\t" + subprocess.check_output([CENSUS, "--header"], text=True)
    jobs = []
    for repo in a.repos:
        tsv, done = os.path.join(OUT, f"{repo}.tsv"), os.path.join(OUT, f"{repo}.done")
        if not os.path.exists(tsv):
            open(tsv, "w").write(hdr)
        seen = set(open(done).read().split()) if os.path.exists(done) else set()
        todo = [(a.branch, repo, n, v) for n, v in index(a.branch, repo) if n not in seen]
        jobs += todo[: a.limit] if a.limit else todo
    print(f"{len(jobs)} packages to scan", file=sys.stderr)
    with Pool(a.jobs) as pool:
        for k, (job, rows, err) in enumerate(pool.imap_unordered(scan_pkg, jobs), 1):
            _, repo, name, _ = job
            if err:
                print(f"[{name}] {err}", file=sys.stderr)
            if rows is None:
                continue  # retry on next run
            with open(os.path.join(OUT, f"{repo}.tsv"), "a") as f:
                f.writelines(r + "\n" for r in rows)
            with open(os.path.join(OUT, f"{repo}.done"), "a") as f:
                f.write(name + "\n")
            if k % 200 == 0:
                print(f"{k}/{len(jobs)}", file=sys.stderr)


def cmd_summary(a):
    rows = []
    for fn in sorted(os.listdir(OUT)):
        if fn.endswith(".tsv"):
            with open(os.path.join(OUT, fn)) as f:
                hdr = f.readline().rstrip("\n").split("\t")
                rows += [dict(zip(hdr, l.rstrip("\n").split("\t"))) for l in f]
    n = len(rows)
    if not n:
        sys.exit("no rows; run `scan` first")
    I = lambda r, k: int(r[k])
    tot = lambda k: sum(I(r, k) for r in rows)
    has = lambda k: sum(1 for r in rows if I(r, k) > 0)
    pct = lambda x: f"{x} ({100 * x / n:.1f}%)"
    pkgs = {r["pkg"] for r in rows}
    x18_pkg = collections.Counter()
    mnem = collections.Counter()
    for r in rows:
        x18_pkg[r["pkg"]] += I(r, "x18")
        for kv in filter(None, r["x18_mnem"].split(",")):
            k, v = kv.rsplit(":", 1)
            mnem[k] += int(v)
    big = sorted((I(r, "exec_span"), r["pkg"], r["path"]) for r in rows if I(r, "exec_span") > SPAN_LIMIT)
    print(f"ELF files (ET_EXEC/ET_DYN, aarch64): {n} in {len(pkgs)} packages; "
          f"code scanned {tot('text_bytes') / 2**30:.2f} GiB; static: {sum(r['static'] == '1' for r in rows)}\n")
    print("| Metric | Total | Files affected |\n|---|---|---|")
    print(f"| `svc #0` sites | {tot('svc0')} | {pct(has('svc0'))} |")
    print(f"| `svc #imm!=0` sites | {tot('svc_other')} | {pct(has('svc_other'))} |")
    print(f"| x18-using instructions (read or write) | {tot('x18')} | {pct(has('x18'))} |")
    print(f"| ...of which write x18 | {tot('x18_write')} | {pct(has('x18_write'))} |")
    print(f"| `mrs Xn, tpidr_el0` | {tot('tpidr_mrs')} | {pct(has('tpidr_mrs'))} |")
    print(f"| `msr tpidr_el0, Xn` | {tot('tpidr_msr')} | {pct(has('tpidr_msr'))} |")
    print(f"| No mapping symbols ($x/$d) | | {pct(sum(r['mapsyms'] == '0' for r in rows))} |")
    print(f"| PT_LOADs with offset !== vaddr (mod 16 KiB) | {tot('bad_congruence')} | {pct(has('bad_congruence'))} |")
    print(f"| min PT_LOAD p_align < 16 KiB | | {pct(sum(I(r, 'min_align') < 16384 for r in rows))} |")
    print(f"| TEXTREL | | {pct(has('textrel'))} |")
    print(f"| Exec-to-image-end span > 128 MiB | | {pct(len(big))} |")
    print("\nTop packages by x18 instructions: " +
          ", ".join(f"{p} {c}" for p, c in x18_pkg.most_common(15) if c))
    print("\nTop x18 mnemonics: " + ", ".join(f"{m} {c}" for m, c in mnem.most_common(20)))
    if big:
        print("\nSpan > 128 MiB: " + ", ".join(f"{p}:{path} ({s >> 20} MiB)" for s, p, path in big[-20:]))


def main():
    p = argparse.ArgumentParser()
    sub = p.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("scan")
    s.add_argument("--branch", default="edge")
    s.add_argument("--repos", nargs="+", default=["main", "community"])
    s.add_argument("-j", "--jobs", type=int, default=16)
    s.add_argument("--limit", type=int, default=0, help="max packages per repo (0 = all)")
    sub.add_parser("summary")
    a = p.parse_args()
    {"scan": cmd_scan, "summary": cmd_summary}[a.cmd](a)


if __name__ == "__main__":
    main()
