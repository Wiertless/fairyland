#!/bin/sh
# What survives when iOS suspends the app? Starts the guest program `suspend` over ssh, sends the app to the background
# by opening Settings, waits, brings it back and shows the program's log. Run in the dev toolbox, iPad plugged in and
# unlocked, `sh devssh.sh --setup` done once.
#   sh suspend.sh [SECONDS]          in the background for SECONDS (120)
#   sh suspend.sh --lock [SECONDS]   the same with a locked screen: lock the iPad when asked, unlock it when asked
#   --keep before either: with "keep running in the background" on (audio.m)
set -eu
cd "$(dirname "$0")"
P=$HOME/.local/opt/pmd3/bin/pymobiledevice3
BID=XTL-5A3NP8G3SM.com.fairyland.spikes
[ "${1:-}" = --keep ] && { export DEVSSH_RUN=TERM,KEEP; shift; sh devssh.sh --start; }
lock=; [ "${1:-}" = --lock ] && { lock=1; shift; }
secs=${1:-120}
sh devssh.sh true 2>/dev/null || sh devssh.sh --start
sh devssh.sh 'rm -f /root/suspend.log; nohup /opt/lxtest/suspend 7200 /root/suspend.log >/dev/null 2>&1 & sleep 3; cat /root/suspend.log'
if [ -n "$lock" ]; then
	echo ">>> lock the iPad now (top button). Unlock it and return to the app in $secs seconds."
	sleep "$secs"
	printf '>>> unlock the iPad, open the app, then press Enter: '; read -r _
else
	$P developer dvt launch com.apple.Preferences </dev/null 2>&1 | tail -1
	sleep "$secs"
	$P developer dvt launch --no-kill-existing "$BID" </dev/null 2>&1 | tail -1
	sleep 8
fi
echo "--- processes of the app now"
$P developer dvt proclist </dev/null 2>/dev/null | grep -o '"name": "FairySpikes[^"]*"' | sort | uniq -c || true
echo "--- /root/suspend.log"
# the old connection may be dead (that is a result): a new one, else a restarted app reads the file
timeout 15 sh devssh.sh 'cat /root/suspend.log' 2>/dev/null ||
	{ echo "(ssh is dead; restarting the app to read the log)"; sh devssh.sh --start; sh devssh.sh 'cat /root/suspend.log'; }
