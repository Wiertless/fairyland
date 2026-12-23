# What quick.yml runs on the Mac; edit it on your branch (not merged), then: git push -f origin HEAD:q/NAME
# Native probe: the runner's GPU, MoltenVK 1.4.2 and KosmicKrisp (Homebrew's Mesa) on it. No guest.
echo "== 1: probe"
sw_vers; sysctl -n machdep.cpu.brand_string hw.memsize
brew install -q vulkan-headers zstd spirv-tools 2>&1 | tail -2
cc -O1 -fobjc-arc -I"$(brew --prefix)/include" -o /tmp/probe .github/probe.m -framework Metal -framework Foundation && /tmp/probe
mkdir -p /tmp/mvk && curl -fsSL -o /tmp/mvk/m.tar https://github.com/KhronosGroup/MoltenVK/releases/download/v1.4.2/MoltenVK-macos.tar
echo "f95765a6229cb7b915990a2890ce12ebe36a730b021545d3d52ae69ce4c4024e  /tmp/mvk/m.tar" | shasum -a 256 -c -
tar -xf /tmp/mvk/m.tar -C /tmp/mvk; find /tmp/mvk -name '*.dylib' | head
echo "== 2: MoltenVK"
/tmp/probe "$(find /tmp/mvk -name libMoltenVK.dylib | head -1)" 2>&1 | cut -c1-9000
echo "== 3: KosmicKrisp"
brew fetch -q --force-bottle mesa 2>&1 | tail -2
mkdir -p /tmp/kk && tar -xzf "$(brew --cache --force-bottle mesa)" -C /tmp/kk
k=$(find /tmp/kk -name 'libvulkan_kosmickrisp.dylib' | head -1); ls -la "$k"; chmod u+w "$k"
otool -L "$k"
for l in $(otool -L "$k" | awk '{print $1}' | grep '@@HOMEBREW'); do
  install_name_tool -change "$l" "$(echo "$l" | sed "s|@@HOMEBREW_PREFIX@@|$(brew --prefix)|;s|@@HOMEBREW_CELLAR@@|$(brew --cellar)|")" "$k" 2>/dev/null
done
codesign -f -s - "$k"
/tmp/probe "$k" 2>&1 | cut -c1-9000
cp "$k" "$LOGS/" 2>/dev/null
