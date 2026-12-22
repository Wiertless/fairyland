#!/bin/sh
# Prebuilt ANGLE for macOS arm64 (kivy/angle-builder, same ANGLE release as the iOS app: spikes/app/fetch_angle.sh),
# sha256-pinned, for lxkrun's guest GL test on the macOS CI runner. Usage: sh gfx/fetch_angle_macos.sh DIR
# (then LXK_ANGLE=DIR). ANGLE is BSD-3-Clause; LICENSE is copied along.
set -eu
TAG=chromium-7151_rev1
SHA=fea89ee72ebb3426ef8fd5ec90db463f9b06beb74ea858a1091bcef5a2e99b73
dir=$1; mkdir -p "$dir"
[ -f "$dir/libGLESv2.dylib" ] && exit 0
curl -fsSL -o "$dir/a.tar.gz" "https://github.com/kivy/angle-builder/releases/download/$TAG/angle-macos-arm64.tar.gz"
echo "$SHA  $dir/a.tar.gz" | shasum -a 256 -c - >/dev/null
tar xzf "$dir/a.tar.gz" -C "$dir" ./LICENSE ./libEGL.dylib ./libGLESv2.dylib
rm "$dir/a.tar.gz"
echo "ANGLE $TAG (macOS arm64) -> $dir"
