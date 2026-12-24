#!/bin/bash
# Everything that waits for the iPad (docs/IPAD_TESTS.md) in one go, unattended: iPad plugged in and unlocked, in the
# `dev` toolbox, from the checkout that has the signing key.
#   bash ipad.sh [PART...]    parts, in this order: install root guest apps bench phosh sound suspend crashes
#                             default: all but root (root replaces the guest's files; it saves /root and /home first)
#   ROOT_TAR=FILE             the rootfs for `root`; without it the newest one the workflow ipad-root built
#   ONLY="name ..."           guest tests or suites to run, instead of all
# Results: ~/.cache/fairyland/ipad/DATE/report.md. What kills the app is noted, the app started again, and the rest runs.
# IPAD_FAKE=CONTAINER: a podman container (Alpine, tests in /opt/lxtest) stands in for the iPad, to test this script.
set -u
cd "$(dirname "$0")" || exit 1
P=$HOME/.local/opt/pmd3/bin/pymobiledevice3
BID=XTL-5A3NP8G3SM.com.fairyland.spikes
here=$PWD; repo=$(cd ../.. && pwd)
out=$HOME/.cache/fairyland/ipad/$(date +%Y-%m-%d_%H%M); mkdir -p "$out"
res=$out/results.tsv; : > "$res"
parts=${*:-install guest apps bench phosh sound suspend crashes}
note() { printf '%s\t%s\t%s\t%s\n' "$1" "$2" "$3" "${4:-}" >> "$res"; echo "[$1] $2: $3 ${4:-}" | cut -c1-220; }
has() { case " $parts " in *" $1 "*) return 0;; esac; return 1; }

# ---- the device: a guest shell (gsh reads stdin), is the app alive, start it again
if [ -n "${IPAD_FAKE:-}" ]; then
	pod() { if command -v podman >/dev/null; then podman "$@"; else flatpak-spawn --host podman "$@"; fi; }
	gsh() { timeout "${T:-60}" flatpak-spawn --host podman exec -i "$IPAD_FAKE" sh -c "$*"; }
	alive() { gsh true; }
	restart() { pod start "$IPAD_FAKE" >/dev/null; sleep 1; }
	shot() { :; }
else
	gsh() { timeout "${T:-60}" bash devssh.sh "$@"; }
	alive() { T=15 gsh true </dev/null >/dev/null 2>&1; }
	# (types dropbear's start into the app's terminal; a new rootfs has no key yet: --setup)
	restart() { pkill -f 'usbmux forward 2222' 2>/dev/null; timeout 120 bash devssh.sh --start </dev/null >/dev/null 2>&1; sleep 3; }
	shot() { timeout 30 "$P" developer dvt screenshot "$out/$1.png" </dev/null >/dev/null 2>&1 && echo "screenshot $out/$1.png"; }
fi
up() {  # until the guest answers; $1: how often to start the app for that
	local i
	for i in $(seq "${1:-3}"); do alive && return 0; echo "guest does not answer, starting the app ($i)"; restart; done
	alive
}

# ---- tests in the guest: a list NAME|SECONDS|PATTERN|COMMAND; they run detached from ssh, one after the other, and
# note what they do in a file, so that a crash of the app costs one test and not the rest
cat > "$out/runner.sh" <<'E'
cd /root/ipad || exit 1
while IFS='|' read -r name secs want cmd <&3; do
  grep -q "^DONE $name " results && continue
  if grep -q "^RUN $name$" results; then echo "DONE $name CRASH the app or the guest ended here" >> results; continue; fi
  echo "RUN $name" >> results; sync
  t0=$(date +%s)
  timeout -s KILL "$secs" sh -c "$cmd" > "log/$name" 2>&1 </dev/null; rc=$?
  dt=$(($(date +%s) - t0))
  if [ $rc = 0 ] && grep -qE "$want" "log/$name"; then echo "DONE $name PASS ${dt}s" >> results
  elif [ $rc = 137 ] && [ $dt -ge "$secs" ]; then echo "DONE $name HANG after ${dt}s" >> results
  else echo "DONE $name FAIL rc=$rc ${dt}s: $(grep -aE 'FAIL|error|rror:' "log/$name" | tail -3 | tr '\n|' '  ' | cut -c1-300)" >> results; fi
  sync
