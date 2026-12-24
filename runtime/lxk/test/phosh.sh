#!/bin/sh
# The real Phosh session on lxk (macOS arm64): phoc, phosh, squeekboard and GNOME apps from a converted Alpine rootfs
# holding test/phosh/packages, with input injected and screenshots taken by lxkrun. Usage: sh test/phosh.sh ROOT.tar
# Screenshots and logs: $GITHUB_WORKSPACE/phosh-logs (or ./phosh-logs).
set -u
here=$(cd "$(dirname "$0")" && pwd); run=$here/lxkrun
tar=${1:?usage: phosh.sh ROOT.tar}
w=$(mktemp -d /tmp/lxp.XXXXXX); root=$w/root
logs=${GITHUB_WORKSPACE:-$PWD}/phosh-logs; mkdir -p "$logs"
if [ "$(uname)" = Darwin ] && hdiutil create -quiet -size 16g -type SPARSE -fs "Case-sensitive APFS" -volname lxphosh "$w/disk" &&
   mkdir "$w/mnt" && hdiutil attach -quiet -nobrowse -mountpoint "$w/mnt" "$w/disk.sparseimage"; then root=$w/mnt/root
else echo "phosh: no case-sensitive volume, using $w"; fi
mkdir "$root"; "$run" --untar "$tar" "$root" || exit 1  # the app's importer: owners, set-id bits
cp -R "$here/../../../rootfs/overlay/." "$root/"  # the checkout's overlay: a cached rootfs may be older
mkdir -p "$root/opt" && cp -R "$here/phosh" "$root/opt/phosh"
cache=$w/cache
export LXKRUN_SIZE=2388x1668  # 11" iPad; phoc.ini scales by 2
W=2388; H=1668
start=$(date +%s); npass=0; nfail=0; failed=
pass() { echo "PASS $1: $2 [$(($(date +%s) - start))s]"; npass=$((npass+1)); }
fail() { echo "FAIL $1: $2 [$(($(date +%s) - start))s]"; nfail=$((nfail+1)); failed="$failed $1"; }
check() { if [ "$1" = 0 ]; then pass "$2" "$3"; else fail "$2" "$3"; fi; }  # check $? NAME TEXT
ge() { awk -v a="${1:-0}" -v b="$2" 'BEGIN { exit !(a >= b) }'; }
png() { python3 -I "$here/phosh/png.py" "$@"; }

# session NAME SHELL-COMMAND: one lxkrun in the background; its input script, log and shots are named after it
session() {
	sess=$1; : > "$logs/$sess.input"; mkdir -p "$w/shots-$sess"
	rm -rf "$root/tmp/agent" && mkdir -p "$root/tmp/agent"; an=0
	LXKRUN_INPUT=$logs/$sess.input LXKRUN_SHOTS=$w/shots-$sess LXKRUN_SHOT_EVERY=20 \
		"$run" "$root" "$cache" /bin/sh -c "$2" > "$logs/$sess.lxkrun.log" 2>&1 &
	spid=$!
}
end_session() {
	cp "$w/shots-$sess/latest.png" "$logs/$sess-last.png" 2>/dev/null
	# children first: one that outlives the root process loses its kernel connection and aborts (a fake crash)
	pkill -9 -f 'lxkrun --fork-child' 2>/dev/null; pkill -9 -f lxkrun 2>/dev/null; wait $spid 2>/dev/null
	[ -f "$root/tmp/phosh.log" ] && head -c 20000000 "$root/tmp/phosh.log" > "$logs/$sess.phosh.log"
}
alive() { kill -0 $spid 2>/dev/null; }
input() { echo "$*" >> "$logs/$sess.input"; }
shots() { grep -cE "^\[lxkrun\] shot $logs/$1.png(:| \()" "$logs/$sess.lxkrun.log"; }  # written so far
# shot NAME: the frame on screen now -> $logs/NAME.png
shot() {
	rm -f "$logs/$1.png"; sn=$(shots $1); input "shot $logs/$1.png"
	si=0; while [ $si -lt 60 ] && [ "$(shots $1)" = "$sn" ]; do sleep 0.5; si=$((si+1)); alive || break; done
	[ -f "$logs/$1.png" ]
}
# waitf SECONDS FILE: a guest file appears
waitf() { i=0; while [ ! -e "$root$2" ] && [ $i -lt $(($1 * 2)) ]; do sleep 0.5; i=$((i+1)); alive || break; done; [ -e "$root$2" ]; }
# g SECONDS SCRIPT: run in the session (agent.sh) -> $out, $rc (124: timed out)
g() {
	an=$((an+1)); a=$root/tmp/agent
	echo "$1" > "$a/$an.lim"; printf '%s\n' "$2" > "$a/$an.tmp"; mv "$a/$an.tmp" "$a/$an.sh"
	if waitf $(($1 + 20)) /tmp/agent/$an.rc; then rc=$(cat "$a/$an.rc"); else rc=124; fi
	out=$(cat "$a/$an.out" 2>/dev/null)
}
# draws NAME SECONDS x0 y0 x1 y1: waits until the region of the screen is more than one flat colour (>= 0.1 %)
draws() {
	n=$1; t0=$(date +%s); lim=$2; shift 2
	while :; do
		shot $n && p=$(png flat "$logs/$n.png" "$@") || p=0
		ge "$p" 0.1 && return 0  # the lock screen's thin clock is 0.5 %
		[ $(($(date +%s) - t0)) -ge $lim ] && return 1
		alive || return 1
		sleep 5
	done
}

