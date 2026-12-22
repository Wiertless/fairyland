# Prior art and references

## Closest prior art
- **henge (qusamulab)** — Android ARM64 `.so` → Mach-O dylib, signed on device with the user's cert, loaded with
  dlopen + mini linker. No JIT. Simulator works; real iPhone pending (as of late 2026).
  https://github.com/qusamulab/henge · fork with README: https://github.com/gemsloot-iOS/henge
- **machso** — ARM64 Linux shared libs → native macOS dylib; native replacements for syscalls, TLS, x18 uses;
  signs on an ARM64 Mac. https://github.com/kevmo314/machso
- **ElfOnMac** — runs Linux ELF64 on macOS natively, rewriting only svc sites (via a JIT layer).
  https://github.com/Ruaneri-Portela/ElfOnMac
- **elfuse** — Linux ELF on macOS via Hypervisor.framework (not available on iOS). https://github.com/sysprog21/elfuse

## Code signing / loading on iOS
- **LiveContainer** — JIT-less mode re-signs guest code with the cert imported from SideStore/AltStore; LiveProcess
  multi-process extensions. https://github.com/LiveContainer/LiveContainer ·
  architecture: https://livecontainer.github.io/docs/development/architecture ·
  multitask: https://livecontainer.github.io/docs/guides/multitask
- iOS 27 fix fork: https://github.com/artificialguybr/LiveContainer-iOS27
- dyld's own F_ADDFILESIGS_RETURN / F_CHECK_LV / mmap sequence:
  https://opensource.apple.com/source/dyld/dyld-551.3/dyld3/Loading.cpp.auto.html
- Apple ARM64 ABI (x18 reserved, stack-arg packing differences):
  https://developer.apple.com/documentation/xcode/writing-arm64-code-for-apple-platforms
- x18 zeroing observed since macOS 13 (GHC): https://gitlab.haskell.org/ghc/ghc/-/merge_requests/8802

## Linux userspace on iOS today (interpreters / JIT)
- **LinuxRunner** — ARM64 interpreter (default) + optional JIT, syscall layer, DEs (LXQt, Wayfire, Hyprland,
  experimental KDE), GPU via virgl → virglrenderer → ANGLE → Metal. https://github.com/mxhm11cr/LinuxRunner
- **ios-linuxkit** — iSH arm64 "Asbestos" threaded interpreter, no runtime codegen.
  https://github.com/rcarmo/ios-linuxkit · https://taoofmac.com/space/blog/2026/05/16/1130
- **iSH** (GPL-3.0) — syscall layer + fakefs reference. https://github.com/ish-app/ish
- **Madeira** — Wine + FEX + DXMT as a single Mach process, wineserver as a thread (JIT required).
  https://github.com/AleGrz/Madeira

## JIT on iOS 26/27
- StikDebug: https://stikdebug.org/ · integration notes (non-TXM: attach/detach enough):
  https://github.com/StikDebug/StikJIT/blob/main/INTEGRATION.md
- M1 iPad was non-TXM on iPadOS 26.5.2, but needed prepare + dual mapping: https://github.com/xenios-jp/XeniOS/issues/39
- StikDebug treats all iOS 27 devices except iPad8,11/12 as TXM (PR #416, 2026-06-17); StikJIT protocol and scripts: https://github.com/StikDebug/StikJIT
- Full research and plan: docs/JIT.md

## Graphics
- KosmicKrisp (Mesa Vulkan-on-Metal; macOS now, iOS planned/experimental): https://docs.mesa3d.org/drivers/kosmickrisp.html ·
  https://www.phoronix.com/news/KosmicKrisp-2026
- MoltenVK (ships on iOS): https://github.com/KhronosGroup/MoltenVK
- ANGLE (Metal backend; EGL_ANGLE_iosurface_client_buffer): https://chromium.googlesource.com/angle/angle

## Tooling without a Mac
- xtool — build/sign/install iOS apps from Linux with SwiftPM: https://github.com/xtool-org/xtool
- GitHub Actions macOS arm64 + ubuntu-24.04-arm runners for Darwin host mode and passthrough harness.

## EU-only angle (not pursued)
- BrowserEngineKit grants JIT + multi-process extensions, but only to real browser engines approved by Apple.
  https://developer.apple.com/documentation/browserenginekit
