# What quick.yml runs on the Mac; edit it on your branch (not merged), then: git push -f origin HEAD:q/NAME
sw_vers | tr '\n' ' '; sysctl hw.model hw.ncpu hw.memsize | tr '\n' ' '; echo
sudo mdutil -a -i off > "$LOGS/mdutil.txt" 2>&1; touch "$w/mnt/.metadata_never_index"  # Spotlight took most of the machine
repo=$PWD; mkdir -p "$w/v/1/runtime/lxk/test"
( git fetch -q --depth 1 origin $(cat .github/old) && git worktree add -q --detach "$w/v/0" $(cat .github/old) ) > "$LOGS/worktrees.txt" 2>&1
cp "$run" "$w/v/1/runtime/lxk/test/lxkrun"
(cd "$w/v/0" && make -C runtime/lxk test/lxkrun > "$LOGS/make0.txt" 2>&1 || echo "build of the old one failed")
cc -O2 -w -o "$w/bench-mac" "$here/guest/bench.c"
cd "$here"
echo "== idle host processes"
( "$run" "$root" "$cache" /bin/sh -c 'for i in 1 2 3 4 5 6 7 8 9 10 11 12; do sleep 1 & done; wait; sleep 14' & ); sleep 6
ps -axo pid,rss,command | grep '[l]xkrun' | cut -c1-90; footprint -p lxkrun 2>&1 | grep -E 'Footprint:' | head -20; pkill -9 -f lxkrun
cd "$repo"
compare() {  # ROUNDS GROUP...
  n=$1; shift; f=$LOGS/$1.txt
  for round in $(seq $n); do for k in 0 1; do
    i=$(( (k + round) % 2 ))
    limited 300 "$w/v/$i/runtime/lxk/test/lxkrun" "$root" "$w/cache$i" /opt/lxtest/bench "$@"
    sed "s/^/v$i /" "$w/out"; echo "rc $rc"
  done; "$w/bench-mac" "$@" | sed 's/^/mac /'; done > "$f" 2>&1
  python3 -I - "$f" <<'PY'
import re, statistics, sys
v = {}
for l in open(sys.argv[1]):
    m = re.match(r"(\w+) bench (\S+)\s+([\d.]+) (\S+)", l)
    if m: v.setdefault((m[2], m[4]), {}).setdefault(m[1], []).append(float(m[3]))
for k in v: print("%-18s %-5s" % k + "  ".join("%s %9.2f (%.2f-%.2f)" % (b, statistics.median(x), min(x), max(x)) for b, x in sorted(v[k].items())))
PY
  grep -h '^rc [^0]' "$f" | sort | uniq -c
}
echo "== old (v0) and new (v1)"
compare 6 proc cmd
compare 3 sys thr fs ipc mem
