#!/bin/sh
# Real packages on lxk (macOS arm64): runs test/apps/*.sh in a converted Alpine rootfs holding test/apps/packages.
# Usage: sh test/apps.sh ROOT.tar [--set 2] [NAME...]   or, on a real Alpine (as root, throwaway container: installs
# packages, writes /etc and /usr/share):  sh test/apps.sh --native [--set 2] [NAME...]  -- the same guest scripts, to
# check expectations. Set 2 is test/apps2 (more packages, more time), with set 1's helpers.
set -u
here=$(cd "$(dirname "$0")" && pwd); run=$here/lxkrun
arg=${1:?usage: apps.sh ROOT.tar|--native [--set 2] [NAME...]}; shift
set=; budget=1140 tlim=40  # seconds: 19 minutes for all, a traced run after a failure
if [ "${1:-}" = --set ]; then [ "$2" = 1 ] || { set=$2; budget=1500 tlim=90; }; shift 2; fi
src=$here/apps$set
only=$*
if [ "$arg" = --native ]; then
  apk add -q $(cat "$src/packages") || exit 1
  w=$(mktemp -d); chmod 755 "$w"; apps=$w/apps
else
  # a short path (unix socket paths) on a case-sensitive volume, as on iOS (perl and terminfo have names that
  # differ only in case)
  w=$(mktemp -d /tmp/lxa.XXXXXX); root=$w/root
  if [ "$(uname)" = Darwin ] && hdiutil create -quiet -size 12g -type SPARSE -fs "Case-sensitive APFS" -volname lxapps "$w/disk" &&
     mkdir "$w/mnt" && hdiutil attach -quiet -nobrowse -mountpoint "$w/mnt" "$w/disk.sparseimage"; then root=$w/mnt/root
  else echo "apps: no case-sensitive volume, using $w"; fi
  mkdir "$root"; "$run" --untar "$arg" "$root" || exit 1  # the app's importer: owners, set-id
  apps=$root/opt/apps
  cache=$w/cache