# --- phoc alone with a simple client, both renderers
for r in pixman gles2; do
	[ $r = gles2 ] && [ -z "${LXK_ANGLE:-}" ] && { echo "SKIP phoc-gles2 (no LXK_ANGLE)"; continue; }
	rm -f "$root/tmp/foot-up" "$root/tmp/foot-typed"
	session phoc-$r "mkdir -p /tmp/xdg && chmod 700 /tmp/xdg; export XDG_RUNTIME_DIR=/tmp/xdg LIBSEAT_BACKEND=noop \
		WLR_BACKENDS=drm,libinput WLR_RENDERER=$r WLR_NO_HARDWARE_CURSORS=1 GDK_BACKEND=wayland; \
		exec dbus-run-session -- phoc -C /etc/phosh/phoc.ini -E 'foot sh /opt/phosh/foot.sh' > /tmp/phosh.log 2>&1"
	waitf 120 /tmp/foot-up; check $? phoc-$r-client "foot starts under phoc"
	sleep 3; draws phoc-$r 30 0 0 1 1; check $? phoc-$r-draws "a frame with content ($(png flat "$logs/phoc-$r.png" 0 0 1 1 2>&1)%)"
	input "type typed-in-foot"; input "key Return"
	waitf 20 /tmp/foot-typed && [ "$(cat "$root/tmp/foot-typed")" = typed-in-foot ]
	check $? phoc-$r-keyboard "injected keys reach the client ($(cat "$root/tmp/foot-typed" 2>/dev/null))"
	end_session
done

# --- the Phosh session
# the system bus and what it starts (elogind, upowerd, polkitd) with their syscalls logged
session phosh 'mkdir -p /run/dbus; dbus-uuidgen --ensure=/etc/machine-id; LXK_STRACE=1 dbus-daemon --system --fork
	PHOSH_AUTOSTART=/opt/phosh/agent.sh exec /usr/local/bin/startphosh'
