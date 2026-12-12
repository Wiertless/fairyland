#!/bin/sh
# Builds lxk guest test programs into ROOT/opt/lxtest (unconverted; mkroot.sh converts them with the rest).
# Usage: sh build.sh ROOT   (ROOT = extracted Alpine minirootfs; musl-dev is fetched into a separate sysroot)
set -eu
here=$(cd "$(dirname "$0")" && pwd); root=$1
MUSL=1.2.6-r7  # pinned; fetched over HTTPS from the Alpine CDN
work=$(dirname "$root")/sysroot
if [ ! -f "$work/usr/lib/Scrt1.o" ]; then
  rm -rf "$work"; mkdir -p "$work"; cp -a "$root/." "$work/"
  curl -fsSL "https://dl-cdn.alpinelinux.org/alpine/v3.25/main/aarch64/musl-dev-$MUSL.apk" | tar -xzf - -C "$work" 2>/dev/null || true
  [ -f "$work/usr/lib/Scrt1.o" ] || { echo "musl-dev extract failed"; exit 1; }
fi
mkdir -p "$root/opt/lxtest"
for c in "$here"/*.c; do
  n=$(basename "$c" .c)
  clang --target=aarch64-linux-musl --sysroot="$work" -O2 -fPIE -mno-outline-atomics -c -o "$work/$n.o" "$c"
  ld.lld -pie --dynamic-linker /lib/ld-musl-aarch64.so.1 -z max-page-size=16384 -o "$root/opt/lxtest/$n" \
    "$work/usr/lib/Scrt1.o" "$work/usr/lib/crti.o" "$work/$n.o" -L"$work/usr/lib" -L"$work/lib" -lc "$work/usr/lib/crtn.o"
  # raw-*: kept unconverted (mkroot converts every ELF), so lxk's on-device conversion gets tested
  case $n in raw-*) gzip -9 -n -f "$root/opt/lxtest/$n";; esac
done
echo "guest tests: $(ls "$root/opt/lxtest" | tr '\n' ' ')"
