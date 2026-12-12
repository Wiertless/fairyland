#!/bin/sh
# lxconv + harness tests (run in the dev toolbox). Needs clang/lld (aarch64 target) and qemu-aarch64-static.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../../..
out=${TMPDIR:-/tmp}/lxconv-test; mkdir -p "$out"
make -s -C "$here/.." lxconv
make -s -C "$root/runtime/harness" lxharness
lx=$here/../lxconv; h=$root/runtime/harness/lxharness; q=qemu-aarch64-static
fail=0
clang --target=aarch64-linux-gnu -march=armv8.1-a -nostdlib -static -fuse-ld=lld -o "$out/sites" "$here/sites.S"
"$lx" "$out/sites" "$out/sites.lx"
"$lx" -q "$out/sites" "$out/sites.lx2"; cmp "$out/sites.lx" "$out/sites.lx2" || { echo "FAIL: output not deterministic"; fail=1; }
for args in "" "--stomp=50"; do
  if r=$($q "$h" $args "$out/sites.lx" 2>&1); then echo "PASS sites $args: $r"; else echo "FAIL sites $args (exit $?): $r"; fail=1; fi
done
# Negative control: the unconverted binary under stomp must break (proves the stomper works).
if $q "$h" --stomp=50 "$out/sites" >/dev/null 2>&1; then echo "WARN: stomp did not break the unconverted binary"; fi
for b in "$@"; do  # extra static binaries: run.sh /path/to/busybox.static ...
  n=$(basename "$b"); n=${n%.static}; "$lx" -q "$b" "$out/$n"
  for args in "" "--stomp"; do
    if r=$($q "$h" $args "$out/$n" echo hello 2>&1); then echo "PASS $(basename "$b") $args: $r"; else echo "FAIL $(basename "$b") $args: $r"; fail=1; fi
  done
done
exit $fail