done 3< list
echo END >> results
E
run_list() {  # PART, the list on stdin
	local part=$1 seen=0 idle=0 n last cur crashes=0
	cat > "$out/$part.list"
	[ -s "$out/$part.list" ] || { note "$part" - SKIP "nothing to run"; return; }
	up || { note "$part" - FAIL "no connection to the guest"; return 1; }
	gsh 'rm -rf /root/ipad; mkdir -p /root/ipad/log; cat > /root/ipad/list' < "$out/$part.list"
	gsh 'cat > /root/ipad/runner.sh; : > /root/ipad/results' < "$out/runner.sh"
	start='cd /root/ipad && (setsid sh runner.sh >/dev/null 2>&1 </dev/null &)'
	gsh "$start" </dev/null
	while :; do
		sleep 4
		if ! T=20 gsh 'cat /root/ipad/results' </dev/null > "$out/$part.now" 2>/dev/null; then
			idle=$((idle + 1))
			[ $idle -lt 3 ] && continue
			crashes=$((crashes + 1)); idle=0
			[ $crashes -gt 40 ] && { note "$part" - FAIL "gave up after 40 restarts"; return 1; }
			up 5 || { note "$part" - FAIL "the app does not come back"; return 1; }
			gsh "$start" </dev/null
			continue
		fi
		idle=0
		n=$(grep -c '^DONE' "$out/$part.now")
		if [ "$n" -gt $seen ]; then
			grep '^DONE' "$out/$part.now" | tail -n +$((seen + 1)) | while read -r _ name r d; do note "$part" "$name" "$r" "$d"; done
			seen=$n
		fi
		grep -q '^END' "$out/$part.now" && break
	done
	mkdir -p "$out/$part"; gsh 'cd /root/ipad/log && tar -cf - .' </dev/null 2>/dev/null | tar -xf - -C "$out/$part"
	echo "[$part] $(grep -c ' PASS ' "$out/$part.now") of $n passed"
}
only() { [ -z "${ONLY:-}" ] && return 0; case " $ONLY " in *" $1 "*) return 0;; esac; return 1; }

# ---- parts
if [ -z "${IPAD_FAKE:-}" ]; then
	[ -e /run/usbmuxd ] || sudo ln -sf /run/host/run/usbmuxd /run/usbmuxd
	timeout 20 "$P" usbmux list </dev/null 2>/dev/null | grep -q '"Identifier"' || { echo "no iPad: plug it in and unlock it"; exit 1; }
	timeout 120 "$P" mounter auto-mount </dev/null >/dev/null 2>&1
	timeout 20 "$P" lockdown info </dev/null 2>/dev/null | grep -E '"(ProductType|ProductVersion|BuildVersion)"' | tr -d ' ",' > "$out/device"
	if has install; then
		[ -s Sources/SpikeKit/Resources/dev.p12 ] || { echo "no signing key here (dev.p12): run this in the main checkout"; exit 1; }
		if DEVLOOP_OUT=$out timeout 1800 bash devloop.sh TERM 5 > "$out/install.log" 2>&1; then note install app PASS "$(git rev-parse --short HEAD)"
		else note install app FAIL "$(tail -2 "$out/install.log" | tr '\n' ' ')"; exit 1; fi
	fi
fi

if has root; then
	tar=${ROOT_TAR:-}
	if [ -z "$tar" ]; then
		run=$(cd "$repo" && gh run list -w ipad-root -s success -L 1 --json databaseId -q '.[0].databaseId')
		[ -n "$run" ] || { echo "no rootfs: ROOT_TAR=FILE, or push to the branch ipad-root and wait"; exit 1; }
		(cd "$repo" && rm -rf "$out/dl" && gh run download "$run" -n root-ipad -D "$out/dl") && xz -d "$out/dl/root-ipad.tar.xz"
		tar=$out/dl/root-ipad.tar
	fi
	[ -s "$tar" ] || { echo "no $tar"; exit 1; }
	if alive; then T=600 gsh 'tar -czf - /root /home /etc/apk/world 2>/dev/null' </dev/null > "$out/guest-home.tar.gz"; echo "saved the guest's /root and /home: $out/guest-home.tar.gz"; fi
	cp "$tar" "$out/root-ios.tar"
	DEVLOOP_OUT=$out DEVLOOP_PUSH="$out/root-ios.tar:Documents/root-ios.tar" timeout 1800 bash devloop.sh TERM 20 --no-install > "$out/root.log" 2>&1
	rm -f "$out/root-ios.tar"
	ok=; t0=$(date +%s)
	while [ $(($(date +%s) - t0)) -lt 900 ]; do
		(cd "$out" && timeout 60 "$P" apps pull "$BID" Documents/spike.log . </dev/null >/dev/null 2>&1)
		tail -200 "$out/spike.log" | grep -aqE 'extracted [0-9]+ files|FAIL untar' && { ok=1; break; }
		sleep 15
	done
	note root import "$([ -n "$ok" ] && tail -200 "$out/spike.log" | grep -aq 'FAIL untar' && echo FAIL || echo ${ok:+PASS})" "$(tail -200 "$out/spike.log" | grep -aE 'extracted|FAIL untar' | tail -1)"
	timeout 300 bash devssh.sh --setup </dev/null
fi

