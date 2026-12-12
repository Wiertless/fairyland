#!/bin/sh
# Hands-free spike cycle over USB (run inside the `dev` toolbox; iPad plugged in and unlocked):
#   kill app -> build+install (xtool) -> push Documents/autorun.txt -> launch -> wait -> pull Documents/spike.log
# Usage: sh devloop.sh S5[,S7,...] [wait-seconds] [--no-install]
# Needs pymobiledevice3 (~/.local/opt/pmd3) and a mounted DDI: `pymobiledevice3 mounter auto-mount` once per boot.
set -eu
cd "$(dirname "$0")"
spikes=$1; wait=${2:-20}; install=${3:-}
P=$HOME/.local/opt/pmd3/bin/pymobiledevice3
BID=XTL-5A3NP8G3SM.com.fairyland.spikes
out=${DEVLOOP_OUT:-/tmp/fairyspikes}
mkdir -p "$out"
[ -e /run/usbmuxd ] || sudo ln -sf /run/host/run/usbmuxd /run/usbmuxd
$P developer dvt pkill --bundle "$BID" </dev/null >/dev/null 2>&1 || true  # xtool install stalls while it runs
if [ "$install" != --no-install ]; then
	log=$(PATH=$HOME/.local/opt/swift-6.4.2/usr/bin:/usr/bin:/bin "$HOME/.local/bin/xtool" dev run </dev/null 2>&1 |
		sed 's/\x1b\[[0-9;]*m//g' | tr '\r' '\n')
	printf '%s\n' "$log" | grep -E 'rror|Verifying\] 100|not found' | sort -u | cut -c1-300
	# a failed build would otherwise go on with the build already installed
	printf '%s\n' "$log" | grep -q 'Verifying\] 100' || { echo "devloop: build/install failed" >&2; exit 1; }
fi
# Extra files for the spikes: DEVLOOP_PUSH="local1:Documents/name1 local2:Documents/name2"
for pair in ${DEVLOOP_PUSH:-}; do
	$P apps push "$BID" "${pair%%:*}" "${pair#*:}" </dev/null >/dev/null
done
printf '%s\n' "$spikes" > "$out/autorun.txt"
$P apps push "$BID" "$out/autorun.txt" Documents/autorun.txt </dev/null >/dev/null
$P developer dvt launch "$BID" </dev/null 2>&1 | tail -1
sleep "$wait"
$P developer dvt proclist </dev/null 2>/dev/null | grep -o '"name": "FairySpikes[^"]*"' | sort | uniq -c || true
rm -f "$out/spike.log"
(cd "$out" && $P apps pull "$BID" Documents/spike.log . </dev/null >/dev/null)
awk -v s="auto-run: $spikes" 'index($0, s) {buf=""} {buf = buf $0 "\n"} END {printf "%s", buf}' "$out/spike.log"
