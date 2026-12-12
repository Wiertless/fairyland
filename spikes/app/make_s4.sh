#!/bin/sh
# S4 input: Alpine's static busybox converted by lxconv for the iOS stub target. Run in the dev toolbox.
# Then: DEVLOOP_PUSH="$PWD/Vendor/s4-busybox.elf:Documents/s4-busybox.elf" sh devloop.sh S4 15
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