g 30 'echo ready; env | grep -E "^(WAYLAND|DBUS|XDG)"'
g 90 'i=0; until pgrep -x phosh >/dev/null && pgrep -x squeekboard >/dev/null; do sleep 1; i=$((i+1)); [ $i -lt 80 ] || break; done; pgrep -lx "phoc|phosh|squeekboard"'
echo "$out" | grep -q ' phosh$' && echo "$out" | grep -q ' squeekboard$'; check $? processes "phosh and squeekboard run: $(echo $out)"
draws lock 120 0 0 1 1; check $? phosh-draws "first frame of the shell"
sleep 10
shot lock
p=$(png flat "$logs/lock.png" 0.3 0.35 0.7 0.6); q=$(png flat "$logs/lock.png" 0.3 0.85 0.7 1)
ge "$p" 0.5 && ge "$q" 0.1; check $? lockscreen "clock and the slide-up hint ($p%, $q%)"
# login1: elogind, started by the system bus when phosh asks
g 40 'dbus-send --system --print-reply --reply-timeout=30000 --dest=org.freedesktop.login1 /org/freedesktop/login1 org.freedesktop.login1.Manager.ListSessions 2>&1'
login=$rc; echo "$out" | grep -q 'method return'; check $? login1 "elogind answers on the system bus ($(echo $out | cut -c1-200))"
if [ $login != 0 ] || ! echo "$out" | grep -q 'method return'; then
	g 40 'for p in $(pgrep -f "elogind --daemon"); do echo "pid $p: $(cat /proc/$p/syscall)"; ls -l /proc/$p/fd | tail -n +2 | awk "{print \$(NF-2), \$NF}"; done
		pkill -x elogind-daemon; rm -f /run/elogind.pid; sleep 1
		LXK_STRACE=1 /usr/libexec/elogind/elogind --daemon; sleep 8
		dbus-send --system --print-reply --reply-timeout=5000 --dest=org.freedesktop.login1 /org/freedesktop/login1/session/auto org.freedesktop.DBus.Properties.GetAll string:org.freedesktop.login1.Session 2>&1
		for p in $(pgrep -f "elogind --daemon"); do echo "pid $p: $(cat /proc/$p/syscall)"; done'
	echo "$out" | head -40
fi
# unlock: swipe the clock away, type a PIN (any one: /etc/pam.d/phosh)
input "swipe $((W/2)) $((H-200)) $((W/2)) 200 250"; input "sleep 3"; shot keypad
input "type 1234"; input "key Return"; input "sleep 5"
sleep 8; shot unlocked
# no app runs: phosh shows the app grid
p=$(png flat "$logs/unlocked.png" 0 0.12 0.7 0.25); ge "$p" 2; check $? unlock "swipe + PIN unlocks to the app grid ($p%)"
p=$(png flat "$logs/unlocked.png" 0 0 1 0.035); ge "$p" 0.3; check $? top-bar "top strip is not flat ($p%)"

# what runs before any app: whatever is added and stays after closing them is a leftover
procs='ps -eo pid=,stat=,comm= | grep -vE " (ps|grep|sh|sleep|timeout)$"'
sleep 5; g 20 "$procs"; before=$out; echo "$before" > "$logs/ps-before.txt"

# app NAME PROCESS APPID SECONDS COMMAND: starts it, waits for its toplevel, shot
app() {
	name=$1; proc=$2; id=$3; lim=$4
	g 10 "$5 > /tmp/$name.log 2>&1 & echo started"
	g $lim "until wlrctl toplevel list | grep -i '$id'; do sleep 1; done"
	mapped=$rc
	sleep 6; shot $name
	if [ $mapped = 0 ]; then pass $name "window mapped: $(echo "$out" | grep -i "$id" | head -1)"
	else
		g 10 "tail -30 /tmp/$name.log; wlrctl toplevel list; pgrep -af $proc"; fail $name "no window after ${lim}s: $out"
		# again with debug output and lxk's syscall log (in the session's lxkrun.log)
		g 40 "pkill -9 -x $proc; G_MESSAGES_DEBUG=all LXK_STRACE=1 timeout 25 env $5 > /tmp/$name.debug 2>&1; echo rc=\$?"; echo "$out"
		cp "$root/tmp/$name.debug" "$logs/$name.debug" 2>/dev/null
	fi
}
close() {  # close NAME PROCESS APPID
	comm=$(echo "$2" | cut -c1-15)
	g 30 "wlrctl toplevel close app_id:$3; i=0; while pgrep -x $comm >/dev/null && [ \$i -lt 20 ]; do sleep 1; i=\$((i+1)); done; pgrep -lx $comm"
	[ $rc != 0 ] && [ $rc != 124 ] && [ -z "$out" ]; check $? $1-close "process gone after closing ($out)"
	g 10 "pkill -9 -x $comm"; g 10 "cat /tmp/$1.log"; echo "$out" > "$logs/$1.log"
}

