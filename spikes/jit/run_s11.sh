#!/bin/sh
# Spike S11 in one go (docs/JIT.md §6). Run inside the `dev` toolbox, iPad plugged in + unlocked, DDI mounted
# (`~/.local/opt/pmd3/bin/pymobiledevice3 mounter auto-mount` once per iPad boot):
#   sh spikes/jit/run_s11.sh [--no-install]
# Builds + installs + launches the spike app with autorun S11 (spikes/app/devloop.sh), then polls spike.log for
# "S11 WAITING who=app|ext pid=N"; for each, starts `pymobiledevice3 developer debugserver start-server` on a local
# port and runs jitbroker.py against the pid. Ends at "S11 ext done" or after 15 min; prints this run's log.
# Output files: /tmp/fairyspikes-s11/ (spike.log, broker-*.txt, ds-*.txt).
# RUN_ID/RUN_WHO/RUN_DONE run another spike that logs "<RUN_ID> WAITING who=<one of RUN_WHO> pid=N" the same way
# (spikes/jit/run_jit.sh: lxk JIT mode).
set -eu
ID=${RUN_ID:-S11}; WHO=${RUN_WHO:-app ext}; DONE=${RUN_DONE:-S11 ext done}
here=$(cd "$(dirname "$0")" && pwd)
P=$HOME/.local/opt/pmd3/bin/pymobiledevice3
BID=XTL-5A3NP8G3SM.com.fairyland.spikes
PORT=${S11_PORT:-5555}
# iOS 17+: debugserver is only reachable over RSD; force pymobiledevice3's no-root userspace tunnel (plain lockdown
# forwarding connects, then the device closes it)
export PYMOBILEDEVICE3_USERSPACE=1
out=/tmp/fairyspikes-s11
mkdir -p "$out"
if command -v lsusb >/dev/null && ! lsusb | grep -qi 'apple'; then echo "run_s11: no Apple device on USB" >&2; exit 1; fi
hexport=$(printf '%04X' "$PORT")
listening() { cat /proc/net/tcp /proc/net/tcp6 2>/dev/null | awk -v p=":$hexport" 'substr($2, length($2) - 4) == p && $4 == "0A" {f=1} END {exit !f}'; }
if listening; then echo "run_s11: port $PORT already in use (old start-server?); set S11_PORT" >&2; exit 1; fi

tag="$ID,N$(date +%s)"  # unknown ids are ignored by the app; the nonce marks this run in spike.log
echo "run_s11: install + launch ($tag)"
DEVLOOP_OUT=$out timeout 900 sh "$here/../app/devloop.sh" "$tag" 1 ${1:-} >"$out/devloop.txt" 2>&1 ||
	{ cat "$out/devloop.txt"; echo "run_s11: devloop failed" >&2; exit 1; }

section() { awk -v s="auto-run: $tag" 'index($0, s) {buf=""; f=1} f {buf = buf $0 "\n"} END {printf "%s", buf}' "$out/spike.log" 2>/dev/null; }
pull() { rm -f "$out/spike.log"; (cd "$out" && timeout 30 "$P" apps pull "$BID" Documents/spike.log . </dev/null >/dev/null 2>&1) || true; }

attach() {  # who pid
	echo "run_s11: $1 waits (pid $2): starting debugserver on 127.0.0.1:$PORT"
	timeout 420 "$P" developer debugserver start-server --local-port "$PORT" </dev/null >"$out/ds-$1.txt" 2>&1 &
	ds=$!
	i=0
	while ! listening && [ $i -lt 60 ]; do sleep 0.5; i=$((i + 1)); done
	if listening; then
		timeout 360 python3 -I "$here/jitbroker.py" "127.0.0.1:$PORT" "$2" --timeout 330 </dev/null 2>&1 | tee "$out/broker-$1.txt" || true
	else
		echo "run_s11: debugserver did not listen in 30 s:"; cat "$out/ds-$1.txt"
	fi
	kill "$ds" 2>/dev/null || true
	wait "$ds" 2>/dev/null || true
}

done_list=
end=$(($(date +%s) + 900))
while [ "$(date +%s)" -lt "$end" ]; do
	pull
	s=$(section)
	for who in $WHO; do
		pid=$(printf '%s\n' "$s" | sed -n "s/.*$ID WAITING who=$who pid=\([0-9]*\).*/\1/p" | tail -1)
		[ -n "$pid" ] || continue
		case " $done_list " in *" $who "*) ;; *) done_list="$done_list $who"; attach "$who" "$pid" ;; esac
	done
	printf '%s\n' "$s" | grep -q "$DONE" && break
	[ "$ID" = S11 ] && printf '%s\n' "$s" | grep -q 'S11 app done' && [ "$done_list" = " app" ] &&
		printf '%s\n' "$s" | grep -q 'request 0 -> FAILED' && break
	sleep 3
done
pull
echo "======== spike.log ($tag) ========"
section
