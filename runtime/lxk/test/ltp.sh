#!/bin/sh
# The Linux Test Project on lxk (macOS arm64), compared with a real Linux. Several little systems run at once, each with
# a root of its own; each takes batches of tests from one list and runs them with ltp/ltprun.
# Usage: sh test/ltp.sh ROOT.tar REFERENCE OUT [PATTERN...]     (ROOT.tar has /opt/ltp: ltp/build.sh, rootfs/mkroot.sh)
#        sh test/ltp.sh --reference LTPDIR OUT [PATTERN...]     the same tests, unconverted, on this Linux: needs docker or
#                                                               podman; LTPDIR is what build.sh made (its opt/ltp)
# PATTERN: only tests whose name matches. LTP_JOBS: systems at once (4). LTP_SECONDS: no new batch after that (2400).
# OUT/results has a line per test (ltprun.c), OUT/log/ the output of those that did not pass, OUT/lxk/ lxk's messages.
set -u
here=$(cd "$(dirname "$0")" && pwd); run=$here/lxkrun; t0=$(date +%s)
native=
if [ "$1" = --reference ]; then native=1; shift; ltp=$1; ref=; out=$2; shift 2
else tar=$1; ref=$2; out=$3; shift 3; fi
jobs=${LTP_JOBS:-4}; limit=60; idle=100; size=20
w=$(mktemp -d /tmp/lxl.XXXXXX)  # short: unix socket paths
mkdir -p "$out/log" "$out/lxk" "$w/todo"; out=$(cd "$out" && pwd); : > "$out/results"
# the same surroundings for both: tests that want a filesystem of their own get tmpfs, long ones run shorter
env="LTP_SINGLE_FS_TYPE=tmpfs LTP_DEV_FS_TYPE=tmpfs LTP_RUNTIME_MUL=0.2 LTP_TIMEOUT_MUL=0.6 KCONFIG_SKIP_CHECK=1"

if [ -n "$native" ]; then
  engine=${FAIRY_ENGINE:-$(command -v docker || command -v podman)} || exit 1
  cp "$ltp/list" "$w/all"
else
  mkdir "$w/r1" && "$run" --untar "$tar" "$w/r1" || exit 1  # the app's importer: owners, set-id
  cp "$w/r1/opt/ltp/list" "$w/all"; cp "$w/r1/opt/ltp/groups" "$out/groups"
fi

# what is left of the list after the skip list and the patterns, in batches. What Linux does not pass does not count, so
# it is not run on lxk
set -f; skips=$(grep -v '^#' "$here/ltp/skip"); only=$*; set +f
while read -r name cmd; do
  set -f
  for p in $skips; do case $name in $p) name=; break;; esac; done
  if [ -n "$name" ] && [ -n "$only" ]; then
    hit=; for p in $only; do case $name in $p) hit=1;; esac; done; [ -n "$hit" ] || name=
  fi
  set +f
  [ -z "$name" ] || echo "$name $cmd"
done < "$w/all" > "$w/list"
cut -d' ' -f1 "$w/list" > "$out/names"
if [ -z "$native" ] && [ -s "$ref" ]; then
  awk 'FNR == NR { if ($2 != "0") bad[$1] = 1; next } !($1 in bad)' "$ref" "$w/list" > "$w/l"; mv "$w/l" "$w/list"
fi
split -l $size -a 3 "$w/list" "$w/todo/b"
echo "ltp: $(wc -l < "$w/list" | tr -d ' ') tests, $jobs at a time"

# watched NOW-FILE LOG CMD...: ends CMD and its process group once NOW-FILE has not changed for $idle seconds (counted,
# not told by the clock: some test may set that)
watched() {
  now=$1; log=$2; shift 2
  perl -MPOSIX=:sys_wait_h -e '$f = shift; $idle = 5 * shift; $p = fork; if (!$p) { setpgrp(0, 0); exec @ARGV; exit 127 }
    for ($n = 0; waitpid($p, WNOHANG) == 0; $n++) { select(undef, undef, undef, 0.2);
      if (open F, $f) { $t = <F>; close F; if ($t ne $was) { $was = $t; $n = 0 } }
      if ($n > $idle) { kill "KILL", -$p; waitpid($p, 0); exit 124 } } exit($? & 127 ? 128 + ($? & 127) : $? >> 8)' \
    "$now" $idle "$@" </dev/null >>"$log" 2>&1
}

worker() {
  i=$1
  if [ -n "$native" ]; then d=$w/d$i; mkdir -p "$d" "$w/t$i"; chmod 1777 "$w/t$i"
  else
    root=$w/r$i; d=$root/ltp
    [ -d "$root" ] || { mkdir "$root"; "$run" --untar "$tar" "$root" || return; }
    mkdir -p "$d"
  fi
  for b in "$w"/todo/b*; do
    [ $(($(date +%s) - t0)) -lt "${LTP_SECONDS:-2400}" ] || return
    mv "$b" "$d/list" 2>/dev/null || continue  # another worker has it
    n=$(basename "$b"); k=0
    while [ -s "$d/list" ]; do
      k=$((k+1)); o=$n.$k; mkdir "$d/$o"  # (docker's files are root's: a new directory each time)
      if [ -n "$native" ]; then
        # /tmp on the host's disk; /boot: LTP reads the kernel's configuration
        watched "$d/$o/now" "$out/lxk/$n" $engine run --rm --privileged --security-opt label=disable --name "ltp-ref-$$-$i" \
          -v /boot:/boot:ro -v "$ltp:/opt/ltp:ro" -v "$d:/ltp" -v "$w/t$i:/tmp" "${ALPINE_IMAGE:-public.ecr.aws/docker/library/alpine}:3.25" \
          /opt/ltp/ltprun -t $limit $env /ltp/list "/ltp/$o"; rc=$?
        [ $rc = 124 ] && $engine rm -f "ltp-ref-$$-$i" >/dev/null 2>&1
      else
        watched "$d/$o/now" "$out/lxk/$n" "$run" "$root" "$w/c$i" /opt/ltp/ltprun -t $limit $env /ltp/list "/ltp/$o"; rc=$?
        pkill -9 -f "lxkrun --fork-child $root " 2>/dev/null
      fi
      cat "$d/$o/results" >> "$out/results" 2>/dev/null
      cp "$d/$o/log/"* "$out/log/" 2>/dev/null
      # the system died (or stood still) in the middle: note the test, go on after it
      now=$(cat "$d/$o/now" 2>/dev/null); [ -n "$now" ] || break
      printf '%s\tdead\t0\t0\t0\t0\t0\tthe whole system ended (rc %s)\n' "$now" $rc >> "$out/results"
      tail -n +$(($(cat "$d/$o/results" 2>/dev/null | wc -l) + 2)) "$d/list" > "$d/rest"; mv "$d/rest" "$d/list"
    done
  done
}
i=0
while [ $i -lt "$jobs" ]; do i=$((i+1)); worker $i & done
wait
echo "ltp: $(wc -l < "$out/results" | tr -d ' ') results in $(($(date +%s) - t0)) s"
rm -rf "$w" 2>/dev/null
[ -s "$out/results" ] || exit 1
[ -n "$native" ] && exit 0
python3 -I "$here/ltp/compare.py" "$ref" "$out"