app console kgx Console 90 kgx
input "type echo typed-in-console > /tmp/console-typed"; input "key Return"
waitf 30 /tmp/console-typed && grep -q typed-in-console "$root/tmp/console-typed"
check $? console-command "a typed command runs in gnome-console"
shot console-typed
# the home bar dragged up over an app: the overview
input "swipe $((W/2)) $((H-8)) $((W/2)) $((H/4)) 300"; input "sleep 4"; sleep 6; shot overview
p=$(png diff "$logs/console-typed.png" "$logs/overview.png" 0 0.1 1 0.9); ge "$p" 5; check $? overview "swiping the home bar up changes the screen ($p%)"
input "key Escape"; input "sleep 2"
close console kgx org.gnome.Console

app calculator gnome-calculator Calculator 90 gnome-calculator
p=$(png flat "$logs/calculator.png" 0.1 0.1 0.9 0.6); ge "$p" 0.3; check $? calculator-draws "GSK default renderer draws ($p%)"
close calculator gnome-calculator org.gnome.Calculator
app calculator-cairo gnome-calculator Calculator 60 'GSK_RENDERER=cairo gnome-calculator'
p=$(png flat "$logs/calculator-cairo.png" 0.1 0.1 0.9 0.6); ge "$p" 0.3; check $? calculator-cairo-draws "GSK cairo renderer draws ($p%)"
close calculator-cairo gnome-calculator org.gnome.Calculator
app text-editor gnome-text-editor TextEditor 90 gnome-text-editor
# its text view has the focus: the on-screen keyboard must be up
input "tap $((W/2)) $((H/3))"; input "sleep 4"; sleep 5; shot osk
g 20 'dbus-send --session --print-reply --dest=sm.puri.OSK0 /sm/puri/OSK0 org.freedesktop.DBus.Properties.Get string:sm.puri.OSK0 string:Visible'
echo "$out" | grep -q 'boolean true'; check $? osk "squeekboard says it is visible ($(echo "$out" | tail -1))"
p=$(png diff "$logs/text-editor.png" "$logs/osk.png" 0 0.65 1 0.95); ge "$p" 10; check $? osk-drawn "the keyboard covers the bottom of the editor ($p%)"
close text-editor gnome-text-editor org.gnome.TextEditor
# a large app. Not nautilus: it exits at once for uid 0 (ENOTSUP), and the session runs as root
app settings gnome-control-center org.gnome.Settings 90 gnome-control-center
close settings gnome-control-center org.gnome.Settings

# No Firefox: even with every JS JIT off it asks for executable anonymous memory at startup and aborts without it
# (that needs JIT mode, docs/JIT.md).

sleep 15; g 20 "$procs"; echo "$out" > "$logs/ps-after.txt"
left=$(echo "$out" | awk '{print $3}' | grep -E 'kgx|gnome-calc|gnome-text|gnome-contro|^bash|^ash')
zombies=$(echo "$out" | awk '$2 ~ /^Z/ {print $3}')
[ -n "$before" ] && [ -z "$left$zombies" ]; check $? leftovers "no app processes or zombies left (${left:-none} / ${zombies:-none})"
new=$(printf '%s\n' "$before" | awk '{print $1}' > "$w/pids"; echo "$out" | awk 'NR==FNR {old[$1]=1; next} !($1 in old) {print $3}' "$w/pids" - | tr '\n' ' ')
echo "info: processes started since (services stay): ${new:-none}"

