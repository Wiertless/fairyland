#!/bin/sh
# S4 input: Alpine's static busybox converted by lxconv for the iOS stub target. Run in the dev toolbox.
# Then: DEVLOOP_PUSH="$PWD/Vendor/s4-busybox.elf:Documents/s4-busybox.elf $PWD/Vendor/s4-sites.elf:Documents/s4-sites.elf" sh devloop.sh S4 20
set -eu
cd "$(dirname "$0")"
root=../..
make -s -C "$root/tools/lxconv" lxconv
v=$(curl -sfL https://dl-cdn.alpinelinux.org/alpine/edge/main/aarch64/APKINDEX.tar.gz | tar xzO APKINDEX |
	awk 'BEGIN{RS=""} /\nP:busybox-static\n/ {match($0,/\nV:[^\n]*/); print substr($0,RSTART+3,RLENGTH-3)}')
mkdir -p Vendor/bb
curl -sfL "https://dl-cdn.alpinelinux.org/alpine/edge/main/aarch64/busybox-static-$v.apk" | tar xz -C Vendor/bb 2>/dev/null
"$root/tools/lxconv/lxconv" -t ios Vendor/bb/bin/busybox.static Vendor/s4-busybox.elf
echo "busybox-static $v -> Vendor/s4-busybox.elf"
# x18/tpidr fixture (tools/lxconv/test/sites.S): long x18 loop under real XNU context switches
clang --target=aarch64-linux-gnu -march=armv8.1-a -nostdlib -static -fuse-ld=lld -o Vendor/sites "$root/tools/lxconv/test/sites.S"
"$root/tools/lxconv/lxconv" -q -t ios Vendor/sites Vendor/s4-sites.elf
echo "sites.S -> Vendor/s4-sites.elf"
