#!/bin/sh
# The stock Phosh session on lxk (macOS arm64), used as a person would: greetd logs a normal user in (PAM, elogind),
# phosh-session runs phoc, gnome-session, gnome-settings-daemon, phosh and squeekboard; lxkrun injects touches and keys
# and takes screenshots. The rootfs is a converted Alpine with test/phosh/packages. Usage: sh test/phosh.sh ROOT.tar
# [PART...]   (parts: phoc login session starts, and on demand cost: idle CPU, memory, frame rates). Coordinates are display pixels at 2388x1668, scale 2.
# Screenshots and logs: $GITHUB_WORKSPACE/phosh-logs (or ./phosh-logs). test/phosh/known.txt: complaints that the same
# session has on real Linux; test/phosh/gaps.txt: those that come from what lxk does not have (yet).
set -u
here=$(cd "$(dirname "$0")" && pwd); run=${LXKRUN:-$here/lxkrun}
tar=${1:?usage: phosh.sh ROOT.tar [PART...]}; shift; parts=${*:-phoc login session starts}
w=$(mktemp -d /tmp/lxp.XXXXXX); root=$w/root
logs=${GITHUB_WORKSPACE:-$PWD}/phosh-logs; mkdir -p "$logs"
if [ "$(uname)" = Darwin ] && hdiutil create -quiet -size 16g -type SPARSE -fs "Case-sensitive APFS" -volname lxphosh "$w/disk" &&
   mkdir "$w/mnt" && hdiutil attach -quiet -nobrowse -mountpoint "$w/mnt" "$w/disk.sparseimage"; then root=$w/mnt/root
else echo "phosh: no case-sensitive volume, using $w"; fi
mkdir "$root"; "$run" --untar "$tar" "$root" || exit 1  # the app's importer: owners, set-id bits
cp -R "$here/../../../rootfs/overlay/." "$root/"  # the checkout's overlay: a cached rootfs may be older
rm -f "$root/etc/pam.d/phosh" "$root/etc/pam.d/greetd"  # stock PAM: the password counts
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
part() { case " $parts " in *" $1 "*) ;; *) return 1 ;; esac; }