fi
mkdir -p "$apps" && cp "$here/apps/lib.sh" "$apps/" && cp -R "$src/." "$apps/"
fail=0; npass=0; nfail=0; failed=; start=$(date +%s)
# limited SECONDS CMD...: as in run.sh: output to $w/out, stderr to $w/err, the process group killed after SECONDS.
# $SAMPLE (CI): when nothing was printed for half a minute, the host stacks of the guest's processes, once per silence
limited() {
  lim=$1; shift
  perl -e '$s = shift; $o = shift; $p = fork; if (!$p) { setpgrp(0, 0); exec @ARGV; exit 127 }
    $end = time + $s; $quiet = time; $size = -1; $n = 0;
    while (!waitpid($p, 1)) {
      if (time >= $end) { kill "KILL", -$p; waitpid($p, 0); exit 124 }
      select undef, undef, undef, 0.05;
      if (-s $o != $size) { $size = -s $o; $quiet = time; $done = 0 }
      elsif ($ENV{SAMPLE} && !$done && $n < 3 && time - $quiet > 30) {
        $done = 1; $n++; $last = `tail -n 1 $o`;
        open F, ">>$ENV{SAMPLE}"; print F "#### nothing new for 30 s after: $last"; close F;
        system("for i in \$(pgrep -x lxkrun | tail -14); do sample \$i 1 -mayDie 2>&1; done >> \"$ENV{SAMPLE}\"") }
    } exit($? & 127 ? 128 + ($? & 127) : $? >> 8)' "$lim" "$w/out" "$@" >"$w/out" 2>"$w/err"; rc=$?
}
# t NAME SECONDS SCRIPT [ARGS...]: one guest script; passes if it exits 0 and no check printed FAIL
t() {
  name=$1; lim=$2; script=$3; shift 3
  [ -z "$only" ] || case " $only " in *" $name "*) ;; *) return ;; esac
  # the whole suite stays within its budget whatever hangs
  left=$((budget - ($(date +%s) - start)))
  if [ $left -lt 10 ]; then echo "FAIL $name (not run: suite out of time)"; nfail=$((nfail+1)); failed="$failed $name"; fail=1; return; fi
  [ $lim -lt $left ] || lim=$left
  t0=$(date +%s)
  if [ "$arg" = --native ]; then
    limited $lim env -i PATH=/usr/sbin:/usr/bin:/sbin:/bin HOME=/root TERM=xterm-256color LANG=C.UTF-8 /bin/sh "$apps/$script" "$@"
  else
    [ -z "${GITHUB_WORKSPACE:-}" ] || { l=$GITHUB_WORKSPACE/apps$set-logs; mkdir -p "$l"; export SAMPLE="$l/$name.sample"; }
    limited $lim "$run" "$root" "$cache" /bin/sh "/opt/apps/$script" "$@"; unset SAMPLE
    pkill -9 -f lxkrun 2>/dev/null  # servers and daemons that outlived the script
  fi
  dt=$(($(date +%s) - t0))
  echo "== $name (${dt}s)"
  if [ $rc = 0 ] && grep -q '^PASS ' "$w/out" && ! grep -q '^FAIL ' "$w/out"; then
    echo "PASS $name: $(grep -c '^PASS ' "$w/out") checks"; npass=$((npass+1))
  else
    [ $rc = 124 ] && echo "TIMEOUT after ${lim}s: the last RUN without a result hung"
    tail -150 "$w/out" | cut -c1-300
    echo "-- stderr"; grep -v 'lxconv: converted' "$w/err" | tail -40 | cut -c1-300
    echo "FAIL $name (rc $rc)"; nfail=$((nfail+1)); failed="$failed $name"; fail=1
    # CI keeps these: everything the test wrote, then what it asks lxk for (trace.sh)
    if [ -n "${GITHUB_WORKSPACE:-}" ] && [ "$arg" != --native ]; then
      cp "$w/out" "$l/$name.out"; cp "$w/err" "$l/$name.err"
      if grep -qsE "^($name|\*)\)" "$src/trace.sh"; then
        cp "$w/err" "$w/err1"; limited $tlim "$run" "$root" "$cache" /bin/sh /opt/apps/trace.sh $name; pkill -9 -f lxkrun 2>/dev/null
        cp "$w/out" "$l/$name.trace.out"; head -c 400000000 "$w/err" | gzip > "$l/$name.trace.gz"; mv "$w/err1" "$w/err"
      fi
    fi
  fi
  # lxk's own complaints, passing or not: missing syscalls, faults, files lxconv refused
  grep '(unimplemented)' "$w/err" | sed -E 's/^\[lxk [0-9/]+\] ([^(]*\([0-9]+\)).* = (-?[0-9]+).*/unimplemented \1/' | sort | uniq -c | sort -rn | head -10
  grep -E 'conversion failed|fatal signal|signal [0-9]+ to guest handler: addr|not available|mapping failed' "$w/err" | sort | uniq -c | head -5 | cut -c1-300
}
if [ -z "$set" ]; then
t bash     90 bash.sh
t tools    120 tools.sh
t archive  150 archive.sh
t make     60 make.sh
t git      150 git.sh
t perl     60 perl.sh
t sqlite   120 sqlite.sh
t python   180 python.sh
t mp-fork  150 python.sh fork
t mp-spawn 180 python.sh spawn
t mp-forkserver 180 python.sh forkserver
t venv     180 venv.sh
t net      120 net.sh
t ssh      180 ssh.sh
t tmux     90 tmux.sh
t node     180 node.sh
t cc       240 cc.sh
t postgres 240 postgres.sh
t nginx    90 nginx.sh
t redis    120 redis.sh
t dbus     120 dbus.sh
t svc      90 svc.sh
t users    180 users.sh
# sound.sh checks what lxkrun was given to play (LXK_WAV), from inside the guest
[ "$arg" = --native ] || { mkdir -p "$root/tmp/lxwav"; export LXK_WAV="$root/tmp/lxwav"; }
t sound    240 sound.sh
t apk      240 apk.sh  # last: upgrades busybox in the shared rootfs
else
t vim        150 vim.sh
t editors    180 editors.sh
t termapps   150 termapps.sh
t shells     150 shells.sh
t go         420 go.sh
t rust       300 rust.sh
t lang       90 lang.sh
t phpfpm     90 phpfpm.sh
# HotSpot generates its interpreter at run time: only JIT mode (a window of executable memory) can hold it
export LXK_JIT=64; t java 300 java.sh; unset LXK_JIT
t lisp       150 lisp.sh
t autoconf   360 autoconf.sh
t build      200 build.sh
t abuild     150 abuild.sh
t gitx       120 gitx.sh
t mariadb    240 mariadb.sh
t memcached  90 memcached.sh
t httpd      150 httpd.sh
t haproxy    90 haproxy.sh
t dns        60 dns.sh
t ftp        90 ftp.sh
t samba      150 samba.sh
t cups       180 cups.sh
t avahi      90 avahi.sh
t chrony     90 chrony.sh
t logs       150 logs.sh  # waits for crond's next minute
t supervisor 90 supervisor.sh
t watch      90 watch.sh
t mq         90 mq.sh
t media      240 media.sh
t office     400 office.sh
t crypto     150 crypto.sh
t backup     200 backup.sh
t sqlitex    120 sqlitex.sh
t apkup      180 apkup.sh
t login      150 login.sh
t polkit     120 polkit.sh
t elogind    90 elogind.sh
t containers 180 containers.sh
fi
echo "apps: $npass passed, $nfail failed in $(($(date +%s) - start))s${failed:+:$failed}"
[ "$arg" = --native ] || { hdiutil detach -quiet -force "$w/mnt" 2>/dev/null; }
rm -rf "$w"
exit $fail