if has guest; then
	# the plain lines of run.sh: t 'PATTERN' /opt/lxtest/NAME [ARGS]
	sed -nE "s,^t '([^']*)' +(/opt/lxtest/([a-z0-9_-]+)( [^'\"]*)?)\$,\3|60|\1|\2,p" "$repo/runtime/lxk/test/run.sh" |
		grep -vE '^(jit|suspend|snd|gles|gbm|wlegl)\|' | awk -F'|' '!d[$1]++' |
		while IFS='|' read -r n s w c; do only "$n" && echo "$n|$s|$w|$c"; done > "$out/l"
	{ cat "$out/l"; only gles && echo 'gles|60|^gles ok|/opt/lxtest/gles'; only gbm && echo 'gbm|60|^gbm ok|/opt/lxtest/gbm'; } | run_list guest
fi

if has apps; then
	up && (cd "$repo/runtime/lxk/test" && tar -cf - apps apps.sh) | gsh 'mkdir -p /opt/lxk-test && tar -xf - -C /opt/lxk-test'
	sed -nE 's/^t +([a-z0-9-]+) +([0-9]+) +.*/\1|\2/p' "$repo/runtime/lxk/test/apps.sh" |
		while IFS='|' read -r n s; do only "$n" && echo "$n|$((s * 3 + 120))|^PASS $n:|sh /opt/lxk-test/apps.sh --native $n"; done | run_list apps
fi

if has bench; then
	printf '%s\n' 'bench-sys|180|^bench |/opt/lxtest/bench sys' 'bench-proc|180|^bench |/opt/lxtest/bench proc' | run_list bench
	cat "$out"/bench/bench-* 2>/dev/null | grep '^bench '
fi

if has phosh && [ -z "${IPAD_FAKE:-}" ]; then
	if up && gsh 'command -v phosh >/dev/null || [ -x /usr/libexec/phosh ]' </dev/null; then
		gsh '(setsid startphosh >/dev/null 2>&1 </dev/null &)' </dev/null
		sleep 15; shot phosh-15s; sleep 30; shot phosh-45s
		gsh 'ps -o pid,comm,args; top -b -n 1 | head -20' </dev/null > "$out/phosh.ps" 2>&1
		gsh 'cat /tmp/phosh.log' </dev/null > "$out/phosh.log" 2>/dev/null
		if grep -q 'libexec/phosh' "$out/phosh.ps"; then note phosh session LOOK "runs; look at phosh-15s.png and phosh-45s.png"
		else note phosh session FAIL "phosh does not run: phosh.log"; fi
		gsh 'pkill phoc' </dev/null
	else note phosh session SKIP "not installed"; fi
fi

if has sound && [ -z "${IPAD_FAKE:-}" ]; then
	printf '%s\n' 'snd|60|^snd ok$|/opt/lxtest/snd' 'speaker-test|30|Time per period|speaker-test -c 2 -t sine -l 1' | run_list sound
	note sound speaker LISTEN "was a clean tone heard, left then right?"
fi

if has suspend && [ -z "${IPAD_FAKE:-}" ]; then
	for k in "" --keep; do
		timeout 600 bash suspend.sh $k 60 > "$out/suspend$k.log" 2>&1
		dead=$(grep -c DEAD "$out/suspend$k.log")
		note suspend "60s${k:+ with keep-running}" "$([ "$dead" = 0 ] && grep -q '^---' "$out/suspend$k.log" && echo PASS || echo LOOK)" "$dead kinds dead; suspend$k.log"
	done
fi

if has crashes && [ -z "${IPAD_FAKE:-}" ]; then
	mkdir -p "$out/crashes"; timeout 300 "$P" crash pull "$out/crashes" </dev/null >/dev/null 2>&1
	find "$out/crashes" -type f ! -name '*Fairy*' ! -name 'JetsamEvent*' -delete
	find "$out/crashes" -type f ! -newer "$out/runner.sh" -delete
	note crashes reports "$([ -n "$(find "$out/crashes" -type f)" ] && echo LOOK || echo PASS)" "$(find "$out/crashes" -type f | wc -l) new"
fi

{
	echo "# iPad run $(basename "$out")"; echo
	echo "Commit $(git rev-parse --short HEAD 2>/dev/null). $(cat "$out/device" 2>/dev/null | tr "\n" " ")"; echo
	awk -F'\t' '{ n[$1]++; if ($3 == "PASS") p[$1]++ } END { for (i in n) printf "- %s: %d of %d passed\n", i, p[i], n[i] }' "$res" | sort
	echo; echo "| Part | Test | Result | Detail |"; echo "|---|---|---|---|"
	awk -F'\t' '$3 != "PASS" { gsub(/\|/, "/", $4); printf "| %s | %s | %s | %s |\n", $1, $2, $3, $4 }' "$res"
	echo; echo "Passed: $(awk -F'\t' '$3 == "PASS" { printf "%s ", $2 }' "$res")"
} > "$out/report.md"
echo; cat "$out/report.md"; echo; echo "report: $out/report.md"
