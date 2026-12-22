#!/bin/sh
# Benchmarks of two lxkrun builds, run alternately on one machine so that they compare: sh speed.sh ROOT.tar BASE NEW
# (lxkrun binaries). Prints each run's "bench" lines, the medians, and the median phases of process creation.
set -u
tar=${1:?usage: speed.sh ROOT.tar BASE NEW}; base=$2; new=$3
w=$(mktemp -d)
fail=0
limited() {  # limited CMD...: its process group is killed after 300 s
  perl -e '$p = fork; if (!$p) { setpgrp(0, 0); exec @ARGV; exit 127 }
    $SIG{ALRM} = sub { kill "KILL", -$p; waitpid($p, 0); exit 124 };
    alarm 300; waitpid($p, 0); exit($? & 127 ? 128 + ($? & 127) : $? >> 8)' "$@" >"$w/out" 2>"$w/err"
  rc=$?; [ $rc = 0 ] || { echo "FAILED ($rc): $*"; tail -20 "$w/err"; fail=1; }
  pkill -9 -f lxkrun 2>/dev/null
}
for b in base new; do
  eval "bin=\$$b"
  mkdir "$w/$b"; "$bin" --untar "$tar" "$w/$b" || exit 1
  limited "$bin" "$w/$b" "$w/$b.cache" /bin/sh -c '/opt/lxtest/bench cmd'  # sign the wrappers, make the files
done
for rep in 1 2 3 4 5 6; do
  # who goes first alternates: the second of a pair was seen to be slower
  if [ $((rep % 2)) = 1 ]; then order="base new"; else order="new base"; fi
  for b in $order; do
    eval "bin=\$$b"
    limited "$bin" "$w/$b" "$w/$b.cache" /opt/lxtest/bench sys fs ipc cmd proc
    grep '^bench ' "$w/out" | sed "s/^/$b /" | tee -a "$w/all"
  done
done
echo "== medians (base, new)"
python3 -I - "$w/all" <<'PY'
import statistics, sys
v, order = {}, []
for line in open(sys.argv[1]):
    b, _, *name, value, unit = line.split()  # names may hold spaces
    name = " ".join(name)
    if (name, unit) not in order:
        order.append((name, unit))
    v.setdefault((b, name, unit), []).append(float(value))
for name, unit in order:
    row = [statistics.median(v.get((b, name, unit), [float("nan")])) for b in ("base", "new")]
    print(f"{name:22} {row[0]:10.2f} {row[1]:10.2f} {unit}")
PY
echo "== phases of process creation (new, medians)"
limited "$new" "$w/new" "$w/new.cache" /bin/sh -c 'export LXK_TIMING=1; /opt/lxtest/bench proc; [ -x /usr/bin/python3 ] && python3 -c pass'
python3 -I - "$w/err" <<'PY'
import re, statistics, sys
groups = {}
for line in open(sys.argv[1], errors="replace"):
    if not line.startswith("[lxk t]"):
        continue
    line = re.sub(r"(child|parent of) \d+", r"\1 N", line.strip())
    nums = [int(x) for x in re.findall(r"(?<![\w.])\d+(?= (?:us|KiB))|(?<=\()\d+(?= KiB)", line)]
    key = re.sub(r"\d+(?= (?:us|KiB))", "#", line)
    groups.setdefault(key, []).append(nums)
for key, rows in groups.items():
    med = iter(int(statistics.median(c)) for c in zip(*rows))
    print(f"{len(rows):3}x " + re.sub("#", lambda m: str(next(med)), key))
PY
rm -rf "$w"
exit $fail
