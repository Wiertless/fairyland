# Third-party code

Nothing is vendored yet. Check each license before vendoring and add a row.

| Component | Use | License | How obtained | Vendored? |
|-----------|-----|---------|--------------|-----------|
| Capstone 5.x | disassembly in `tools/census` and `lxconv` (host builds) | BSD-3-Clause | distro package (`capstone-devel`); Homebrew on the macOS CI job | no |
| Capstone 5.0.6 (core + AArch64) | on-device conversion (lxconv inside lxk) in the iOS app | BSD-3-Clause (+ LLVM-derived tables: Apache-2.0 WITH LLVM-exception, LICENSE_LLVM.TXT) | `spikes/app/fetch_capstone.sh` (sha256-pinned) -> `Vendor/capstone` | statically linked into the app |
| Khronos registry XML (`gl.xml` OpenGL-Registry @6af574a1, `egl.xml` EGL-Registry @aa39a347) | input of the GL/EGL thunk generator (`gfx/thunkgen`); generated thunk C derives from it | Apache-2.0 (SPDX header in both files) | fetched by `gfx/build.sh` at pinned commits, sha256-checked, cached in `~/.cache/fairyland/khronos` | no |
| ANGLE chromium-7151_rev1, macOS arm64 dylibs (kivy/angle-builder) | host GLES for the `gles` guest test under lxkrun on the macOS CI runner | BSD-3-Clause (LICENSE in the archive, copied next to the dylibs); build scripts MIT | `gfx/fetch_angle_macos.sh` (sha256-pinned) | no (CI only, not shipped) |
| Mesa GBM ABI (`gbm.h`: function names, struct layouts, constants) | `gfx/thunk/gbm.c` reimplements the interface (no Mesa code copied) so binaries linked against Mesa's `libgbm.so.1` load ours | MIT (Mesa `gbm.h`); interfaces only | written from the public header/docs | no |
| Linux Test Project 20260930 | `runtime/lxk/test/ltp.sh`: what lxk does differently from Linux | GPL-2.0 | release tarball (sha256-pinned) built by `runtime/lxk/test/ltp/build.sh` in CI | no (CI only, not shipped) |
| Alpine Linux packages | census input only (downloaded, scanned, deleted) | per package | dl-cdn.alpinelinux.org | no |

## Licenses to check before use
| Candidate | License (to confirm at vendoring time) | Note |
|-----------|----------------------------------------|------|
| iSH | GPL-3.0 | reference only; copying code makes the project GPL-3.0 |
| zsign | [VERIFY] | signing reference |
| ldid | [VERIFY] | signing reference |
| LiveContainer | AGPL-3.0 | reference only (read, not copied): LiveProcess extension setup (Info.plist keys, private NSExtension API) reimplemented in `spikes/app` |
| pymobiledevice3 | GPL-3.0 [VERIFY] | dev tool only (not shipped): launch/kill apps, push/pull files, mount the DDI over USB |
| ANGLE | BSD-3-Clause (LICENSE shipped in the prebuilt archive) | G2; S9 uses prebuilt `libEGL`/`libGLESv2` (ANGLE chromium/7151) fetched by `spikes/app/fetch_angle.sh`, not vendored in git |
| SwiftTerm v1.5.1 | MIT | terminal view in FairySpikes; sources fetched (sha256-pinned) by `spikes/app/fetch_swiftterm.sh` into gitignored `Vendor/SwiftTerm` |
| kivy/angle-builder | MIT | build scripts + CI that produced the prebuilt ANGLE iOS frameworks we download |
| MoltenVK | Apache-2.0 [VERIFY] | G3 |
