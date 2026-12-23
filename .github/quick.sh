# What quick.yml runs on the Mac; edit it on your branch (not merged), then: git push -f origin HEAD:q/NAME
sw_vers; sysctl hw.model hw.ncpu hw.memsize hw.perflevel0.logicalcpu hw.perflevel1.logicalcpu kern.osversion net.local 2>/dev/null
csrutil status; sudo -n true && echo "sudo works"
cd "$here"
cc -O2 -o "$w/hc" hostcost.c
cc -O2 -o "$w/hc-foundation" hostcost.c -framework Foundation
cc -O2 -o "$w/hc-metal" hostcost.c -framework Metal -framework Foundation
cc -O2 -o "$w/hc-capstone" hostcost.c -L"$(brew --prefix)/lib" -lcapstone -Wl,-needed-lcapstone
cc -O2 -o "$w/hc-all" hostcost.c -L"$(brew --prefix)/lib" -lcapstone -framework Metal -framework Foundation -lresolv
otool -L "$w/hc-all" "$run"
for k in 1 2; do
for i in /usr/bin/true "/bin/sh -c :" "$w/hc --exit" "$w/hc-foundation --exit" "$w/hc-metal --exit" "$w/hc-capstone --exit" "$w/hc-all --exit" "$run"; do "$w/hc" --spawn $i; done
done
g 30 /bin/sh -c 'for i in 1 2 3; do /bin/true; done; python3 -c "import ssl, hashlib"; git --version'
mkdir -p "$w/mnt/hc"
ls -lS "$cache"/*.lxw | head -4
"$w/hc" "$w/mnt/hc" $(ls -S "$cache"/*.lxw | sed -n '1p;3p;$p') 2>&1
echo "== bench, native"
cc -O2 -o "$w/bench-mac" guest/bench.c && "$w/bench-mac"
echo "== bench"
LINES_OUT=300 g 300 /opt/lxtest/bench
LINES_OUT=300 g 300 /bin/sh -c 'exec /opt/lxtest/bench cmd proc'
echo "== timing"
export LXK_TIMING=1
LINES_ERR=60 g 60 /bin/sh -c 'export LXK_TIMING=1; i=0; while [ $i -lt 8 ]; do /bin/true; x=$(echo $i); i=$((i+1)); done'
unset LXK_TIMING
echo "== what the tools here can see"
sudo dtruss -c "$run" "$root" "$cache" /bin/sh -c 'i=0; while [ $i -lt 20 ]; do /bin/true; i=$((i+1)); done' > "$LOGS/dtruss.txt" 2>&1; echo "dtruss rc $?"; tail -60 "$LOGS/dtruss.txt"
sudo dtrace -n 'syscall:::entry /execname == "lxkrun"/ { @[probefunc] = count(); }' -c "$run $root $cache /bin/sh -c /bin/true" > "$LOGS/dtrace.txt" 2>&1; echo "dtrace rc $?"; head -5 "$LOGS/dtrace.txt"; tail -50 "$LOGS/dtrace.txt"
(sleep 1; sudo fs_usage -w -t 3 -f filesys lxkrun > "$LOGS/fs_usage.txt" 2>&1) &
g 30 /bin/sh -c 'i=0; while [ $i -lt 400 ]; do /bin/true; i=$((i+1)); done'
wait; wc -l "$LOGS/fs_usage.txt"; head -5 "$LOGS/fs_usage.txt"
which xctrace ktrace spindump
sudo ktrace trace -T 2 -p lxkrun > "$LOGS/ktrace.txt" 2>&1 &
g 30 /bin/sh -c 'i=0; while [ $i -lt 400 ]; do /bin/true; i=$((i+1)); done'
sleep 2; head -5 "$LOGS/ktrace.txt"; wc -l "$LOGS/ktrace.txt"
