# Roadmap

Each milestone has an exit criterion that a human can verify on the iPad (or in CI where stated).

## M0 — Feasibility (gate)
- Build spike apps S1–S7, S9 (xtool) with user instructions; run census S8 in the session.
- Set up CI: x86 Linux (unit/golden), `ubuntu-24.04-arm` (passthrough harness), macOS arm64 (Darwin host mode), IPA build.
- **Exit:** SPIKES.md results filled; loader strategy and lx_thread locator chosen in the decision log. GO/NO-GO.

## M1 — lxconv v0
- ELF parse/write (add PT_LOAD, move PHDRs), Capstone-based site finder, stub emitter (svc, x18, optional tpidr),
  PC-relative re-encoding, 16K congruence fixer, CS blob + CMS signer, deterministic output, cache by hash.
- Linux-arm64 passthrough harness + x18-stomp tester.
- **Exit (CI):** static busybox + Alpine `musl` + 50 random Alpine binaries pass harness and x18-stomp.
- **Status 2026-12-12: exit met locally, CI pending (needs a GitHub remote).** `make -C tools/lxconv test` (golden
  stubs, sites/sve/far fixtures under stomp, wrap+sign checks); `tools/lxconv/test/alpine.py`: seed 1 48/50 (the 2
  misses are documented exclusions: GHC output → rebuild with x18 reserved; `add sp, sp, x18`), seed 2 48/48.
  On device: S4 PASS (busybox + sites.S signed on the iPad, mapped by us). 16K congruence: refused (firmware only)
  instead of fixed. Cache: `lxconv key` (input hash + LXCONV_VERSION + LX_ABI_VERSION + target).

## M2 — lxk core, single process
- ELF loading (static + PT_INTERP), initial stack/auxv, syscall table skeleton with strace-like logging.
- Memory, files + fakefs, pty, threads, futex, signals, time, getrandom.
- Host app: terminal view (SwiftTerm), rootfs import (Alpine minirootfs), on-device conversion of the rootfs.
- **Exit (iPad):** interactive `busybox sh`, `ls`, `vi`, Ctrl-C works.
- **Status 2026-12-12:** lxk core runs converted Alpine 3.25 minirootfs commands (dynamic musl, PT_INTERP) in one
  process: iPad 18/18 (spike app button M2, wrappers signed on device, 2-22 ms per command), macOS CI all pass
  (ad-hoc wrappers). Threads + futex, signals (sync faults, async, altstack, sigreturn), in-process execve,
  synthetic /proc with real iPad hardware info, lxk tty (own line discipline) + SwiftTerm terminal screen: on the
  iPad interactive `sh` works (line editing, ^C, builtins).
- **Exit met 2026-12-12 (iPad terminal):** every external command runs as its own process (iOS extension process;
  fork/vfork/execve, pipes, wait status), kernel server in the app (virtual pids, process groups/sessions, kill
  across processes, tty termios/winsize/foreground group). Shown on the iPad: `sleep 30` + ^C back to the prompt,
  `vi` edit + `:wq` + `cat`, `stty size` 67 94, `sleep 30 & kill $!` → killed=143; M2 suite 22/22 (process start
  ~100-200 ms). Not yet seen on the device: SIGWINCH on rotate/resize (sent to the foreground group; untested).
  Pulled forward from M4 for this; still open there: job control (^Z/fg/bg), wait4 by process group, MAP_SHARED
  across processes (copied at fork), a pre-started process pool, fakefs owners.

## M3 — Dynamic linking + packages
- musl ld.so via exec-mapping hook (Strategy A) or mini linker (B).
- Networking (TCP/UDP/DNS), `apk` works; post-install hook converts new ELFs in place.
- **Exit (iPad):** `apk add python3 && python3 -c 'print(1)'`, run at native speed (compare to the interpreter-based tools).
- Status 2026-12-13: **met.** `apk add python3` on the iPad; `sum(i*i for i in range(10**7))` 0.55 s warm (about native M1),
  `python3 -c pass` 0.10 s.

## M4 — Multi-process
- Extension-process guests, kernel server, execve, vfork/posix_spawn path, full fork, pipes/socketpairs across
  processes, wait/exit status, job control, sessions/ptys across processes, shared futexes.
- **Exit (iPad):** `sh -c 'ls /usr/bin | grep py | wc -l'` (3 processes), `apk add build-base` + compile & run hello.c.
- Status 2026-12-13: pipelines pass (M2 list). `clang -fuse-ld=lld hello.c` compiles and runs on the iPad (0.97 s warm;
  native ~0.1 s: three process starts loading libLLVM). gcc fails: its driver and cc1 are ET_EXEC (spike S10 FAIL) ->
  lxconv rebasing in progress.

