# What quick.yml runs on the Mac; edit it on your branch (not merged), then: git push -f origin HEAD:q/NAME
sw_vers | tr '\n' ' '; sysctl hw.model hw.ncpu hw.memsize | tr '\n' ' '; echo
sudo mdutil -a -i off > "$LOGS/mdutil.txt" 2>&1; touch "$w/mnt/.metadata_never_index"  # Spotlight took most of the machine
repo=$PWD; mkdir -p "$w/v/1/runtime/lxk/test"
( git fetch -q --depth 1 origin $(cat .github/old) && git worktree add -q --detach "$w/v/0" $(cat .github/old) ) > "$LOGS/worktrees.txt" 2>&1
cp "$run" "$w/v/1/runtime/lxk/test/lxkrun"
cd "$here"
cc -O2 -Wall -o "$w/fc" forkcost.c && codesign -s - -f "$w/fc" 2>/dev/null; echo "== forkcost"; limited 120 "$w/fc"; cat "$w/out" "$w/err"
echo "== sanity"
for i in 1 2 3 4; do LINES_ERR=30 g 20 /bin/true; done
LINES_ERR=60 g 30 /usr/bin/env LXK_TIMING=1 /bin/sh -c 'i=0; while [ $i -lt 6 ]; do /bin/true; x=$(echo $i); i=$((i+1)); done; echo ok $x'
LINES_ERR=30 g 30 /bin/sh -c 'ls / | sort | tail -3 | tr "\n" " "; (exit 7); echo $?; sh -c "kill -9 \$\$"; echo $?; sleep 1 & wait; echo waited'
echo "== guest tests"
( cd "$repo" && sh runtime/lxk/test/run.sh "$tar" ) > "$LOGS/run.txt" 2>&1; echo "run.sh rc $?"; grep -c '^PASS' "$LOGS/run.txt"; grep -A12 -E '^(FAIL|TIMEOUT)' "$LOGS/run.txt" | cut -c1-300 | head -150
cc -O2 -w -o "$w/bench-mac" "$here/guest/bench.c"
(cd "$w/v/0" && make -C runtime/lxk test/lxkrun > "$LOGS/make0.txt" 2>&1 || echo "build of the old one failed")
echo "== old (v0) and new (v1)"
for round in 1 2 3 4; do for k in 0 1; do
  i=$(( (k + round) % 2 ))
  limited 200 "$w/v/$i/runtime/lxk/test/lxkrun" "$root" "$w/cache$i" /opt/lxtest/bench proc cmd
  sed "s/^/v$i /" "$w/out"; echo "rc $rc"; tail -3 "$w/err" | sed "s/^/! v$i /"
done; "$w/bench-mac" proc cmd | sed 's/^/mac /'; done > "$LOGS/proc.txt" 2>&1
python3 -I - "$LOGS/proc.txt" <<'PY'
import re, statistics, sys
v = {}
for l in open(sys.argv[1]):
    m = re.match(r"(\w+) bench (\S+)\s+([\d.]+) (\S+)", l)
    if m: v.setdefault((m[2], m[4]), {}).setdefault(m[1], []).append(float(m[3]))
for k in v: print("%-22s %-6s" % k + "  ".join("%s %9.2f (%.2f-%.2f)" % (b, statistics.median(x), min(x), max(x)) for b, x in sorted(v[k].items())))
PY
grep -h '^rc [^0]' "$LOGS/proc.txt" | sort | uniq -c
cd "$repo"
