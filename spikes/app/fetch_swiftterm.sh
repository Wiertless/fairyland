#!/bin/sh
# Terminal view: SwiftTerm (MIT) sources, pinned by sha256, as a local SwiftPM target in Vendor/SwiftTerm (gitignored).
# Vendored instead of a package dependency: SwiftTerm's manifest excludes its iOS/Apple sources whenever the manifest
# is evaluated on Linux, which is where xtool evaluates it.
set -eu
cd "$(dirname "$0")"
TAG=v1.5.1
SHA=3045e915d35d651bb00218c665a1203d0dfa442cf0c30967fe246d035d8c5ea1
[ -e Vendor/SwiftTerm/Terminal.swift ] && exit 0
tmp=$(mktemp -d)
curl -fsSL -o "$tmp/st.tgz" "https://github.com/migueldeicaza/SwiftTerm/archive/refs/tags/$TAG.tar.gz"
echo "$SHA  $tmp/st.tgz" | sha256sum -c -
tar xzf "$tmp/st.tgz" -C "$tmp"
mkdir -p Vendor
rm -rf Vendor/SwiftTerm
cp -R "$tmp/SwiftTerm-${TAG#v}/Sources/SwiftTerm" Vendor/SwiftTerm
cp "$tmp/SwiftTerm-${TAG#v}/LICENSE" Vendor/SwiftTerm/LICENSE.txt
rm -rf "$tmp" Vendor/SwiftTerm/Mac/README.md  # Mac/ is #if os(macOS) except the accessibility service iOS uses
echo "SwiftTerm $TAG -> Vendor/SwiftTerm"