## M5 — Display (software)
- DRM/KMS emulation with IOSurface dumb buffers, evdev input, libudev-zero, seat noop.
- labwc (pixman renderer) + foot terminal.
- **Exit (iPad):** labwc desktop, foot terminal, trackpad + keyboard usable, external display works.
- Status 2026-12-13: labwc + foot render on the iPad at native 1640x2360, 2x scale (`startdesktop` in the rootfs
  overlay); CI desktop smoke test passes on macOS. Input usability and external display not verified yet.

## M6 — GPU: GLES
- Thunk generator (Khronos XML → guest stubs + host marshallers, Apple-ABI aware).
- EGL/GLES/gbm thunks → ANGLE (Metal); dma-buf ↔ IOSurface; cross-process sharing.
- **Exit (iPad):** labwc/sway on the GLES2 renderer, `glmark2-es2-wayland` runs, smooth compositing.
- **Status 2026-12-13: phase 1 done off-device (CI), iPad check pending.** `gfx/thunkgen` (Khronos XML → guest
  C, Apple-ABI marshalling in the guest), thunk libs in `/usr/lib/fairyland` (ld-musl path first), lxk host table
  (`gl.c`, `lxk_config.gl_proc`), EGL surfaceless/pbuffer on ANGLE's Metal display. Guest test `gles` (pbuffer,
  shader + float uniforms, readback, stack-arg calls) under lxkrun with macOS ANGLE in CI; in the app's M2 list.
- **Status 2026-12-13: phase 2a (GPU compositing) done off-device (CI), iPad check pending.** labwc with
  `WLR_RENDERER=gles2`: our `libgbm.so.1` (dumb buffers), EGL GBM platform + dma-buf import as zero-copy Metal
  textures (lxk `metal.m`, `EGL_ANGLE_metal_texture_client_buffer`), implicit sync on glFlush, scanout through
  lxk's DRM card (ARCHITECTURE §6 "GPU compositing"). CI: guest test `gbm` (GPU write seen through the dma-buf
  mapping and back) and the labwc+foot desktop test with gles2 next to pixman. Present is zero-copy since
  2026-12-15 (scanout buffer wrapped as a cached Metal texture; IOSurface memcpy only as fallback), iPad check pending.
- **Status 2026-12-15: phase 2b (Wayland EGL window surfaces) done off-device (CI), iPad check pending.** GLES apps
  on Wayland get window surfaces: ANGLE pbuffer, blitted on swap into a dma-buf dumb buffer that goes to the
  compositor as a linux-dmabuf wl_buffer (frame callbacks, releases, resize, swap interval; ARCHITECTURE §6
  "Window surfaces"). CI: guest client `wlegl` inside labwc (gles2): its pixels reach the screen upright.

## M7 — GPU: Vulkan
- Vulkan ICD thunk → MoltenVK (switch to KosmicKrisp if it ships for iOS). Try Zink for desktop GL.
- **Exit:** `vkcube` runs; report Zink GL version achieved.

## M8 — Full desktop
- XFCE (Xwayland) or KDE Plasma Wayland (`QV4_FORCE_INTERPRETER=1`), audio (ALSA PCM emulation → AudioUnit),
  clipboard bridge, file sharing with Files app, state persistence across app suspension.
- **Exit:** daily-usable desktop session on the iPad.

## Side track — JIT mode (docs/JIT.md; spike S11)
- Debugger-prepared JIT window per process (TXM protocol; M1 TXM status on iPadOS 27 [VERIFY]); svc/tpidr patched at W→X.
  Unlocks Firefox JIT, Node, llvmpipe. Never required for core functionality.

## Side track — x86_64 Linux apps via FEX (needs JIT mode)
- FEX-Emu (MIT) as a converted aarch64 guest under lxk in JIT mode; binfmt-style hook in execve for x86_64 ELFs;
  x86 rootfs (e.g. Alpine x86_64) alongside the aarch64 one. FEX's generated code must avoid x18 / raw `svc`
  (configure, or rewrite at mprotect time like other JITs).
- Known limits: iOS pages are 16 KiB (some x86 programs assume 4 KiB; Asahi runs FEX in a 4K microVM for this);
  no hardware TSO for apps (the M1 TSO bit is kernel-controlled), so FEX's software memory ordering costs speed
  in multithreaded code.
- Not Rosetta: iPadOS has none, and Rosetta for Linux is licensed only for macOS VMs (and relies on hardware TSO).
- **Exit:** an x86_64 Linux CLI program (e.g. a static busybox) runs; report speed vs native aarch64.
