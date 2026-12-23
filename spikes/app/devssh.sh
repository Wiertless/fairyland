#!/bin/sh
# SSH into the guest over USB: dropbear in the guest listens on the device's 127.0.0.1:2222 only, pymobiledevice3
# forwards it to localhost:2222 here. Key-only login with a dedicated key in ~/.cache/fairyland/ssh (not ~/.ssh).
#   sh devssh.sh --setup   once (and after a rootfs re-extract): apk add dropbear, install the key, start it
#   sh devssh.sh --start   after an app restart: start dropbear again (the app must be in the foreground)
#   sh devssh.sh [CMD...]  ssh in (starts the USB forward if it is not running)
# Run in the dev toolbox with the iPad plugged in and unlocked.
set -eu
cd "$(dirname "$0")"
P=$HOME/.local/opt/pmd3/bin/pymobiledevice3
BID=XTL-5A3NP8G3SM.com.fairyland.spikes
K=$HOME/.cache/fairyland/ssh
mkdir -p "$K" && chmod 700 "$K"
[ -e "$K/id" ] || ssh-keygen -q -t ed25519 -N "" -C fairyland-dev -f "$K/id"
start='dropbear -R -s -E -p 127.0.0.1:2222 2>>/root/dropbear.log'
term() {  # types $1 into the app's terminal (relaunches the app)
	printf '%s\n' "$1" > "$K/termscript.txt"
	$P apps push "$BID" "$K/termscript.txt" Documents/termscript.txt </dev/null >/dev/null
	sh devloop.sh "${DEVSSH_RUN:-TERM}" "$2" --no-install >/dev/null  # DEVSSH_RUN=TERM,KEEP: not suspended in the background
}
case "${1:-}" in
--setup)
	term "apk add dropbear >/root/dropbear.log 2>&1; mkdir -p /root/.ssh; chmod 700 /root/.ssh; echo '$(cat "$K/id.pub")' > /root/.ssh/authorized_keys; chmod 600 /root/.ssh/authorized_keys; $start" 40
	exit 0;;
--start) term "$start" 8; exit 0;;
esac
if ! (exec 3<>/dev/tcp/127.0.0.1/2222) 2>/dev/null; then
	nohup $P usbmux forward 2222 2222 </dev/null >"$K/forward.log" 2>&1 &
	sleep 2
fi
exec ssh -i "$K/id" -o IdentitiesOnly=yes -o StrictHostKeyChecking=accept-new -o UserKnownHostsFile="$K/known_hosts" \
	-p 2222 root@127.0.0.1 "$@"
