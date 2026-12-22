#!/bin/sh
# Disassembler for on-device conversion (lxconv in lxk): Capstone 5.0.6 (BSD-3-Clause), core + AArch64 only, pinned
# by sha256, as a local SwiftPM C target in Vendor/capstone (gitignored).
set -eu
cd "$(dirname "$0")"
TAG=5.0.6
SHA=240ebc834c51aae41ca9215d3190cc372fd132b9c5c8aa2d5f19ca0c325e28f9
[ -e Vendor/capstone/cs.c ] && exit 0
tmp=$(mktemp -d)
curl -fsSL -o "$tmp/cs.tgz" "https://github.com/capstone-engine/capstone/archive/refs/tags/$TAG.tar.gz"
echo "$SHA  $tmp/cs.tgz" | sha256sum -c -
tar xzf "$tmp/cs.tgz" -C "$tmp"
s=$tmp/capstone-$TAG
rm -rf Vendor/capstone
mkdir -p Vendor/capstone/arch Vendor/capstone/include
cp "$s"/*.c "$s"/*.h "$s"/LICENSE.TXT "$s"/LICENSE_LLVM.TXT Vendor/capstone/
cp -R "$s/arch/AArch64" Vendor/capstone/arch/
for m in "$s"/arch/*/*Module.h; do  # cs.c includes every arch's module header, compiled in or not
	d=Vendor/capstone/arch/$(basename "$(dirname "$m")"); mkdir -p "$d"; cp -n "$m" "$d/"
done
cp -R "$s/include/capstone" Vendor/capstone/include/
cp "$s/include/platform.h" Vendor/capstone/include/
rm -rf "$tmp"
echo "Capstone $TAG -> Vendor/capstone"
