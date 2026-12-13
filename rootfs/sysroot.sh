#!/bin/sh
# Prints (making it on first use) the musl sysroot for building guest code: a copy of ROOT (an extracted Alpine
# minirootfs) plus musl-dev, at $(dirname ROOT)/sysroot. Usage: sh sysroot.sh ROOT
set -eu
MUSL=1.2.6-r7  # pinned; fetched over HTTPS from the Alpine CDN
root=$1; work=$(dirname "$root")/sysroot
if [ ! -f "$work/usr/lib/Scrt1.o" ]; then
  rm -rf "$work"; mkdir -p "$work"; cp -a "$root/." "$work/"
  curl -fsSL "https://dl-cdn.alpinelinux.org/alpine/v3.25/main/aarch64/musl-dev-$MUSL.apk" | tar -xzf - -C "$work" 2>/dev/null || true
  [ -f "$work/usr/lib/Scrt1.o" ] || { echo "musl-dev extract failed" >&2; exit 1; }
fi
echo "$work"
