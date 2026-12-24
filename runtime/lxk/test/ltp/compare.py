#!/usr/bin/env python3
# Compares an lxk run of ltp.sh with one on a real Linux. Usage: compare.py REFERENCE/results OUT
# What passes there and not here is a difference, printed by syscall with the test's own words; those in ltp/known are only
# named, by reason. Tests that skip or fail there do not count. Fails only if a test in ltp/expected (known to be as Linux)
# no longer is.
import fnmatch
import os
import re
import sys


def load(path):
    out = {}
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            p = line.rstrip("\n").split("\t")
            if len(p) >= 7:
                out[p[0]] = {"st": p[1], "n": [int(x) for x in p[2:6]], "secs": float(p[6]), "why": p[7] if len(p) > 7 else ""}
    return out


def lines(path):
    with open(path, encoding="utf-8") as f:
        return [l.strip() for l in f if l.strip() and not l.startswith("#")]


def known_list(path):
    """[(patterns, reason)]: the comment lines above a group are its reason."""
    out, why, body = [], [], False
    with open(path, encoding="utf-8") as f:
        for l in f:
            if l.startswith("#"):
                if body:
                    why, body = [], False
                why.append(l[1:].strip())
            elif l.strip():
                out.append((l.split(), " ".join(why)))
                body = True
    return out


def lxk_notes(out):
    """What lxk itself said during each test: faults, missing syscalls."""
    notes, test = {}, None
    d = os.path.join(out, "lxk")
    for name in sorted(os.listdir(d)) if os.path.isdir(d) else []:
        with open(os.path.join(d, name), encoding="utf-8", errors="replace") as f:
            for l in f:
                if l.startswith("== "):
                    test = l[3:].strip()
                    continue
                m = re.search(r"(BUG: .*|(?:lxk|guest) fault: signal \d+ at \S+|\S+\(\d+\)\([^)]*\) = -38 \(unimplemented\)|fork failed: -\d+|"
                              r"mapping failed|a thread did not end)", l)
                if m and test:
                    s = re.sub(r"\(0x[^)]*\) = -38 ", " ", m.group(1))
                    if s not in notes.setdefault(test, []):
                        notes[test].append(s)
    return notes


def main(ref_path, out):
    here = os.path.dirname(os.path.abspath(__file__))
    ref, got = load(ref_path), load(os.path.join(out, "results"))
    group = dict(l.split()[:2] for l in lines(os.path.join(out, "groups")))
    names, notes, known = lines(os.path.join(out, "names")), lxk_notes(out), known_list(os.path.join(here, "known"))
    stays, better = {}, []
    same, diff, less = [], {}, []
    count = {}  # LTP's own, POSIX: run, as Linux, hang, do not count, not run, known
    for t in names:
        r, g = ref.get(t), got.get(t)
        c = count.setdefault(group.get(t, "").startswith("posix:") and "POSIX" or "LTP", [0] * 6)
        why = next((w for pats, w in known if any(fnmatch.fnmatchcase(t, p) for p in pats)), None)
        if not r or r["st"] != "0":
            c[3] += 1
            continue
        if not g:
            c[4] += 1
            continue
        c[0] += 1
        if g["st"] == "0":
            same.append(t)
            c[1] += 1
            if why is not None:
                better.append(t)
            if g["n"][3] > r["n"][3]:
                less.append("%s (%d checks, Linux %d)" % (t, g["n"][0], r["n"][0]))
            continue
        if why is not None:
            c[5] += 1
            stays.setdefault(why, []).append(t)
            continue
        c[2] += g["st"] in ("hang", "dead")
        diff.setdefault(group.get(t, "?"), []).append(t)
    for s in sorted(diff):
        print("== %s" % s)
        for t in diff[s]:
            g = got[t]
            st = {"1": "fail", "2": "broken", "4": "unsupp.", "32": "skipped", "hang": "HANG", "dead": "DEAD"}.get(g["st"], g["st"])
            print("  %-20s %-7s %d/%d  %s" % (t, st, g["n"][0], ref[t]["n"][0], g["why"][:330]))
            for x in notes.get(t, [])[:2]:
                print("  %-20s   lxk: %s" % ("", x[:200]))
    with open(os.path.join(out, "as-linux"), "w", encoding="utf-8") as f:
        f.writelines(t + "\n" for t in same)
    bugs = ["  %s: %s" % (t, x) for t in names for x in notes.get(t, []) if x.startswith("BUG")]
    if bugs:
        print("== locks left behind (lxk.h LX_LOCKCHECK)\n" + "\n".join(bugs))
    if stays:
        print("== known differences")
        for w, ts in stays.items():
            print("  %s: %s" % (w, " ".join(ts)))
    if better:
        print("== in ltp/known, but as Linux now: " + " ".join(better))
    if less:
        print("== as Linux, but some checks are skipped here\n  " + ", ".join(less))
    slow = sorted(got.items(), key=lambda x: -x[1]["secs"])[:12]
    print("== slowest\n  " + ", ".join("%s %.0fs" % (t, g["secs"]) for t, g in slow))
    for k, (run, as_linux, hang, moot, missing, stay) in count.items():
        print("%s: %d run, %d as Linux, %d different, %d hang, %d known (%d more do not count: Linux skips or fails them; %d not run)"
              % (k, run, as_linux, run - as_linux - hang - stay, hang, stay, moot, missing))
    ok = set(same)
    lost = [t for t in " ".join(lines(os.path.join(here, "expected"))).split() if t in names and t not in ok and ref.get(t, {}).get("st") == "0"]
    if lost:
        print("FAIL: no longer as Linux: " + " ".join(lost))
    return 1 if lost else 0


if __name__ == "__main__":
    sys.exit(main(*sys.argv[1:]))
