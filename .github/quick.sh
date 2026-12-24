# What quick.yml runs on the Mac; edit it on your branch (not merged), then: git push -f origin HEAD:q/NAME
sw_vers | tr '\n' ' '; sysctl hw.model hw.ncpu hw.memsize hw.perflevel0.logicalcpu hw.perflevel1.logicalcpu 2>/dev/null | tr '\n' ' '; echo
csrutil status; sudo -n true && echo "sudo works"
# older builds, in the background, for the question what made subshells slower
repo=$PWD; mkdir -p "$w/v"
( for s in c20ca6e48007637e4144779ee13f33e22f09f9b0 dad49d2469349ce3e80038d8707ed97d19efbc7e; do git fetch -q --depth 1 origin $s; done
  git worktree add -q --detach "$w/v/0" c20ca6e48007637e4144779ee13f33e22f09f9b0
  for i in 1 2 3; do git worktree add -q --detach "$w/v/$i" dad49d2469349ce3e80038d8707ed97d19efbc7e; done
  sed -i '' 's/if (nofollow_any < 0) nofollow_probe();/nofollow_any = 0;/' "$w/v/2/runtime/lxk/fs.c"
  sed -i '' 's/^static void mnt_gen_map(void) {/&\
	return;/' "$w/v/3/runtime/lxk/mount.c" ) > "$LOGS/worktrees.txt" 2>&1
for i in 1 2 3; do (cd "$w/v/$i" && git diff | grep '^[+-]'); done
cd "$here"
cc -O2 -o "$w/hc" hostcost.c
cc -O2 -o "$w/hc-foundation" hostcost.c -framework Foundation
cc -O2 -o "$w/hc-metal" hostcost.c -framework Metal -framework Foundation
cc -O2 -o "$w/hc-capstone" hostcost.c -L"$(brew --prefix)/lib" -Wl,-needed-lcapstone
cc -O2 -o "$w/hc-all" hostcost.c -L"$(brew --prefix)/lib" -Wl,-needed-lcapstone -framework Metal -framework Foundation -lresolv
otool -L "$run" | tail -n +2 | cut -c1-90
for k in 1 2; do
for i in /usr/bin/true "/bin/sh -c :" "$w/hc --exit" "$w/hc-foundation --exit" "$w/hc-metal --exit" "$w/hc-capstone --exit" "$w/hc-all --exit"; do "$w/hc" --spawn $i; done
"$w/hc" --spawn "$w/hc" --fail; "$w/hc" --spawn "$run"
done
g 60 /bin/sh -c 'for i in 1 2 3; do /bin/true; done; python3 -c "import ssl, hashlib"; git --version'
mkdir -p "$w/mnt/hc"
"$w/hc" "$w/mnt/hc" $(ls -S "$cache"/*.lxw | sed -n '1p;3p;$p') 2>&1
echo "== idle processes"
( "$run" "$root" "$cache" /bin/sh -c 'for i in 1 2 3 4 5 6 7 8 9 10; do sleep 25 & done; python3 -c "import time; time.sleep(20)" & sleep 20' & ) ; for i in 1 2 3; do sleep 30 & done; sleep 6
ps -axo pid,ppid,rss,vsz,command | grep -E 'lxkrun|sleep' | grep -v grep | cut -c1-150
footprint -p lxkrun 2>&1 | grep -E 'Footprint|footprint' | head -20; footprint -p sleep 2>&1 | grep -E 'ootprint' | head -4
p=$(pgrep -f 'lxkrun --fork-child' | tail -1); vmmap -summary $p 2>&1 | tail -45
pkill -9 -f lxkrun; pkill sleep
echo "== bench, native"
cc -O2 -w -o "$w/bench-mac" guest/bench.c && "$w/bench-mac" sys thr fs ipc mem cmd proc
echo "== bench"
LINES_OUT=300 g 400 /opt/lxtest/bench sys thr fs ipc mem cmd proc
echo "== timing"
export LXK_TIMING=1
LINES_ERR=40 g 60 /bin/sh -c 'export LXK_TIMING=1; i=0; while [ $i -lt 6 ]; do /bin/true; x=$(echo $i); i=$((i+1)); done'
unset LXK_TIMING
echo "== what the tools here can see"
cat > "$w/sys.d" <<'D'
#pragma D option quiet
#pragma D option bufsize=16m
syscall:::entry /execname == "lxkrun"/ { self->t = timestamp; }
syscall:::return /self->t/ { @n[probefunc] = count(); @s[probefunc] = sum((timestamp - self->t) / 1000); self->t = 0; }
END { printf("%-32s %8s %12s\n", "call", "count", "us"); printa("%-32s %@8d %@12d\n", @n, @s); }
D
sudo dtrace -s "$w/sys.d" -c "$run $root $cache /opt/lxtest/bench run true 100 /bin/true" > "$LOGS/dtrace.txt" 2>&1; echo "dtrace rc $?"; sort -k3 -n -r "$LOGS/dtrace.txt" | head -60
which xctrace; (sleep 1; xctrace record --template 'Time Profiler' --all-processes --time-limit 6s --output "$w/t.trace" > "$LOGS/xctrace.txt" 2>&1; echo "xctrace rc $?") &
g 60 /opt/lxtest/bench run true 1000 /bin/true
wait; tail -3 "$LOGS/xctrace.txt"
if [ -d "$w/t.trace" ]; then
  xctrace export --input "$w/t.trace" --toc > "$LOGS/toc.xml" 2>&1; grep -o 'schema="[^"]*"' "$LOGS/toc.xml" | sort | uniq -c | head -40
  xctrace export --input "$w/t.trace" --xpath '/trace-toc/run[@number="1"]/data/table[@schema="time-profile"]' > "$w/tp.xml" 2>&1; ls -la "$w/tp.xml"; head -c 3000 "$w/tp.xml"
  gzip -c "$w/tp.xml" > "$LOGS/tp.xml.gz"
fi
echo "== subshells, builds: 0 before the speed branch, 1 after it, 2 without NOFOLLOW_ANY, 3 without the mapped mount counter, 4 now"
for i in 0 1 2 3; do (cd "$w/v/$i" && make -C runtime/lxk test/lxkrun > "$LOGS/make$i.txt" 2>&1 || echo "build $i failed") & done; wait
mkdir -p "$w/v/4/runtime/lxk/test"; cp "$run" "$w/v/4/runtime/lxk/test/lxkrun"
s='i=0; while [ $i -lt 40 ]; do x=$(echo $i); i=$((i+1)); done'
for round in 0 1 2 3 4 5 6 7 8 9; do for k in 0 1 2 3 4 0; do
  i=$(( (k + round) % 5 )); [ $k = 5 ] && i=0
  limited 60 "$w/v/$i/runtime/lxk/test/lxkrun" "$root" "$w/cache$i" /bin/sh -c "/opt/lxtest/bench run subsh 5 /bin/sh -c '$s'; /opt/lxtest/bench run true 20 /bin/true"
  sed "s/^/v$i /" "$w/out" | tr '\n' ' '; echo "rc $rc"
done; done | tee "$LOGS/subsh.txt"
python3 -I - "$LOGS/subsh.txt" <<'PY'
import re, statistics, sys
v = {}
for l in open(sys.argv[1]):
    for b, n, x in re.findall(r"(v\d) bench (\S+)\s+([\d.]+) ms", l): v.setdefault((n, b), []).append(float(x))
for k in sorted(v): print(k, "median %.1f  min %.1f  max %.1f  n %d" % (statistics.median(v[k]), min(v[k]), max(v[k]), len(v[k])))
PY
cd "$repo"
