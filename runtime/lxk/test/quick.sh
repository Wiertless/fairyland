#!/bin/sh
# Runs SCRIPT (quick.yml: .github/quick.sh) with a converted rootfs ready. Usage: sh test/quick.sh ROOT.tar SCRIPT LOGS
# The script (sh, sourced; it may also run host commands) has:
#   g SECONDS CMD...      a guest command (by its full path): its output, stderr and exit code in the log
#   gt SECONDS CMD...     the same with every syscall logged, to LOGS/N.trace (the log says which)
#   tests NAME...         guest tests (runtime/lxk/test/guest): PASS or FAIL each
#   again N CMD...        N times (g, tests, ...), to catch what fails now and then
#   apps NAME...          suites of test/apps.sh, in this rootfs (their packages: quick.env)
#   $run $root $cache     lxkrun, the guest's / and the image cache;  $LOGS: files put there are uploaded
# What does not end in time is sampled (LOGS/N.sample: the host stacks of every guest process), then killed; crash
# reports of lxkrun are kept too.
set -u
here=$(cd "$(dirname "$0")" && pwd); run=$here/lxkrun
tar=${1:?usage: quick.sh ROOT.tar SCRIPT LOGS}; script=$(cd "$(dirname "$2")" && pwd)/$(basename "$2"); LOGS=$3
mkdir -p "$LOGS"; LOGS=$(cd "$LOGS" && pwd)
w=$(mktemp -d /tmp/lxq.XXXXXX); root=$w/root; cache=$w/cache
hdiutil create -quiet -size 12g -type SPARSE -fs "Case-sensitive APFS" -volname lxquick "$w/disk" && mkdir "$w/mnt" &&
  hdiutil attach -quiet -nobrowse -mountpoint "$w/mnt" "$w/disk.sparseimage" && root=$w/mnt/root
mkdir "$root"; "$run" --untar "$tar" "$root" || exit 1
mkdir -p "$root/opt" && cp -R "$here/apps" "$root/opt/apps"
fail=0; n=0
limited() {  # SECONDS CMD...: stdout to $w/out, stderr to $w/err, rc in $rc (124: did not end)
  lim=$1; shift
  LIM=$lim SAMPLE=$LOGS/$n.sample perl -e '$p = fork; if (!$p) { setpgrp(0, 0); exec @ARGV; exit 127 }
    $SIG{ALRM} = sub {
      system("for i in \$(pgrep -f lxkrun | head -12); do echo \"## \$i\"; sample \$i 1 -mayDie 2>&1; done > \"$ENV{SAMPLE}\"");
      kill "KILL", -$p; waitpid($p, 0); exit 124 };
    alarm $ENV{LIM}; waitpid($p, 0); exit($? & 127 ? 128 + ($? & 127) : $? >> 8)' "$@" >"$w/out" 2>"$w/err"; rc=$?
  pkill -9 -f lxkrun 2>/dev/null
}
g() {
  n=$((n+1)); s=$1; shift
  echo "== $n: $*" | cut -c1-300
  t0=$(perl -MTime::HiRes=time -e 'printf "%.3f", time')
  limited "$s" "$run" ${TRACE:-} "$root" "$cache" "$@"
  t1=$(perl -MTime::HiRes=time -e 'printf "%.3f", time')
  cp "$w/out" "$LOGS/$n.out"; cp "$w/err" "$LOGS/$n.err"
  tail -n "${LINES_OUT:-200}" "$w/out" | cut -c1-400
  grep -vE '^\[lxk\] (arena|lxconv)' "$w/err" | tail -n "${LINES_ERR:-40}" | cut -c1-400 | sed 's/^/! /'
  echo "== $n: rc $rc, $(echo "$t1 $t0" | awk '{printf "%.2f", $1 - $2}') s$([ $rc = 124 ] && echo ", did not end: $n.sample")"
  return $rc
}
gt() { TRACE=-s; LINES_ERR=0 g "$@"; r=$?; TRACE=; mv "$LOGS/$n.err" "$LOGS/$n.trace"; echo "== $n: calls in $n.trace"; return $r; }
tests() {
  for i in "$@"; do
    n=$((n+1)); limited 60 "$run" "$root" "$cache" "/opt/lxtest/$i"
    if [ $rc = 0 ]; then echo "PASS $i: $(tail -1 "$w/out" | cut -c1-200)"
    else
      echo "FAIL $i (rc $rc, $n)"; fail=1; cp "$w/out" "$LOGS/$n.$i.out"; cp "$w/err" "$LOGS/$n.$i.err"
      tail -8 "$w/out" | cut -c1-300; tail -15 "$w/err" | cut -c1-300 | sed 's/^/! /'
    fi
  done
}
again() { k=$1; shift; while [ "$k" -gt 0 ]; do "$@"; k=$((k-1)); done; }
apps() { GITHUB_WORKSPACE=$LOGS sh "$here/apps.sh" "$tar" "$@" || fail=1; }
. "$script"
cp ~/Library/Logs/DiagnosticReports/lxkrun* "$LOGS/" 2>/dev/null && echo "crash reports: $(ls "$LOGS" | grep -c '\.ips$')"
echo "quick: done, fail=$fail"
exit $fail