# TLS as GNOME apps do it (glib-networking: GnuTLS)
tls='timeout 20 gnutls-cli -p 443 example.com </dev/null >/tmp/tls.log 2>&1; echo rc=$?; grep -iE "handshake|fatal|error|description" /tmp/tls.log | head -5'
g 30 "$tls"
echo "$out" | grep -q 'Handshake was completed'; check $? tls "a GnuTLS handshake completes ($(echo $out))"
if ! echo "$out" | grep -q 'Handshake was completed'; then
	# which part: CPU acceleration (GnuTLS's, nettle's), the protocol version
	for v in GNUTLS_CPUID_OVERRIDE=1 NETTLE_FAT_OVERRIDE=none; do g 30 "export $v; $tls"; echo "  $v: $(echo $out)"; done
	g 30 'timeout 20 gnutls-cli --priority NORMAL:-VERS-ALL:+VERS-TLS1.2 -p 443 example.com </dev/null 2>&1 | grep -iE "handshake|fatal|error" | head -5'; echo "  TLS 1.2: $(echo $out)"
	g 40 'timeout 30 gnutls-cli -d 5 -p 443 example.com </dev/null >/tmp/tls.debug 2>&1'; cp "$root/tmp/tls.debug" "$logs/tls.debug" 2>/dev/null
fi
g 20 'gsettings set org.gnome.desktop.interface clock-format 12h && gsettings get org.gnome.desktop.interface clock-format'
echo "$out" | grep -q 12h; check $? settings-set "gsettings writes through dconf ($out)"
g 30 'free -m; df -h /; ps -eo pid,ppid,stat,rss,comm,args'; echo "$out" > "$logs/ps-full.txt"
alive; check $? session-alive "the session is still running"
end_session

# --- the session again: settings are kept, /run's leftovers do not get in the way
session restart 'PHOSH_AUTOSTART=/opt/phosh/agent.sh exec /usr/local/bin/startphosh'
g 90 'i=0; until pgrep -x phosh >/dev/null; do sleep 1; i=$((i+1)); [ $i -lt 80 ] || break; done; gsettings get org.gnome.desktop.interface clock-format'
echo "$out" | grep -q 12h; check $? settings-kept "the setting survives a session restart ($out)"
draws restart 90 0 0 1 0.035; check $? restart-draws "the shell draws again"
end_session

# --- services: what phosh and the rest could not reach
cat "$logs"/phosh.phosh.log 2>/dev/null | grep -iE 'ServiceUnknown|not provided by any|NameHasNoOwner|Failed to (get|create|connect|acquire)|Could not connect|Spawn\.|activat.*fail' |
	sed -E 's/[0-9]{2}:[0-9]{2}:[0-9]{2}(\.[0-9]+)?//g' | sort | uniq -c | sort -rn > "$logs/services.txt"
echo "-- service complaints"; head -40 "$logs/services.txt" | cut -c1-300
! grep -qE 'sm\.puri|ca\.desrt|dconf|org\.freedesktop\.login1|session bus|system_bus_socket' "$logs/services.txt"
check $? services "no complaint about the buses, dconf, the OSK or login1"
grep -qE 'phoc|phosh' "$logs/phosh.phosh.log" 2>/dev/null
! grep -hE 'fatal signal (4|5|6|7|8|11) |Segmentation fault|core dumped|\*\*:? *ERROR \*\*|-ERROR \*\*' "$logs"/*.phosh.log "$logs"/*.lxkrun.log | sort | uniq -c | head -20 | grep .
check $? crashes "no crash or fatal error in the logs"
echo "-- lxk's own complaints"
cat "$logs"/*.lxkrun.log "$logs"/*.phosh.log | grep '(unimplemented)' | sed -E 's/^\[lxk [0-9/]+\] ([^(]*\([0-9]+\)).* = (-?[0-9]+).*/unimplemented \1/' | sort | uniq -c | sort -rn | head -20
cat "$logs"/*.lxkrun.log "$logs"/*.phosh.log | grep -E '^\[lxk.*(conversion failed|fatal signal|signal [0-9]+ to guest handler: addr|not available|mapping failed)' | sed -E 's/^\[lxk [0-9/]+\]//' | sort | uniq -c | sort -rn | head -20 | cut -c1-300

echo "phosh: $npass passed, $nfail failed in $(($(date +%s) - start))s${failed:+:$failed}"
hdiutil detach -quiet -force "$w/mnt" 2>/dev/null
rm -rf "$w"
[ $nfail = 0 ]
