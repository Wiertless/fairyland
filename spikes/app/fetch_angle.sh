#!/bin/sh
# S9: fetch a prebuilt ANGLE (Metal backend) for iOS arm64 from kivy/angle-builder (MIT build scripts, ANGLE is
# BSD-3-Clause), pinned by sha256, and wrap it as xcframeworks for SwiftPM binaryTargets. Output in Vendor/ (gitignored).
set -eu
cd "$(dirname "$0")"
TAG=chromium-7151_rev1
SHA=d2f50d8a0e1678a121bd76dcef42de1b7c2dd7c91cf18736345790d28ce13564
[ -e Vendor/libGLESv2.xcframework ] && exit 0
tmp=$(mktemp -d)
curl -fsSL -o "$tmp/a.tar.gz" "https://github.com/kivy/angle-builder/releases/download/$TAG/angle-iphoneos-arm64.tar.gz"
echo "$SHA  $tmp/a.tar.gz" | sha256sum -c -
mkdir -p "$tmp/x" Vendor
tar xzf "$tmp/a.tar.gz" -C "$tmp/x"
for lib in libEGL libGLESv2; do
	mkdir -p "Vendor/$lib.xcframework/ios-arm64"
	cp -R "$tmp/x/$lib.framework" "Vendor/$lib.xcframework/ios-arm64/"
	cat > "Vendor/$lib.xcframework/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>AvailableLibraries</key>
	<array>
		<dict>
			<key>LibraryIdentifier</key><string>ios-arm64</string>
			<key>LibraryPath</key><string>$lib.framework</string>
			<key>SupportedArchitectures</key><array><string>arm64</string></array>
			<key>SupportedPlatform</key><string>ios</string>
		</dict>
	</array>
	<key>CFBundlePackageType</key><string>XFWK</string>
	<key>XCFrameworkFormatVersion</key><string>1.0</string>
</dict>
</plist>
PLIST
done
rm -rf Vendor/angle-include && cp -R "$tmp/x/include" Vendor/angle-include
cp "$tmp/x/LICENSE" Vendor/ANGLE-LICENSE
rm -rf "$tmp"
echo "ANGLE $TAG -> Vendor/"