# session NAME SHELL-COMMAND: one lxkrun in the background; its input script, log and shots are named after it
session() {
	sess=$1; : > "$logs/$sess.input"; : > "$logs/$sess.lxkrun.log"; mkdir -p "$w/shots-$sess"; an=0
	rm -rf "$root/tmp/agent" "$root/tmp/ragent"
	LXKRUN_INPUT=$logs/$sess.input LXKRUN_SHOTS=$w/shots-$sess LXKRUN_SHOT_EVERY=20 \
		"$run" "$root" "$cache" /bin/sh -c "$2" >> "$logs/$sess.lxkrun.log" 2>&1 &
	spid=$!
}
end_session() {
	cp "$w/shots-$sess/latest.png" "$logs/$sess-last.png" 2>/dev/null
	echo "[suite] end" >> "$logs/$sess.lxkrun.log"  # what fails after this fails because it is being killed
	if [ -n "${LXKRUN:-}" ]; then kill $spid; wait $spid  # not on a machine that others use too: only our own process
	else  # children first: one that outlives the root process loses its kernel connection and aborts (a fake crash)
		pkill -9 -f 'lxkrun --host'; pkill -9 -f lxkrun; wait $spid
	fi 2>/dev/null
	[ -f "$root/tmp/phosh.log" ] && head -c 20000000 "$root/tmp/phosh.log" > "$logs/$sess.phosh.log"
	[ -f "$root/tmp/messages" ] && cp "$root/tmp/messages" "$logs/$sess.syslog"
}
alive() { kill -0 $spid 2>/dev/null; }
input() { echo "$*" >> "$logs/$sess.input"; }
shots() { grep -cE "^\[lxkrun\] shot $logs/$1.png(:| \()" "$logs/$sess.lxkrun.log"; }  # written so far
# shot NAME: the frame on screen once the input before it is through -> $logs/NAME.png
shot() {
	rm -f "$logs/$1.png"; sn=$(shots $1); input "shot $logs/$1.png"
	si=0; while [ $si -lt 150 ] && [ "$(shots $1)" = "$sn" ]; do sleep 0.2; si=$((si+1)); alive || break; done
	[ -f "$logs/$1.png" ]
}
# waitf SECONDS FILE: a guest file appears
waitf() { i=0; while [ ! -e "$root$2" ] && [ $i -lt $(($1 * 5)) ]; do sleep 0.2; i=$((i+1)); alive || break; done; [ -e "$root$2" ]; }
# ask DIR SECONDS SCRIPT: run by the agent of DIR (phosh/agent.sh) -> $out, $rc (124: timed out)
ask() {
	an=$((an+1)); a=$root$1; waitf 30 $1/fifo; printf '%s\n' "$3" > "$a/$an.sh"
	(echo "$an $2" > "$a/fifo") & wp=$!  # waits here until the agent runs
	if waitf $(($2 + 25)) $1/$an.rc; then rc=$(cat "$a/$an.rc"); else rc=124; fi
	{ kill $wp; wait $wp; } 2>/dev/null
	out=$(cat "$a/$an.out" 2>/dev/null)
}
g() { ask /tmp/agent "$@"; }    # as the user, inside the session
gr() { ask /tmp/ragent "$@"; }  # as root
# draws NAME SECONDS x0 y0 x1 y1: waits until the region of the screen is more than one flat colour (>= 0.1 %)
draws() {
	n=$1; t0=$(date +%s); lim=$2; shift 2
	while :; do
		shot $n && p=$(png flat "$logs/$n.png" "$@") || p=0
		ge "$p" 0.1 && return 0  # the lock screen's thin clock is 0.5 %
		[ $(($(date +%s) - t0)) -ge $lim ] && return 1
		alive || return 1
		sleep 1
	done
}
# locked NAME SECONDS: waits for the lock screen: the clock and, at the bottom, the hint (phoc's start spinner has only a middle)
locked() { draws $1 $2 0.3 0.85 0.7 1 && ge "$(png flat "$logs/$1.png" 0.3 0.35 0.7 0.6)" 0.5; }
differ() { png diff "$logs/$1.png" "$logs/$2.png" $3; }  # differ A B "x0 y0 x1 y1": % of the region
at() { grep -oE "$1.* at [0-9.]+ s" "$logs/$sess.lxkrun.log" | head -1 | grep -oE '[0-9.]+ s$' | cut -d' ' -f1; }
# marks NAME: seconds and frames between the marks NAME-a and NAME-b -> $secs $frames $fps
marks() {
	i=0; until grep -q "mark $1-b t=" "$logs/$sess.lxkrun.log" || [ $i = 150 ]; do sleep 0.2; i=$((i+1)); done
	set -- $(grep -E "mark $1-[ab] t=" "$logs/$sess.lxkrun.log" | tail -2 | sed -E 's/.* t=([0-9.]+) frames=([0-9]+).*/\1 \2/')
	secs=$(awk "BEGIN { printf \"%.2f\", ${3:-0} - ${1:-0} }"); frames=$((${4:-0} - ${2:-0}))
	fps=$(awk "BEGIN { printf \"%.0f\", ($secs > 0 ? $frames / $secs : 0) }")
}
login() {  # the lock screen: swipe up, PIN
	input "swipe $((W/2)) $((H-200)) $((W/2)) 200 250"; input "sleep 1.5"; [ -n "${1:-}" ] && shot $1
	input "type ${2:-147147}"; input "key Return"; input "sleep 3"
}
overview() { input "swipe $((W/2)) $((H-6)) $((W/2)) $((H/4)) 300"; input "sleep 1.5"; }
panel() { input "swipe $((W/2)) 8 $((W/2)) 1100 300"; input "sleep 1.5"; }
nopanel() { input "swipe $((W/2)) $((H-40)) $((W/2)) 200 250"; input "sleep 1"; }
windows() { g 15 "wlrctl toplevel list"; }

# A guest that runs wild takes the whole machine with it, logs included: stop everything first, and say what it was
[ -n "${LXKRUN:-}" ] || ( n=0; while sleep 5; do
	n=$((n+5)); procs=$(pgrep -f lxkrun | wc -l | tr -d ' '); kb=$(du -sk "$logs" | cut -f1); disk=$(df -k "$w" | awk 'END { print $4 }')
	swap=$(sysctl -n vm.swapusage | sed -E 's/.*used = ([0-9]+).*/\1/'); why=
	[ $((n % 20)) = 0 ] && echo "$n s: $procs processes, logs $kb KB, disk free $disk KB, swap $swap MB, load $(sysctl -n vm.loadavg)" >> "$logs/watch.txt"
	[ $n -gt 1300 ] && why="too long"; [ "$procs" -gt 350 ] && why="$procs processes"; [ "$kb" -gt 1500000 ] && why="logs of $kb KB"
	[ "$disk" -lt 1500000 ] && why="disk full"; [ "${swap:-0}" -gt 5000 ] && why="swap $swap MB"
	[ -z "$why" ] && continue
	echo "FAIL watchdog: $why, everything stopped"; tail -4 "$logs/watch.txt"; ps -axo pid,rss,time,args | sort -k2 -rn | head -8 | cut -c1-120
	f=$(ls -t "$logs"/*.lxkrun.log | head -1); echo "$f:"; grep -v ' arena ' "$f" | tail -25 | cut -c1-200
	pkill -9 -f lxkrun; for f in "$logs"/*.log; do tail -c 20000000 "$f" > "$w/t" && cp "$w/t" "$f"; done; kill -9 $$; exit
done ) & dog=$!

# --- phoc alone with a simple client, both renderers
if part phoc; then for r in pixman gles2; do
	[ $r = gles2 ] && [ -z "${LXK_ANGLE:-}" ] && { echo "SKIP phoc-gles2 (no LXK_ANGLE)"; continue; }
	rm -f "$root/tmp/foot-up" "$root/tmp/foot-typed"
	session phoc-$r "mkdir -p /tmp/xdg && chmod 700 /tmp/xdg; export XDG_RUNTIME_DIR=/tmp/xdg LIBSEAT_BACKEND=noop \
		WLR_BACKENDS=drm,libinput WLR_RENDERER=$r GDK_BACKEND=wayland; \
		exec dbus-run-session -- phoc -C /etc/phosh/phoc.ini -E 'foot sh /opt/phosh/foot.sh' > /tmp/phosh.log 2>&1"
	waitf 120 /tmp/foot-up; check $? phoc-$r-client "foot starts under phoc"
	sleep 2; draws phoc-$r 30 0 0 1 1; check $? phoc-$r-draws "a frame with content ($(png flat "$logs/phoc-$r.png" 0 0 1 1 2>&1)%)"
	input "type typed-in-foot"; input "key Return"
	waitf 20 /tmp/foot-typed && [ "$(cat "$root/tmp/foot-typed")" = typed-in-foot ]
	check $? phoc-$r-keyboard "injected keys reach the client ($(cat "$root/tmp/foot-typed" 2>/dev/null))"
	end_session; rm -f "$root/tmp/phosh.log"
done; fi

# --- a login without the desktop: greetd, PAM, elogind
if part login; then
	session login 'sh /opt/phosh/login.sh > /tmp/login.all 2>&1; echo $? > /tmp/login.rc; sleep 60'
	waitf 60 /tmp/login.rc; out=$(cat "$root/tmp/login.all" 2>/dev/null)
	echo "$out" | grep -q '^XDG_RUNTIME_DIR=/run/user/1000' && echo "$out" | grep -q '^writable' && echo "$out" | grep -q '^Active=yes'
	check $? login "greetd and PAM open a session of elogind's: $(echo "$out" | grep -E '^(XDG_S|Name|Class|State|Seat|Active|0::)' | tr '\n' ' ')"
	end_session; for f in messages login.elogind login.greetd login.all; do cp "$root/tmp/$f" "$logs/$f.txt" 2>/dev/null; done
	if ! echo "$out" | grep -q '^Active=yes'; then  # once more with every syscall logged
		echo "$out" | head -20; tail -25 "$logs/messages.txt" | cut -c1-250; grep -vE 'Controller|sd-device|Registering bus' "$logs/login.elogind.txt" | tail -40 | cut -c1-250
		session login-trace 'TRACE="env LXK_STRACE=1" sh /opt/phosh/login.sh > /tmp/login.all 2>&1; sleep 60'; waitf 60 /tmp/login.elogind; sleep 25; end_session
		parts=; echo "the parts after it need a login: not run"
	fi
fi

# --- the stock session
stock_session() {
session phosh 'exec sh /opt/phosh/root.sh'
locked lock 90; check $? phosh-draws "first frame at $(at 'present #1 ') s, a clock on the lock screen after $(($(date +%s) - start)) s"
g 60 'echo up; env | grep -E "^(XDG|WAYLAND|DBUS|DESKTOP|DISPLAY)" | sort'; env=$out
check $rc session-up "gnome-session has started the autostart programs"
if [ $rc != 0 ]; then
	gr 20 'ps -eo pid,ppid,user,stat,time,args; tail -40 /tmp/phosh.log; loginctl'; echo "$out" | cut -c1-200
	grep -v ' arena ' "$logs/phosh.lxkrun.log" | tail -30 | cut -c1-250; end_session; return
fi
gr 20 'loginctl --no-legend; for s in $(loginctl --no-legend | awk "{ print \$1 }"); do loginctl show-session $s; done; ps -eo pid,ppid,user,stat,rss,args'
echo "$env" > "$logs/session.txt"; echo "$out" >> "$logs/session.txt"
echo "$out" | grep -q '^Type=wayland' && echo "$out" | grep -q '^State=active' && echo "$out" | grep -q '^Seat=seat0' && echo "$out" | grep -q '^Class=user'
check $? login1-session "elogind has the user's session: $(echo "$out" | grep -E '^(Name|Type|Class|State|Seat|Service)=' | tr '\n' ' ')"
missing=; for p in phoc gnome-session-binary phosh squeekboard gnome-keyring-daemon at-spi-bus-launcher feedbackd dconf-service polkitd upowerd \
	gsd-a11y-settings gsd-color gsd-datetime gsd-housekeeping gsd-keyboard gsd-media-keys gsd-power gsd-print-notifications gsd-rfkill \
	gsd-screensaver-proxy gsd-sharing gsd-smartcard gsd-sound gsd-usb-protection gsd-wwan; do
	echo "$out" | grep -qE "(^| |/)$p( |\$)" || missing="$missing $p"
done
[ -z "$missing" ]; check $? processes "everything the session has on real Linux runs (missing:${missing:- none})"
g 15 'gsettings set org.gnome.desktop.session idle-delay 0'  # stock: 60 s, then the screen goes off and locks (tested below)

q=$(png flat "$logs/lock.png" 0.3 0.85 0.7 1); ge "$q" 0.1; check $? lockscreen "the slide-up hint ($q%)"
login keypad; shot home
p=$(png flat "$logs/home.png" 0 0.12 0.7 0.25); ge "$p" 5; check $? unlock "the PIN unlocks: app grid ($p%)"
p=$(png flat "$logs/home.png" 0 0 1 0.035); ge "$p" 0.3; check $? top-bar "top strip is not flat ($p%)"

# open_app NAME WORD APPID SECONDS Y Y2: from the app grid by its search field (at height Y), as a person does; the first
# result is then at Y2 (the on-screen keyboard has pushed everything up)
open_app() {
	name=$1
	input "tap 900 $5"; input "sleep 0.7"; input "type $2"; input "sleep 1"; shot $name-search
	input "tap 172 $6"
	g 8 "until wlrctl toplevel list | grep -i '$3'; do sleep 0.3; done"; mapped=$rc; by=
	# go on without the tap all the same (a mouse pointer's click on a result does nothing at times, on real Linux too)
	[ $mapped = 0 ] || { by=" (by command, not by the tap)"; g $4 "gtk-launch $3 >/dev/null 2>&1; until wlrctl toplevel list | grep -i '$3'; do sleep 0.3; done"; mapped=$rc; }
	input "sleep 2.5"; shot $name
	[ $mapped = 0 ] && { [ -z "$by" ] || [ -n "${LXKRUN:-}" ]; }; check $? $name "opens from the app grid$by: $(echo "$out" | grep -i "$3" | head -1)"
}
input "tap 1194 492"; input "sleep 1"; shot all-apps  # Show All Apps: also those not made for phones
open_app console conso org.gnome.Console 60 145 292
input "type echo typed-in-console > /tmp/console-typed; id"; input "key Return"
waitf 30 /tmp/console-typed && grep -q typed-in-console "$root/tmp/console-typed"
check $? console-command "a typed command runs in gnome-console"
input "sleep 0.5"; shot console-typed
overview; shot overview
p=$(differ console-typed overview "0 0.1 1 0.9"); ge "$p" 5; check $? overview "swiping the home bar up shows the overview ($p%)"
open_app calculator calcu org.gnome.Calculator 60 862 731
input "type 6*7"; input "key Return"; input "sleep 1"; shot calculator-42
overview; shot overview2
g 40 "gtk-launch gtk3-demo >/dev/null 2>&1; until wlrctl toplevel list | grep -i gtk3-demo; do sleep 0.3; done"; input "sleep 2.5"; shot gtk3
[ $rc = 0 ]; check $? gtk3 "a GTK3 program (its launcher is not in the grid): $(echo "$out" | head -1)"
overview; shot overview3

# closing apps from the overview: the thumbnail thrown up
windows; n0=$(echo "$out" | grep -c .)
input "swipe $((W/2)) 500 $((W/2)) 20 200"; input "sleep 2"; shot closed1; windows; n1=$(echo "$out" | grep -c .)
input "swipe $((W/2)) 500 $((W/2)) 20 200"; input "sleep 2"; input "swipe $((W/2)) 500 $((W/2)) 20 200"; input "sleep 2"; shot closed3
windows; n3=$(echo "$out" | grep -c .)
[ $n1 -lt $n0 ] && [ $n3 = 0 ]; check $? close-apps "thumbnails thrown away close the apps ($n0, $n1, $n3 windows)"
sleep 2; gr 15 'ps -eo pid,user,stat,comm | grep -E "kgx|gnome-calc|gtk3-demo| Z"'
[ -z "$(echo "$out" | grep -v grep)" ]; check $? leftovers "their processes are gone ($(echo $out))"

# the panel: quick settings, sliders, notifications
g 10 'notify-send -a Suite "Hello from the guest" "A notification with some text"'; input "sleep 0.7"; shot banner
p=$(differ closed3 banner "0.3 0 0.7 0.15"); ge "$p" 3; check $? notification-banner "a notification slides in ($p%)"
panel; shot panel
p=$(differ home panel "0.1 0.05 0.9 0.4"); ge "$p" 5; check $? panel "swiping down from the top opens the panel ($p%)"
gr 10 'cat /sys/class/backlight/*/brightness; cat /sys/class/power_supply/BAT0/capacity; upower -i $(upower -e | grep -i bat | head -1) | grep -E "state|percentage"'
echo "info: brightness, battery: $(echo $out)"
nopanel; shot panel-closed
# the on-screen keyboard: typed with fingers into a terminal
open_app editor "text edi" org.gnome.TextEditor 60 145 292
input "tap $((W/2)) $((H/3))"; input "sleep 1.5"; shot osk
g 20 'dbus-send --session --print-reply --dest=sm.puri.OSK0 /sm/puri/OSK0 org.freedesktop.DBus.Properties.Get string:sm.puri.OSK0 string:Visible'
echo "$out" | grep -q 'boolean true'; check $? osk "squeekboard shows for a text field ($(echo "$out" | tail -1))"
# h i (row 2 key 6, row 1 key 8 of the keyboard in osk.png)
input "tap 1432 1290"; input "sleep 0.3"; input "tap 1793 1151"; input "sleep 0.3"; input "tap 1194 1569"; input "sleep 1"; shot osk-typed
p=$(differ osk osk-typed "0 0.08 0.1 0.2"); ge "$p" 0.3; check $? osk-types "its keys write into the editor ($p%)"
g 10 'pkill -f gnome-text-editor'; input "sleep 1"

# lock from the panel, unlock
panel; input "tap 71 71"; input "sleep 2.5"; shot locked
p=$(png flat "$logs/locked.png" 0.3 0.35 0.7 0.6); q=$(png flat "$logs/locked.png" 0 0.12 0.3 0.25)
g 10 'dbus-send --session --print-reply --dest=org.gnome.ScreenSaver /org/gnome/ScreenSaver org.gnome.ScreenSaver.GetActive'
ge "$p" 0.5 && ! ge "$q" 3; check $? lock "the lock button in the panel locks ($p%, $q%, $(echo "$out" | tail -1))"
# not before the first right one: it seems that gnome-keyring takes the first password it sees for a new login keyring
login "" 000000; sleep 1; shot wrong-pin; login; shot unlocked
p=$(png flat "$logs/wrong-pin.png" 0 0.12 0.7 0.25); ! ge "$p" 5; check $? wrong-pin "a wrong PIN does not unlock ($p%)"
p=$(png flat "$logs/unlocked.png" 0 0.12 0.7 0.25); ge "$p" 5; check $? unlock-again "and the PIN unlocks ($p%)"
# idle: the screen goes off and locks; a touch brings it back
g 15 'gsettings set org.gnome.desktop.session idle-delay 5'; input "sleep 22"; shot idle; input "tap 1194 834"; input "sleep 2"; shot woken
g 15 'gsettings set org.gnome.desktop.session idle-delay 0'
p=$(png flat "$logs/woken.png" 0.3 0.35 0.7 0.6); ge "$p" 0.5; check $? idle "after the idle delay the screen is locked, a touch wakes it ($p%)"
login

# services
gr 20 'busctl --no-legend list 2>/dev/null || dbus-send --system --print-reply --dest=org.freedesktop.DBus / org.freedesktop.DBus.ListNames'; echo "$out" > "$logs/system-bus.txt"
g 20 'dbus-send --session --print-reply --dest=org.freedesktop.DBus / org.freedesktop.DBus.ListNames'; echo "$out" > "$logs/session-bus.txt"
g 20 'gsettings set org.gnome.desktop.interface clock-format 12h && gsettings get org.gnome.desktop.interface clock-format'
echo "$out" | grep -q 12h; check $? settings-set "gsettings writes through dconf ($out)"
g 30 'timeout 20 gdbus call --session --dest org.freedesktop.portal.Desktop --object-path /org/freedesktop/portal/desktop --method org.freedesktop.portal.Settings.ReadOne org.freedesktop.appearance color-scheme'
echo "$out" | grep -q uint32; check $? portal "xdg-desktop-portal answers ($out)"
gr 30 'free -m; df -h /; ps -eo pid,ppid,user,stat,time,rss,args'; echo "$out" > "$logs/ps-full.txt"
alive; check $? session-alive "the session is still running"

# log out from the panel's power menu, then the greeter, and in again
panel; input "tap 2314 71"; input "sleep 1.5"; shot power-menu
g 10 'gnome-session-quit --logout --no-prompt'
gr 40 'i=0; while pgrep -x phosh >/dev/null && [ $i -lt 30 ]; do sleep 1; i=$((i+1)); done; pgrep -x phosh; pkill -f "agent.sh /tmp/agent\$"; i=0; until pgrep -x phrog || [ $i -ge 30 ]; do sleep 1; i=$((i+1)); done; sleep 3; loginctl --no-legend; ps -eo pid,user,stat,args | tail -n +2'
echo "$out" > "$logs/ps-greeter.txt"; input "sleep 3"; shot greeter
echo "$out" | grep -q '/phrog'; check $? logout "the session ends, the greeter comes ($(echo "$out" | grep -E 'greetd.*seat0|seat0.*greetd' | head -1))"
p=$(png flat "$logs/greeter.png" 0 0 1 1); ge "$p" 0.1; check $? greeter "it draws ($p%)"
# in again with the password: the shell comes up unlocked, and PAM has opened the keyring with it
input "swipe $((W/2)) $((H-200)) $((W/2)) 200 250"; input "sleep 2"; shot greeter-pin; input "type 147147"; input "key Return"
g 60 'echo secret | timeout 20 secret-tool store --label=suite suite key 2>&1; timeout 10 secret-tool lookup suite key'; r=$rc; o=$out
input "sleep 2"; shot second-login
p=$(png flat "$logs/second-login.png" 0 0.12 0.7 0.25); [ $r = 0 ] && ge "$p" 5; check $? greeter-login "the greeter logs in, the shell is unlocked ($p%)"
[ "$o" = secret ]; check $? keyring "gnome-keyring keeps a secret without asking ($(echo $o | cut -c1-150))"
end_session

# complaints: what the same session on real Linux does not say (phosh/known.txt: regular expressions)
sed -E 's/[0-9]{2}:[0-9]{2}:[0-9]{2}\.[0-9]+: ?//; s/([a-z-]+):[0-9]+\)/\1)/; s/\[[0-9]+\]//' "$logs/phosh.phosh.log" |
	grep -iE 'warning|critical|error|fail|could not|cannot|unable|denied|not found|not supported|unavailable' |
	grep -vE -f "$here/phosh/known.txt" | sort | uniq -c | sort -rn > "$logs/all-complaints.txt"
grep -vE -f "$here/phosh/gaps.txt" "$logs/all-complaints.txt" > "$logs/new-complaints.txt"
echo "-- known gaps of lxk (phosh/gaps.txt):"; grep -E -f "$here/phosh/gaps.txt" "$logs/all-complaints.txt" | cut -c1-200
echo "info: complaints the reference does not have: $(grep -c . "$logs/new-complaints.txt")"; head -20 "$logs/new-complaints.txt" | cut -c1-200
! grep -E 'login1|logind|libseat|dconf|sm\.puri|session bus|system_bus_socket|PolicyKit|UPower' "$logs/new-complaints.txt"
check $? services "none of them about the buses, logind, dconf, polkit, UPower or the on-screen keyboard"
}
part session && stock_session

# --- what it costs
if part cost; then for r in gles2 pixman; do
	echo "export WLR_RENDERER=$r" > "$root/opt/phosh/phoshdebug"
	session cost-$r 'exec sh /opt/phosh/root.sh'
	locked cost-lock-$r 90; g 60 'gsettings set org.gnome.desktop.session idle-delay 0; echo up'
	[ $rc = 0 ] || { fail cost-$r "no session"; end_session; continue; }
	login; shot cost-home-$r; sleep 5
	gr 45 'sh /opt/phosh/cpu.sh 20'; echo "cost $r: idle, ms of CPU per second:"; echo "$out" | head -12
	input "pids $w/pids"; gr 10 'ps -eo pid,comm'; echo "$out" > "$w/comm"
	if [ $r = gles2 ]; then  # what still works while nothing happens: host stacks
		sleep 1; for p in $(ps -axo pid,time,args | grep '[l]xkrun' | awk '{ print $1 }'); do echo "$p $(ps -o cputime= -p $p)"; done > "$w/t1"; sleep 10
		for p in $(cut -d' ' -f1 "$w/t1"); do echo "$p $(ps -o cputime= -p $p)"; done > "$w/t2"
		paste -d' ' "$w/t1" "$w/t2" | awk '{ split($2, a, "[:.]"); split($4, b, "[:.]"); print (b[1]*60+b[2]+b[3]/100) - (a[1]*60+a[2]+a[3]/100), $1 }' | sort -rn | head -4 |
			while read -r d p; do gp=$(awk -v p=$p '$1 == p { print $2 }' "$w/pids"); c=$(awk -v p="$gp" '$1 == p { print $2 }' "$w/comm")
				echo "  host $p = guest $gp $c: $d s in 10 s"; sample $p 3 -mayDie > "$logs/idle-$c-$gp.sample" 2>&1; done
		for p in $(cut -d' ' -f1 "$w/pids"); do footprint -p $p 2>/dev/null | grep -m1 -oE 'Footprint: [0-9.]+ [KMG]B' | sed "s/^/$p /"; done > "$w/fp"
		echo "cost: memory (footprint) per process:"
		while read -r p x v u; do gp=$(awk -v p=$p '$1 == p { print $2 }' "$w/pids"); echo "$v $u $(awk -v p="$gp" '$1 == p { print $2 }' "$w/comm")"; done < "$w/fp" |
			awk '{ m = $1 * ($2 == "KB" ? 1/1024 : $2 == "GB" ? 1024 : 1); all += m; n++; printf "%7.1f MB %s\n", m, $3 } END { printf "%7.1f MB all %d\n", all, n }' | sort -rn | tee "$logs/memory.txt" | head -14
	fi
	# frames while something moves: the overview's swipe, a long text dragged for 2 s
	for i in 1 2 3; do input "mark shell$i-a"; input "swipe $((W/2)) 8 $((W/2)) 1200 1000"; input "mark shell$i-b"; input "sleep 1"; nopanel; done; marks shell2
	echo "cost $r: panel pulled down for $secs s: $frames frames, $fps per second"
	g 10 'seq 1 20000 | sed "s/$/ the quick brown fox jumps over the lazy dog/" > /tmp/long.txt; (gnome-text-editor /tmp/long.txt >/dev/null 2>&1 &)'
	g 40 'until wlrctl toplevel list | grep -i texteditor; do sleep 0.3; done'; input "sleep 3"
	for i in 1 2 3; do input "mark scroll$i-a"; input "swipe $((W/2)) 1400 $((W/2)) 200 2000"; input "mark scroll$i-b"; input "sleep 1.5"; done; shot cost-scroll-$r; marks scroll2
	echo "cost $r: text scrolled for $secs s: $frames frames, $fps per second"; ge "$fps" 20; check $? scroll-$r "scrolling text: $fps frames per second"
	gr 20 'sh /opt/phosh/cpu.sh 6' & cp=$!; for i in 4 5; do input "swipe $((W/2)) 1400 $((W/2)) 200 2000"; input "swipe $((W/2)) 200 $((W/2)) 1400 2000"; done; wait $cp
	end_session
done; rm -f "$root/opt/phosh/phoshdebug"; fi

# --- ten starts in a row
if part starts; then
	ok=0; : > "$w/times"
	for k in 1 2 3 4 5 6 7 8 9 10; do
		session start$k 'exec sh /opt/phosh/root.sh'
		locked start$k 60; d=$?
		g 40 'echo up; pgrep -c gsd-'
		[ $d = 0 ] && [ $rc = 0 ] && ok=$((ok+1)) || { echo "start $k: draws $d, agent $rc"; grep -v ' arena ' "$logs/start$k.lxkrun.log" | tail -5 | cut -c1-200; }
		input "mark up$k-a"; input "mark up$k-b"; marks up$k
		echo "$(at 'present #1 ') $(grep -oE "mark up$k-a t=[0-9.]+" "$logs/$sess.lxkrun.log" | cut -d= -f2) $(echo $out)" >> "$w/times"
		end_session; [ $k = 2 ] && [ $ok = 0 ] && break
		[ $k = 1 ] || rm -f "$logs/start$k.input" "$logs/start$k-last.png"
	done
	echo "starts: seconds to the first frame, to a complete session, gsd processes:"; cat "$w/times"
	[ $ok = 10 ]; check $? starts "$ok of 10 starts in a row show the lock screen and a complete session"
fi

crash='fatal signal (4|5|6|7|8|11) |Segmentation fault|core dumped|\*\*:? *ERROR \*\*|-ERROR \*\*'
! { for f in "$logs"/*.lxkrun.log; do sed '/^\[suite\] end/,$d' "$f"; done; cat "$logs"/*.phosh.log; } 2>/dev/null | grep -E "$crash" | sort | uniq -c | head -20 | grep .
check $? crashes "no crash or fatal error in the logs"
echo "-- lxk's own complaints"
cat "$logs"/*.lxkrun.log "$logs"/*.phosh.log | grep '(unimplemented)' | sed -E 's/^\[lxk [0-9/]+\] ([^(]*\([0-9]+\)).* = (-?[0-9]+).*/unimplemented \1/' | sort | uniq -c | sort -rn | head -20
cat "$logs"/*.lxkrun.log "$logs"/*.phosh.log | grep -E '^\[lxk.*(conversion failed|fatal signal|signal [0-9]+ to guest handler: addr|not available|mapping failed)' | sed -E 's/^\[lxk [0-9/]+\]//' | sort | uniq -c | sort -rn | head -20 | cut -c1-300

{ kill $dog; wait $dog; } 2>/dev/null
echo "phosh: $npass passed, $nfail failed in $(($(date +%s) - start))s${failed:+:$failed}"
hdiutil detach -quiet -force "$w/mnt" 2>/dev/null
rm -rf "$w"
[ $nfail = 0 ]
