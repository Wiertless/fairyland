# Fairyland architecture

Status: draft. Items marked [VERIFY] depend on M0 spikes.

## 1. Overview

```
 iPad (stock iPadOS 27, sideloaded dev-signed app)
 ┌─────────────────────────────────────────────────────────────────────┐
 │ Host app (Swift UI + lxk "kernel server")                           │
 │   - pid table, sessions/pgrps, signal routing, mount table, fakefs  │
 │   - display: CAMetalLayer presenting IOSurface scanout buffers      │
 │   - input: touch/kbd/trackpad → emulated evdev devices              │
 │   - on-device lxconv + signer (converts packages after install)     │
 ├─────────────────────────────────────────────────────────────────────┤
 │ Guest process N  = app-extension process (LiveProcess-style)        │
 │   lxk runtime (C) ── syscall dispatcher, mmap/exec-map, signals     │
 │   guest ELF images (rewritten + code-signed) mapped MAP_FIXED       │
 │   guest ld.so / libc (musl) run unmodified apart from rewrites      │
 │   gfx thunks → ANGLE / MoltenVK → Metal (in-process)                │
 └─────────────────────────────────────────────────────────────────────┘
```

Two-process-kinds model, similar to Wine's wineserver: the host app owns global kernel state; each guest
process is its own host process (app extension), so address spaces are real and separate.

## 2. Code loading (the core trick)

### 2.1 Converter: `lxconv`
Input: aarch64 Linux ELF (ET_DYN PIE or ET_EXEC, static or dynamic). Output: a *rewritten ELF* with an
appended code-signature blob. Same file path in the rootfs (converted in place after package install).

Steps:
1. Parse ELF, collect executable PT_LOADs. Disassemble with Capstone. Use `$x`/`$d` mapping symbols and
   symbol tables when present to avoid treating data as code; otherwise linear sweep + heuristics.
   Log every uncertain region.
2. Rewrite sites (each 4-byte instruction → `b stub_k`; `b` does not clobber LR):
   - `svc #0` → syscall stub.
   - instructions reading/writing x18 → renamed in place to a register that is free in that x18 live range
     (function bounds from symbols / `.eh_frame_hdr`, per-instruction liveness; if no register is free, one
     the live range never names, its value parked in `lx_thread.x18` meanwhile); otherwise x18 stub (emulates
     the instruction with a scratch reg, virtual x18 lives in the guest thread context).
   - `mrs/msr tpidr_el0` → TLS stub, **only if** S3 shows XNU doesn't preserve user TPIDR_EL0.
   - PC-relative instructions moved into stubs (`adr`, `adrp`, `ldr literal`, `b.cond`, `cbz`, `tbz`) must
     be re-encoded relative to the stub's address.
3. Append a new PT_LOAD (R+X) holding all stubs, placed after the highest vaddr. Program headers are moved
   to end of file if there's no room (patchelf technique), and PT_PHDR is updated.
   Constraint: each stub within ±128 MiB of its site. For huge text segments, emit stub islands inside
   existing inter-segment padding or fail with a clear error.
4. Check `p_offset ≡ p_vaddr (mod 16 KiB)` for every PT_LOAD; re-layout (pad) if not.
   ET_EXEC input is rebased to an ET_DYN linked at 0 (iOS keeps the low 4 GiB, spike S10): every address
   field moves down by the lowest page B, the absolute pointers in data are stored minus B and listed in a
   `PT_LX_RELR` segment (RELR encoding) that lxk's loader / the harness add the load base to. Code stays as it
   is (small-model code is pc-relative). See the decision log (2026-12-13, ET_EXEC rebasing).
5. Produce a code signature (CodeDirectory with 4 KiB page hashes over `[0, codeLimit)`, CMS-signed with
   the user's dev certificate, team ID = host app's) and append it. Record the blob offset in a small trailer.

Output must be deterministic (same input + cert → same bytes) so it can be cached by content hash.

### 2.2 Loader strategies
- **Strategy A (preferred): "signed-file mmap".** Guest `ld.so` (musl's `libc.so`) runs as-is. When it calls
  `mmap(fd, PROT_EXEC, MAP_FIXED, addr)`, lxk registers the file's signature once with
  `fcntl(fd, F_ADDFILESIGS_RETURN, …)` (+ `F_CHECK_LV`) — exactly what dyld does for Mach-O — then performs
  the real mmap. No custom dynamic linker needed. [VERIFY S2: XNU accepts a signature blob on a non-Mach-O
  file from app code; if it requires Mach-O, see A'.]
- **Strategy A'.** Wrap the rewritten ELF in a minimal Mach-O container that keeps ELF segment file offsets
  (henge uses `vmaddr = elf_vaddr + 0x4000`), still mapped by lxk itself via F_ADDFILESIGS + mmap.
- **Strategy B (fallback, proven).** Convert to a Mach-O dylib, load via `dlopen` (LiveContainer path), and
  replace guest `ld.so` with our own mini dynamic linker (relocations, TLS setup, `dlopen` API for guests).
  Much more work for musl because `libc.so` *is* the dynamic linker.

Main executable: lxk acts as the kernel's ELF loader (maps PT_LOADs or PT_INTERP, builds the initial stack
with argv/envp/auxv including `AT_PAGESZ=16384`, `AT_HWCAP`, `AT_RANDOM`, `AT_PHDR`, `AT_ENTRY`, `AT_BASE`),
then jumps to the entry point on a guest stack.

Runtime-generated code (anon `PROT_EXEC`): refused with `EACCES` in default mode. Optional JIT mode
(proposed, docs/JIT.md; S11 NOT RUN) allows it: a debugger-prepared JIT window per process, per-page W/X states,
`svc`/`tpidr_el0` patched when a page becomes executable. Whether the M1 is TXM on iPadOS 27 is [VERIFY].

## 3. Stubs and the guest thread context

Per guest thread: `struct lx_thread` holds the saved GPRs, virtual x18, guest TP (if virtualized), FP/SIMD
state, signal mask, alt stack, and a host stack pointer.

Locating it from a stub (no free registers) — pick one in M0:
1. TPIDR_EL0 if XNU preserves it and we don't need it for guest TLS (unlikely to be free: guest uses it).
2. A fixed Darwin TSD slot read via `mrs xT, tpidrro_el0; ldr xT, [xT, #SLOT*8]`. SLOT must be a compile-time
   constant (stubs are signed and immutable) → create the pthread key first thing at startup and assert its
   value, or use a reserved-but-unused libpthread slot. [VERIFY]

x18 stub shape (instruction `I` uses x18; T,U are scratch registers not used by `I`):
```
stp  xT, xU, [sp, #-32]!          ; Linux has no red zone guarantees; host handlers use sigaltstack
mrs  xT, tpidrro_el0
ldr  xT, [xT, #SLOT*8]            ; lx_thread*
ldr  xU, [xT, #LX_X18]
I'   (I with x18→xU; sp-relative offsets +32)
str  xU, [xT, #LX_X18]            ; only if I writes x18
ldp  xT, xU, [sp], #32
b    site+4                       ; branches/ret via x18 handled specially
```
Syscall stub: save x0–x30, sp, NZCV, q0–q31 into `lx_thread` (the Linux syscall ABI preserves SIMD
registers), switch to the host stack, call `lx_syscall(lx_thread*)`, restore, `b site+4`. `rt_sigreturn`
and `execve` return paths are special-cased.

Host calls from gfx thunks do not go through stubs or svc: a thunk loads its host function from a per-process
table that `lx_thread` points to (`LX_THREAD_GL`) and calls it directly (§6 "Thunk call path").

## 4. lxk (syscall layer)
Reference implementations to read before writing: iSH `kernel/` (GPL), ios-linuxkit, gVisor (design),
LinuxRunner's documented scope.

- **Memory**: mmap/munmap/mprotect/brk/mremap/madvise over host mmap at 16 KiB granularity. Track 4 KiB-level
  requests for apps that ask; round up. MAP_FIXED_NOREPLACE, guard pages. `/proc/self/maps` synthesized.
- **Files**: rootfs under the app container. Ownership/modes/device nodes/hardlink metadata via a fakefs
  sidecar DB (iSH fakefs approach). `openat2`, `statx`, `getdents64`, xattrs (fake), inotify → kqueue/FSEvents subset.
- **TTY/PTY**: pty pairs implemented in lxk; terminal UI in the host app (SwiftTerm).
- **Threads**: `clone(CLONE_VM|CLONE_THREAD|…)` → host pthread with guest stack + TP; `set_tid_address`,
  robust futex list; `futex` (private) on an in-process waiter list (mutex + condvars); shared (non-private)
  futexes sleep in the host kernel via `os_sync_wait_on_address(…SHARED)` (polling fallback before iOS 17.4).
- **Signals**: Darwin handler (on sigaltstack) translates to Linux `siginfo_t` + aarch64 `ucontext`
  (with `fpsimd_context` record), builds the frame on the guest stack, redirects PC to the guest handler with
  LR = `sa_restorer`. Signals arriving inside stubs/lxk are deferred until return to guest.
- **Processes**: see §5. **Time**: clock_* direct. **Random**: getrandom → arc4random_buf.
- **Networking**: AF_INET/INET6 → host BSD sockets (sockopt/flags translation). AF_UNIX → host AF_UNIX with paths
  inside the shared container; abstract namespace mapped to hidden paths. Fake minimal rtnetlink for interface
  listing. No raw sockets.
- **Devices**: /dev/null, zero, random, urandom, tty*, pts/*, dri/card0 (§6), input/event* (§7), snd (later), shm.
- **/proc, /sys**: synthesized subsets (enough for musl, busybox, glib, Qt, wlroots, libinput, Mesa probes).

## 5. Processes
- Each guest process = one app-extension process (LiveContainer's LiveProcess model: ExtensionFoundation /
  NSExtension multi-process). [VERIFY S5: concurrency limit, memory limit per extension, signed-code loading
  inside extensions, shared memory and FD passing between them.]
- Kernel server (host app) owns pids, parent/child, pgrp/session, controlling tty, wait status, signal delivery
  between processes, and pipes/socketpairs (created host-side, passed as FDs via XPC).
- `execve` = start a fresh extension process (or reuse the current one after tearing down the address space)
  and load the new image.
- `vfork` / `clone(CLONE_VM|CLONE_VFORK)` / `posix_spawn`: run the child on a host thread sharing the parent
  address space until `execve`/`_exit` (correct vfork semantics, parent blocked). musl's posix_spawn and
  busybox already use this path.
- Full `fork()`: spawn an extension process, eagerly copy all private guest mappings (via shared-memory
  transfer buffers), re-map signed code at identical addresses, clone FD table and thread state of the calling
  thread. Slow but correct. Optimize later (fork+exec detection, lazy copy).
- Lifecycle: iOS suspends backgrounded apps → extensions die. The DE only runs while the app is foreground.
  Persist state; make shells/terminals restartable.

## 6. Display and GPU
- **G1, software**: emulate DRM/KMS on `/dev/dri/card0` (GETRESOURCES, GETCONNECTOR, GETENCODER, GETCRTC,
  MODE_CREATE_DUMB/MAP_DUMB/DESTROY_DUMB, ADDFB2, RMFB, SETCRTC, PAGE_FLIP + vblank events; atomic later).
  Dumb buffers = shared files (dma-buf fds are dups of them). Page flip → the kernel server (app) presents the
  file's pixels in a CAMetalLayer. Session: seatd builtin
  or `LIBSEAT_BACKEND=noop`. udev: libudev-zero (Alpine). Compositor: labwc or sway using the wlroots **pixman** renderer.
- **G2, GLES via ANGLE**: guest `libEGL.so` / `libGLESv2.so` / `libgbm.so` are our thunk libraries
  (built as aarch64 Linux ELFs, converted like everything else) forwarding through host-call gates to ANGLE
  (Metal backend) in-process. dma-buf fds in the guest = ordinary shared files (passed like any fd: SCM_RIGHTS,
  fork); the GPU reaches them zero-copy through no-copy MTLBuffers over the file mapping (see "GPU compositing").
- **G3, Vulkan via MoltenVK** (KosmicKrisp once it supports iOS): guest Vulkan ICD thunk → MoltenVK. Zink for
  desktop GL where MoltenVK features allow it.
- Thunk generator (`gfx/thunkgen/thunkgen.py`): guest C from Khronos XML (gl.xml, egl.xml; vk.xml later), fetched
  at pinned commits (sha256) by `gfx/build.sh`. It handles the Apple vs AAPCS64 differences on the guest side:
  Apple packs stack arguments at natural size/alignment (Linux: 8-byte slots) and expects integer arguments
  narrower than 32 bits extended by the caller; variadics (none in GL/EGL) would differ too.

### Thunk call path (M6 phase 1, implemented)
```
guest app ──bl──> libGLESv2.so.2 (ours, guest ELF, converted like any lib)
                    glFoo: t = lx_thread(TSD slot)->gl_tab; f = t[idx] ?: t[0](idx, "glFoo")   // resolve once
                           repack args (only when needed), br/blr f  ───────>  ANGLE glFoo (host, Apple ABI)
```
- **Guest side** (generated, one C file per library): each exported entry point has the registry prototype with
  canonical C types. It calls the host function through a prototype that is ABI-identical under AAPCS64 to the
  host's under Apple's ABI: 8/16-bit integer parameters become 32-bit (the guest compiler extends them); if any
  argument goes to the stack, integer registers are padded to x7 and the stack arguments are packed into 64-bit words
  at Apple offsets, passed as the only stack arguments. 33 GLES/EGL functions have stack args (glTexImage2D/3D,
  glTexSubImage2D/3D, glCompressedTex*, glCopyTexSubImage3D, glBlitFramebuffer*, glCopyImageSubData, ...); for
  glTexSubImage3D and glBlitFramebuffer the layouts really differ (two 4-byte args share one Apple slot).
  Floats need nothing: both ABIs use v0-v7 and no GL/EGL function has more than 8 FP args.
- **Host side** (`runtime/lxk/gl.c`): `lx_gl_tab[8192]`, slot 0 = resolver, slot 1 = "missing" (returns 0). The
  resolver asks `lxk_config.gl_proc(name)` (the app: ANGLE `eglGetProcAddress`, S9; lxkrun: the same from a macOS
  ANGLE in `$LXK_ANGLE`), stores and returns it. Nothing runs per call: the guest calls ANGLE on its own thread and
  stack, like the vDSO trampoline. Guest x18 is virtual, so ANGLE may clobber the real one; callee-saved registers
  are the same set in both ABIs.
- **Pointers** pass through (one address space): guest buffers to ANGLE, ANGLE strings / mapped buffers to the guest.
- **EGL** (hand-written overrides, `gfx/thunk/egl_extra.c`): `eglGetDisplay(EGL_DEFAULT_DISPLAY)` and
  `eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA)` → ANGLE's Metal display; `EGL_MESA_platform_surfaceless`
  is added to the client extensions; Wayland displays and window surfaces: phase 2b below; other native displays and
  pixmap surfaces → `EGL_NO_*`;
  pbuffers and surfaceless contexts pass through. `eglGetProcAddress` returns our guest entry points (never host
  addresses, which would skip the marshalling), NULL for names the host lacks.
- **Callbacks** (glDebugMessageCallback*, eglDebugMessageControlKHR, blob-cache funcs): passed to the host as NULL.
- **Library choice**: thunks live in `/usr/lib/fairyland`; `/etc/ld-musl-aarch64.path` (rootfs overlay) lists it
  before `/lib:/usr/local/lib:/usr/lib`, so every `libEGL.so.1`/`libGLESv2.so.2` lookup (DT_NEEDED and dlopen by
  name) finds ours, and apk upgrades of mesa (which own `/usr/lib/libEGL.so.1` etc.) do not touch them. Risks:
  a binary with an RPATH/RUNPATH naming /usr/lib, `LD_LIBRARY_PATH=/usr/lib`, or a package that installs its own
  `/etc/ld-musl-aarch64.path` (none in Alpine main today [VERIFY on upgrade]); dlopen by full path
  (`/usr/lib/libEGL.so.1`) gets mesa.
- Known limits: async guest signals land inside ANGLE as they would inside mesa on Linux (handlers must not call
  GL), and lxk's KICK may make an ANGLE host call see EINTR [VERIFY]; ANGLE runs on the guest stack (musl threads
  default to 128 KiB) [VERIFY: shader translation depth]; GL state does not survive fork (as on Linux).

### GPU compositing (M6 phase 2a, implemented)
wlroots (labwc) runs with `WLR_RENDERER=gles2`: it renders with ANGLE/Metal into GBM buffers and scans them out on
lxk's DRM card. The frame is written by the GPU straight into the buffer's file; no CPU copy on the compositor side.
```
labwc/wlroots ── gbm_bo_create_with_modifiers (libgbm.so.1, ours) ── MODE_CREATE_DUMB ──> lxk drm.c: shared file
      │          gbm_bo_get_fd ── PRIME_HANDLE_TO_FD ──> dup of the file (= the dma-buf)
      │ eglCreateImageKHR(EGL_LINUX_DMA_BUF_EXT, fd, pitch, offset, fourcc)        (libEGL.so.1, ours)
      │     └─ lxk gl.c slot "lxDmabufTexture" (metal.m): mmap(file, MAP_SHARED) → newBufferWithBytesNoCopy
      │        → newTextureWithDescriptor:offset:bytesPerRow: (linear, ShaderRead|RenderTarget)
      │     └─ ANGLE eglCreateImageKHR(EGL_METAL_TEXTURE_ANGLE, id<MTLTexture>)
      │ glEGLImageTargetRenderbufferStorageOES → FBO → draw → glFlush (= glFinish, implicit sync)
      └─ drmPrimeFDToHandle + ADDFB2 + PAGE_FLIP ──> lxk drm.c ──> cfg->present(file)
```
- **dma-buf = file**: a dma-buf fd is a dup of the dumb buffer's file (drm.c), so it crosses processes like any fd
  (SCM_RIGHTS emulation, fork). Every process that imports it maps the file itself: no XPC, no IOSurface ports.
  Dumb buffers: pitch aligned to 256 bytes (≥ Metal's `minimumLinearTextureAlignmentForPixelFormat:`, checked at
  import), size rounded to whole 16 KiB pages (the no-copy MTLBuffer covers whole pages, none past EOF).
- **libgbm.so.1** (`gfx/thunk/gbm.c`, pure guest code): mesa's GBM ABI (all 37 exports, so every binary linked
  against mesa's libgbm loads) over DRM dumb-buffer ioctls on the device fd. Linear only: `gbm_bo_get_modifier` =
  `DRM_FORMAT_MOD_LINEAR`; `_with_modifiers(2)` accepts lists containing LINEAR or INVALID. Formats XR24/AR24/XB24/AB24.
  `gbm_bo_import` (FD, FD_MODIFIER) via PRIME_FD_TO_HANDLE; `gbm_bo_map` maps the file. No `gbm_surface` (NULL).
- **EGL** (`gfx/thunk/egl_extra.c`): `eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm)` → ANGLE's Metal display.
  Client extensions gain `EGL_KHR_platform_gbm`/`EGL_MESA_platform_gbm` and lose `EGL_EXT_platform_device` (else
  wlroots looks for an EGLDevice with a DRM node). Display extensions gain `EGL_EXT_image_dma_buf_import(_modifiers)`
  when ANGLE has `EGL_ANGLE_metal_texture_client_buffer`; `eglQueryDmaBufFormatsEXT`/`ModifiersEXT` are answered in
  the guest (4 formats, LINEAR, not external-only). The MTLDevice passed to lxk is ANGLE's
  (`EGL_DEVICE_EXT` → `EGL_METAL_DEVICE_ANGLE`): ANGLE rejects textures of another device. wlroots finds no DRM
  EGLDevice and uses the GBM device's fd as the renderer's DRM fd (linux-dmabuf feedback, allocator).
- **Host side** (`runtime/lxk/metal.m`, the only Objective-C in lxk): reached through lxk-owned slots of the GL table
  (`LX_GL_LXK_BASE`, names `lx*`, resolved in gl.c before `cfg->gl_proc`). It reads the guest fd → host fd table
  without locks, maps the file outside the guest arena (the MTLBuffer's deallocator unmaps it when ANGLE and Metal
  drop the last reference), and returns a retained MTLTexture that libEGL releases after `eglDestroyImage`.
- **Sync**: no fences. wlroots' gles2 renderer ends a frame with `glFlush` (no DRM syncobj timeline: lxk reports
  none). Once a process has imported a dma-buf, our `glFlush` is `glFinish`, so KMS/present and other processes see
  finished frames (implicit-sync emulation; costs CPU/GPU overlap in that process).
- **Scanout (zero-copy present)**: no CPU copy from page flip to screen. The kernel server's `cfg->present` gets
  the flipped buffer's file (fd over the kernel connection, SCM_RIGHTS from the compositor's extension process);
  `lx_mtl_scanout_texture` (metal.m) wraps it like a dma-buf import (MAP_SHARED + no-copy MTLBuffer → linear
  MTLTexture) and caches the texture per buffer (dev/ino + geometry, 4 entries LRU), so a swapchain's buffers are
  wrapped once and a flip is a texture swap. The app (`display.m`) blits that texture into the CAMetalLayer drawable
  on the next display-link tick (one GPU copy; a drawable cannot alias a foreign texture). Per frame before: mmap +
  full-frame memcpy into an IOSurface (CPU, ~22 MiB at 2732×2048) + munmap, then the GPU blit; now: the GPU blit
  only. Fallback when Metal cannot wrap the file: the old IOSurface copy (logged once as "copy fallback").
  shortcut: the GPU reads the buffer at the next display-link tick, not before the guest's flip-complete event; a
  guest flipping more than once per tick may see a buffer it reuses torn on screen; upgrade: hold FLIP_COMPLETE
  until the host's blit of that buffer completed. lxkrun (CI desktop test) checks each presented texture reads the
  file's centre pixel and that at most 8 buffers were wrapped.
- [VERIFY on iPad] no-copy MTLBuffers over MAP_SHARED file mappings in an app extension and in the app over a
  file the extension created (files in the app group / Documents container); render-target usage on buffer-backed linear textures; `minimumLinearTextureAlignment` ≤ 256.

### Window surfaces for Wayland clients (M6 phase 2b, implemented)
A GLES app on Wayland (`eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, wl_display)` or `eglGetDisplay(wl_display)`,
`wl_egl_window`, `eglCreate(Platform)WindowSurface`) renders on the GPU and hands frames to the compositor as
linux-dmabuf buffers that the compositor imports like its own (above). Code: `gfx/thunk/egl_wayland.c`.
```
app ── draws into FBO 0 = an ANGLE pbuffer of the window's size (our EGLSurface handle stands for it)
    eglSwapBuffers ── glBlitFramebuffer (y-flip) into a dumb buffer's dma-buf EGLImage FBO ── glFinish
                   ── wl_surface.frame / attach(wl_buffer) / damage_buffer / commit   (app's wl_display, own queue)
compositor (wlroots gles2) ── imports the wl_buffer's fd: same file pages, Metal texture ── wl_buffer.release
```
- **Why a pbuffer + blit**: ANGLE makes window surfaces only for its own native windows, and pbuffers from client
  buffers only from IOSurfaces (not from MTLTextures), so it cannot render FBO 0 straight into our buffers. Redirecting
  FBO 0 to our FBO in the thunks would need every framebuffer-binding query, `glReadPixels`, `glInvalidateFramebuffer`,
  `glDrawBuffers(GL_BACK)` etc. rewritten. The blit is one GPU copy per frame inside the client; the hand-off to the
  compositor stays zero-copy. shortcut: upgrade = FBO-0 redirection, or an ANGLE pbuffer over a Metal texture.
- **Surfaces**: our handle → `struct wlsurf` (pbuffer, up to 3 buffers, a wrapper of the app's `wl_surface` and of the
  `zwp_linux_dmabuf_v1` proxy on a per-surface event queue). `eglMakeCurrent`, `eglGetCurrentSurface`, `eglQuerySurface`,
  `eglSurfaceAttrib`, `eglDestroySurface`, `eglSwapInterval`, `eglSwapBuffers(WithDamageKHR/EXT)` map it to the
  pbuffer. Resize (`wl_egl_window_resize`): a new pbuffer at once if the surface is current on the calling thread
  (apps resize before drawing), else at the next `eglMakeCurrent` or after the next swap.
- **Buffers**: `MODE_CREATE_DUMB` on `/dev/dri/card0` (opened by libEGL) → `PRIME_HANDLE_TO_FD` → our dma-buf
  EGLImage (renderbuffer + FBO in the swapping context) + `create_immed` wl_buffer (one plane, LINEAR, XR24, or AR24
  when the config has alpha). A busy buffer waits for `wl_buffer.release`; buffers of an old size are dropped.
- **Pacing**: swap interval 1 (default) waits for the previous swap's frame callback; 0 waits only for a free buffer.
- **Wayland without libwayland at link time**: libEGL `dlopen`s `libwayland-client.so.0` (already loaded by every
  Wayland app; `RTLD_NOLOAD` for `eglGetDisplay`'s `wl_display_interface` check) and has its own
  `wl_interface` tables for linux-dmabuf v3. `wl_egl_window` is Alpine's libwayland-egl (struct version 3).
- **Sync**: `glFinish` before the commit (implicit sync, as in phase 2a).
- **Compositor side**: wlroots textures from a client dma-buf only if `GL_OES_EGL_image_external` is named (else it
  never loads `glEGLImageTargetTexture2DOES`: "Failed to create texture"). ANGLE's Metal backend did not enable it in CI
  (we request it when ANGLE lists it as requestable), so our `glGetString` names it anyway and `glShaderSource`
  turns `samplerExternalOES` into `sampler2D` (wlroots compiles an external-texture shader); our dma-bufs are never external-only, so wlroots
  binds them as `GL_TEXTURE_2D` (`gfx/thunk/gles2_extra.c`).
- shortcut: one Wayland connection per process (the last display passed in); `eglGetPlatformDisplay(WAYLAND, NULL)`
  (connect to `$WAYLAND_DISPLAY` ourselves) is not supported; the flipping blit needs an ES3 context (ANGLE's default
  for ES2 requests: backwards-compatible contexts) and a single-sampled config; `EGL_EXT_buffer_age`,
  `EGL_KHR_partial_update`, `EGL_EXT_present_opaque` are not offered.
- Test: guest `wlegl` (an xdg_toplevel, maximized; resize; 120 frames with intervals 1 and 0) inside labwc with
  `WLR_RENDERER=gles2` in CI (`run.sh` desktop `gles2 wlegl`); lxkrun's present log must show its top-half colour in the
  screen's upper half (upright). [VERIFY on iPad] the same, plus glmark2/GTK4 apps.
- No llvmpipe (it JITs). softpipe/pixman only as fallback.
- Shader compilation is fine: Metal compiles shaders in Apple's own processes, not under our code-signing limits.

## 7. Input
Emulated evdev devices (`/dev/input/eventN` with EVIOCG* ioctls) for keyboard, pointer (trackpad/mouse),
and multitouch, fed from UIKit / GameController / pointer interactions. libinput runs unmodified in the guest.
Today (`runtime/lxk/input.c`, `display.m`): event0 keyboard, event1 absolute pointer (trackpad/mouse), event2
multitouch touchscreen (protocol B, 10 slots, INPUT_PROP_DIRECT; fingers and Pencil).

## 8. Guest software config (no-JIT mode)
Firefox: disable baseline/ion/wasm JITs via prefs. Node: `--jitless`. Qt/QML: `QV4_FORCE_INTERPRETER=1`.
GTK/glib: fine. Mesa: no llvmpipe. Distro: Alpine edge aarch64 (musl) first; glibc distros later.

## 9. Testing (off-device first)
1. **Golden tests** (x86 Linux CI): converter output disassembly diffs for fixtures.
2. **Linux-arm64 passthrough harness** (GitHub `ubuntu-24.04-arm` runner or qemu-aarch64): run rewritten
   binaries natively; the stub dispatcher forwards syscalls to the real Linux kernel. Validates rewriting
   without Apple hardware.
3. **x18-stomp test**: the harness zeroes/garbles x18 from a periodic signal handler (via ucontext).
   Any surviving x18 dependency crashes or diverges → rewrite coverage bug.
4. **Darwin host mode** (macOS arm64 runner): lxk + converted binaries on macOS with ad-hoc signing and the
   F_ADDFILESIGS mmap path. Closest analogue to iOS; real x18 behavior.
5. **Device** (manual): IPA built with xtool, installed via SideStore, results recorded in docs/SPIKES.md or a test log.

## 10. Risks / open questions
- S2 fails for non-Mach-O files and A' also fails → Strategy B (big extra cost).
- Disassembly false positives/negatives in stripped binaries (data in .text). Mitigation: mapping symbols,
  debug symbols (Alpine -dbg packages), validation by the passthrough harness + x18-stomp across the whole rootfs.
- Extension process limits/memory caps may make a multi-process DE infeasible → fall back to a single-process,
  multi-address-space-less model (guest processes as threads; breaks fork semantics; iSH-like).
- Apple changes (iOS 27 already needed a LiveContainer compatibility fix). Free Apple ID: 7-day re-signing,
  limited App IDs/week (each extension needs one).
- Guest JIT-dependent apps unusable without JIT mode.
- GPU feature gaps in ANGLE/MoltenVK for some desktops.

## Decision log
| Date | Decision | Why |
|------|----------|-----|
| 2026-12-12 | Alpine aarch64 (musl) first | small, iSH ecosystem, simple ld.so |
| 2026-12-12 | Native execution via on-device signing, no JIT by default | only route to native speed on stock iOS |
| 2026-12-12 | iOS builds use xtool in the `dev` toolbox on Fedora; no macOS CI for now | user choice; macOS runner stays the fallback |
| 2026-12-12 | One combined spike app (`spikes/app`, FairySpikes) with a button per spike, not one app per spike | free Apple ID: 3 sideloaded apps, 10 App IDs/week |
| 2026-12-12 | Spike test images (Mach-O dylib, ELF) are generated byte-by-byte in C at runtime | no Darwin linker needed; same code is unit-tested on Linux |
| 2026-12-12 | Code signing = our own C (CodeDirectory + hand-built CMS DER); the RSA signature comes from a callback (Security.framework `SecKeyCreateSignature` on iOS, OpenSSL in tests) | no OpenSSL on iOS; same code can move into `lxconv` |
| 2026-12-12 | CMS omits signingTime | deterministic output (§2.1). [VERIFY] AMFI accepts it (S1/S2) |
| 2026-12-12 | Census (S8): C + Capstone scanner, Python driver that streams packages without keeping them | Python Capstone too slow for ~10^9 instructions |
| 2026-12-12 | No SideStore: sign + install with xtool (free Apple ID, separate dev account) over USB. Spikes sign with xtool's dev identity, bundled into the app as a .p12 | user has no SideStore; same team ID as the app, so library validation should pass [VERIFY] |
| 2026-12-12 | Loader strategy **A'**: lxconv wraps each rewritten ELF in a Mach-O container signed with the host app's entitlements + identifier; lxk registers it with `F_ADDFILESIGS_RETURN` + `F_CHECK_LV` and maps segments itself with `mmap(MAP_FIXED)` | S2' PASS on iPadOS 27.0.1; S2 (raw ELF) FAIL: amfid only validates Mach-O bodies or xattr signatures, and the xattr route returned -67061 |
| 2026-12-12 | lx_thread locator = fixed **TSD slot** via `tpidrro_el0` (key created in an early constructor; 262 on this device, asserted at startup) | S3c PASS; TPIDR_EL0 is clobbered by XNU (S3b) |
| 2026-12-12 | Yes: rewrite every `mrs/msr tpidr_el0` to read/write a virtual TP in `lx_thread` | S3b: XNU rewrites TPIDR_EL0 on context switch |
| 2026-12-12 | Guest processes run in app-extension processes started like LiveContainer's LiveProcess (`NSExtension` per process, `XPCService._MultipleInstances`); code there is signed with the **host app's** entitlements + identifier | S5: 16 concurrent pids; S2' in an extension passes only with the host's entitlements |
| 2026-12-12 | lxk IPC between processes: control + fd/IOSurface passing over each request's **auxiliary XPC connection** (host ↔ extension); bulk data in shared files in the host's Documents (security-scoped bookmark, `MAP_SHARED`) | S5: AF_UNIX app↔extension is sandbox-denied and an XPC endpoint in `userInfo` is rejected, but aux XPC passes fds; shared mapped files work |
| 2026-12-12 | Guest graphics: render in the guest's extension process (Metal), hand the IOSurface to the host over aux XPC, host composites with Metal into a `CAMetalLayer` | S6: 60 fps render in the extension, 57 fps seen by the host, no GPU errors |
| 2026-12-12 | Device spikes run hands-free: pymobiledevice3 (userspace tunnel, personalized DDI) launches/kills the app; `spikes/app/devloop.sh` | `xtool launch` cannot mount the iOS 17+ DDI; no root/TUN needed with pymobiledevice3 |
| 2026-12-12 | GLES via prebuilt ANGLE (kivy/angle-builder iOS frameworks, pinned by sha256) for M0–G2; build ANGLE ourselves (macOS CI) only if we need patches or a newer version | S9 PASS host + extension; building ANGLE needs a Mac toolchain |
| 2026-12-12 | Guest GL thunks resolve every GL entry point via `eglGetProcAddress`, never by direct import | S9: duplicate `libGLESv2` images in the extension; direct imports hit the wrong copy |
| 2026-12-12 | Stub ABI in `runtime/include/lx_abi.h` (lx_thread: virtual x18 @0, virtual TP @8, syscall entry @16). Stubs locate lx_thread via real TPIDR_EL0 (target linux, harness) or tpidrro_el0 TSD slot 262 (target ios) | One converter, two runtimes; the harness owns TPIDR_EL0 the way lxk owns the TSD slot |
| 2026-12-12 | svc stub calls the runtime through `lx_thread.syscall` (blr), not a fixed address | Stubs are signed once; runtime layout can change without reconversion |
| 2026-12-12 | x18 stubs: generic "rename x18 to a scratch reg" via field probing with Capstone; sp-based forms use a 3rd scratch as base, pre/post-index writeback split into a separate sp adjust; x18 branch forms clobber x16 (IP0) | Covers all x18 sites in static busybox and apk.static with 0 unsupported |
| 2026-12-12 | Passthrough harness = freestanding aarch64 binary (`-ffixed-x18`) under qemu-aarch64 user mode on the x86 laptop; x18-stomp via a 50–200 µs POSIX timer that garbles `uc_mcontext.regs[18]` | No arm64 Linux box; qemu-user delivers signals at TB boundaries, enough to catch missed sites (negative control breaks) [VERIFY on real arm64 later] |
| 2026-12-12 | No 16K congruence fixer: lxconv refuses PT_LOADs with offset ≢ vaddr (mod 16 KiB) | S8: only 6 files, all firmware (rkbin bl31, systemd-efistub); no userland binary affected |
| 2026-12-12 | Runtime returns 16K-aligned addresses for hint-less mmap and maps guest segments at 16K granularity | Guests see AT_PAGESZ=16384; musl's ldso memsets/reclaims to 16K boundaries (harness crash before the fix). Free on iOS (native 16K) |
| 2026-12-12 | Sites/stubs farther than ±128 MiB apart branch through islands: nop words in alignment padding after an unconditional branch/ret (1 slot per direction) | libLLVM, chromium, libxul, big Go binaries span > 128 MiB; libLLVM needs 24k islands and has enough padding [VERIFY: unsafe with -fpatchable-function-entry] |
| 2026-12-12 | Known unsupported x18 form: writes to sp from x18 (`add sp, sp, x18`; 1 lib in the 50-binary sample, libchilli). Converter fails the file | No scratch-register-free sequence that keeps signal frames safe; revisit if the census shows more |
| 2026-12-12 | GHC-compiled binaries (31 files in S8: ghc libs, git-annex, pandoc-class, hledger, hlint, darcs, cabal…) are not converted; rebuild them with x18 reserved (GHC's aarch64 NCG already reserves x18 on Darwin) [VERIFY] | GHC allocates x18 as a general register: up to 12.6M sites/file, ~40 B of stub each → stub segment > 128 MiB, unreachable even with islands |
| 2026-12-12 | Runtime-owned signal handlers use SA_ONSTACK (lxk: its own altstack per thread) | Go goroutine stacks have no room for a kernel signal frame; stomp handler without it corrupted Go heaps |
| 2026-12-12 | lx_thread TSD slot is the fixed constant 300 (lx_abi.h), claimed at startup by creating keys up to it and deleting the rest; not "the first key created" | S4: first-created key moved 262→264 when ANGLE was linked; stubs are signed with the constant |
| 2026-12-12 | fork = image file (state + mapping records + private memory, mapped copy-on-write) restored in a new process at the same arena address; vfork child runs on the parent's thread until execve, which starts a fresh process from an exec image; iOS processes = extensions started only by the app, jobs passed as an AF_UNIX socket over aux XPC | busybox ash uses vfork for every external command; extensions cannot start extensions directly and must map code from their own container |
| 2026-12-12 | Guest fds are a table in lxk (guest fd -> host fd); guest memory lives in one reserved arena with mapping records; code ranges are never reused in a process | fork must hand over exactly the guest's fds and rebuild its memory at the same addresses; iOS keeps unmapped code ranges occupied |
| 2026-12-12 | Socket operations an extension's sandbox denies (AF_UNIX bind/connect in the app container) are done by the kernel server in the app on the same socket; fork jobs keep dups of their fds in the app until the child has them | the guest root lives in the app container; iOS drops a TCP connection whose only reference left is in flight |
| 2026-12-12 | Dev access to the guest: dropbear on the device's 127.0.0.1 only, reached over USB (`pymobiledevice3 usbmux forward`), key-only login with a key kept outside ~/.ssh | lets the agent drive the guest directly; nothing listens on Wi-Fi |
| 2026-12-12 | On-device conversion is lazy and in place: lxk runs lxconv on an unconverted aarch64 ELF the first time a guest opens it read-only or execs it, replaces the file atomically, and marks it with an xattr (converter version, mtime, size); Capstone core + AArch64 is vendored into the app | lxconv adds a PT_LOAD, and ld.so reads library headers from the file, so the file itself must be converted before the guest sees it; doing it at open covers apk, pip wheels and on-device compilers without per-tool hooks |
| 2026-12-12 | Kernel server in the root process (the app): virtual guest pids, process groups/sessions, kill across processes, and the tty state (termios, winsize, foreground group); clients over AF_UNIX datagram sockets. Signals to a process still starting are queued until it connects; a fork child holds signals that find an inherited SIG_IGN for 1 s | A vfork child needs its pid before its process exists; ^C/SIGWINCH must reach the foreground group wherever it runs; a child starts ~150 ms after fork returns, so `cmd & kill $!` in an interactive shell (SIGTERM ignored until the child resets it) would otherwise always lose the signal |
| 2026-12-12 | Extension processes are reused: after a guest exits, lxk resets the process (lxk_child_recycle) and it waits as a spare; former code ranges stay mapped and are adopted by a later MAP_FIXED of the same wrapper bytes at the same place; a job whose layout does not fit (lxk_image_fits) is handed back to a fresh process | A process launch costs ~90 ms (NSExtension); iOS never gives an unmapped code range back (even MAP_FIXED of a signed file: EACCES), and a fork child needs its parent's exact addresses. iPad: 100 × `/bin/true` from a shell 9.7 s → 0.77 s |
| 2026-12-12 | ptys: lxk's tty becomes a table in the kernel server (0 = the app console, 1.. = ptys); /dev/ptmx and /dev/pts/N opens are server requests returning socket ends, a pump thread per pty runs the line discipline between master and slave | Host ptys are denied (openpty EPERM); dropbear needs a pty for interactive logins, shells/editors need one |
| 2026-12-12 | lxk implements its own tty (line discipline over a socketpair; termios/winsize ioctls answered by lxk) | iPad probe: `openpty` → EPERM in the app sandbox, so host ptys are unavailable |
| 2026-12-12 | Strategy A' wrapper: one header page (MH_DYLIB, __TEXT r-x over header+ELF, __LINKEDIT = signature), ELF unchanged at file offset 16K; guest file offsets +16K in lxk | S4 PASS on device (signed on device, mapped by us) |
| 2026-12-12 | x18 renaming in lxconv (format v2): within a function (bounds: STT_FUNC symbols + `.eh_frame_hdr` FDEs), each x18 web (connected live range, backward liveness per instruction) is rewritten in place to a non-interfering register; if none is free, to a register the web never names, whose own value is parked in `lx_thread.x18` from the web's defining entries to its exits (stubs only there). Stubs remain the fallback: x18 live at an entry the CFG cannot see (function start, landing pad, branch from another function), indirect branches, data in the function, webs with a call/svc that need a spill, no function bounds. Assumes AAPCS64: x18 not an argument or return value, callees read x0–x8 and may write x0–x17; `ret` reads every register the function is not seen to clobber (GCC `-fipa-ra` callers may rely on it) | fp-matmul's inner loop had an x18 stub (3.6 vs 12.7 GFLOP/s native on iPad); under the harness the converted matmul now runs at native qemu speed [VERIFY on iPad: BENCH]. Alpine sample (4767 ELF, 1038 with x18): 334k of 514k x18 sites (65%) renamed, 162k of them via spill; stub bytes 19.3→10.5 MB; 48/48 differential run with --stomp. Conversion ~3–5× slower (Capstone over whole functions) |
| 2026-12-12 | Display: lxk emulates one DRM card (legacy KMS, dumb buffers = unlinked files, PRIME via fd dup) and two evdev devices (keyboard; absolute pointer 0..32767 like QEMU's usb-tablet); a static /sys tree for libudev-zero/libdrm. Frames go to `cfg->present` in the kernel server; the app copies them into an IOSurface and blits into a CAMetalLayer | Lets unmodified wlroots compositors (labwc) run with the pixman renderer and no GPU; GPU (ANGLE/MoltenVK thunks) comes later on top of the same output path |
| 2026-12-12 | Event fds: epoll on a kqueue, timerfd = dgram socketpair fed by a dispatch timer, signalfd takes blocked signals, memfd = unlinked file | Smallest mapping onto XNU primitives that libwayland/glib loops need; per process only (not inherited across fork) |
| 2026-12-13 | inotify: dgram socketpair per instance (one datagram per `inotify_event`), each watch a dispatch VNODE source on the path opened `O_EVTONLY`; directories keep a listing snapshot diffed on NOTE_WRITE/NOTE_LINK into IN_CREATE/IN_DELETE/IN_MOVED_FROM+TO (same inode, new name); regular children get their own VNODE sources (max 256 per process) for named IN_MODIFY/IN_ATTRIB; IN_CLOSE_WRITE is sent with every IN_MODIFY (no close tracking). Rejected: periodic polling (wakeups on battery) | glib GFileMonitor, foot/labwc config reload, fish; kqueue gives no names or child writes for a directory, so names come from the diff. Per process, like the other event fds [VERIFY on iPad: inotify] |
| 2026-12-13 | Stub sp realignment in lxconv (format v3): lxconv tracks sp % 16 forward through each function (0 at a function start per AAPCS64; `add/sub sp, sp, #imm` and pre/post-index sp writebacks move it; any other sp write, an entry that is not a function start, or disagreeing merges make it unknown). Where it is known non-zero, stubs `sub sp, sp, #k` before their sp push and `add sp, sp, #k` after the pop (the generic x18 stub also accounts for its instruction's own pre-index). Code without symbols or FDEs (hand-written asm: pixman NEON) gets a guessed function (ret-delimited spans merged while a local direct branch links them) for x18/tp stubs only, and only when an sp-misaligning op sits within 16 KiB before the site; svc stubs use real function bounds only. Unknown keeps the old stubs; lxk's SIGBUS emulation (signal.c `sp_align_fixup`) stays as the fallback, so a wrong guess costs speed, not correctness. Rejected: a stub prologue that needs no sp alignment (no free register or memory reachable without clobbering one first: TPIDR_EL0 is guest TLS, TPIDRRO_EL0 is read-only) | pixman's NEON fast paths (`stp x29, x30, [sp, #-16]!; sub sp, sp, #0xe8`) took one SIGBUS per x18 stub; libpixman: 132 stub sites now realign, which is all of the x18 stubs in its asm. Conversion time within noise (QtWebEngineCore 1.95 s, LLVM 5.4 s, unchanged): the analysis only runs on functions that contain such an op. Known limit: clone/vfork with a new stack issued from a realigning svc stub would give the child sp+k (no such code seen) [VERIFY on iPad: spalign] |
| 2026-12-13 | GLES/EGL thunks (M6 phase 1): guest `libEGL.so.1`/`libGLESv2.so.2` generated from the Khronos XML (fetched at pinned commits, sha256) call host ANGLE **directly** through a per-process table in lxk (`lx_thread` + `LX_THREAD_GL`, slot filled by name via `lxk_config.gl_proc` = ANGLE `eglGetProcAddress`); ABI marshalling is done in the guest thunk by giving the host function a prototype that is AAPCS64-identical to its Apple layout (sub-32-bit ints widened; stack args packed into words at Apple offsets). Installed in `/usr/lib/fairyland`, put first by `/etc/ld-musl-aarch64.path`. Rejected: a syscall-number range / "host call" svc with lxk-side marshallers (a full register save + lxk_entry per GL call, and lxk would need generated per-function code; the direct call costs ~5 instructions and needs nothing generated in lxk); replacing `/usr/lib/libEGL.so.1` (mesa upgrades would overwrite it silently); host function pointers cached in guest memory (a fork child has ANGLE at another address) | Same precedent as the vDSO: guest x18 is virtual, so host code can run on the guest thread unchanged; one table read per call keeps fork/recycle correct. CI (macos-15, macOS ANGLE `chromium-7151_rev1`): `gles` guest test |
| 2026-12-13 | Guest vDSO: lxk writes a 528-byte ELF (`<cache>/vdso.so`: Ehdr, PT_LOAD + PT_DYNAMIC, DT_HASH/SYMTAB/STRTAB, one symbol `__kernel_clock_gettime`, no versions) and maps it as signed guest code (normal wrapper path), passed as AT_SYSINFO_EHDR. Its code is a 4-instruction trampoline: TSD slot -> lx_thread -> `pad[2]` (`lx_vdso_clock_gettime`, Darwin C) -> `br`; that runs on the guest thread and stack with no register save (guest x18 is virtual, so Darwin code may use the real one; a signal there is delivered as in guest code). Also: hot syscall numbers (read, write, clock_gettime, gettimeofday, sched_yield, getpid, getppid) jump straight to their handler instead of walking the sys_* chain. Rejected: pointing the vDSO symbol at an lxk address (a forked child is a new host process with a new ASLR slide but inherits musl's cached vDSO pointer) | CI (macos-15): clock_gettime 90 -> 30 ns, getpid 50 -> 23 ns, getppid 43 -> 23 ns. [VERIFY on iPad: bench] |
| 2026-12-13 | Sparse fork images: fork writes only pages the child could not get as zero: per private/anon-backed range, `mincore` (any bit but Darwin's MINCORE_ANONYMOUS, which untouched anon pages also carry) marks touched or compressed pages; in a fork child, ranges mapped from its own image also count `SEEK_DATA` extents of that file (kept open as `lx_img_fd`, closed when no range maps it). Everything else stays a hole in the (ftruncated) sparse image, which the child maps copy-on-write as before. File-backed private mappings (ELF .data, guest MAP_PRIVATE files) and MAP_SHARED file mappings (DRM dumb buffers) are still copied whole. Rejected: anon memory as MAP_SHARED on a cache file so fork can hand over the file and both sides remap MAP_PRIVATE (every guest write becomes a dirty file page with writeback to flash; after the first fork the parent's own COW pages are again private and need copying; remap races with the parent's other threads); Mach VM transfer (no task ports between iOS extensions) | CI (macos-15, 3 interleaved runs each, old writer vs new): fork with a 1 GiB reservation, 1 page touched per MiB 806-1250 -> 88-97 ms; fork+exit+wait (small) 7-10 -> 6.4-6.9 ms; 64 MiB touched heap unchanged (50-71 ms, the bytes still go through the file); fork+exec / vfork+exec / posix_spawn unchanged (busybox ash uses vfork). Freeing a fragmented sparse image after its child exits slows the next few process starts (vfork+exec 8 -> ~25 ms right after the 1 GiB case) [VERIFY on iPad: mincore on compressed pages, APFS holes] |
| 2026-12-13 | ET_EXEC rebasing in lxconv (format v4), after S10 FAIL (iOS refuses a `__PAGEZERO` under 4 GiB, so 0x400000 is never free): output is an ET_DYN linked at 0; B = lowest PT_LOAD page. lxconv moves every address field by −B (entry, phdrs, sections, `.dynamic` address tags, symbol values incl. undefined ones with a canonical-PLT value, alloc RELA offsets, RELATIVE/IRELATIVE addends) and adds a PT_PHDR if missing (musl's static TLS and `dl_iterate_phdr` find the base through it). Absolute pointers in data are stored as value − B and listed in a new `PT_LX_RELR` (0x6c780001, SHT_RELR encoding, after the stubs); lxk `map_image` and the harness add the base to them before protecting segments; ld.so knows nothing about it. Pointer sources: `--emit-relocs` ABS64 if present (ABS32/16, MOVW_*, ABS64 in code are refused), else a scan of 8-aligned data words that hit the image: a code target must be a function start (symbols, FDEs, entry) or a PLT entry; no targets in symbol/string/hash/reloc/unwind tables or between sections; an unaligned target read from an ASCII-looking word must be a string start; an odd target must be text. Words in signed code pages can't be relocated: the R+X PT_LOAD is split at 16 KiB bounds into R / R+X / R when its `.rodata` (GNU ld puts it after `.text`) holds pointers; a pointer on a page shared with code fails the conversion (`-k` overrides). Large-model code (literal-pool / 4-insn movz-movk addresses, absptr `.eh_frame` encodings) fails the conversion. Checked off-device: non-PIE dynamic/static/split test programs (`--emit-relocs`: scan = relocations, 0 false positives, 0 missed) and Alpine 3.25 gcc 15.2 (11 ET_EXEC: cc1 169536 pointers, ~38 KB RELR) compiling hello.c and lxconv.c byte-identically under the harness with x18 stomping | No low mappings on iOS, and ET_EXEC code has no relocations to move it. Data pointers are the only position-dependent part of small-model code; the loader patch keeps ld.so unmodified. Risk: the scan is a heuristic (cc1's raw 176k candidates held ~5k string/hash-table hits and a packed uint16 table read as a pointer, all filtered by the rules above; a missed or false pointer corrupts silently). [VERIFY on iPad: rebased guests under lxk] |
| 2026-12-13 | /proc for processes: the kernel server holds per-process records (comm, exe, cwd, cmdline, environ, start time) next to pid/ppid/pgid/sid. A process **pushes** them (`K_SETINFO`, data in a pipe passed with the request) at exec (`lx_load`; an exec image pushes again right after connecting), chdir/fchdir and main-thread `PR_SET_NAME`; fork copies the parent's record. Readers ask the server (`K_PROCINFO` → unlinked temp file of `lk_pinfo` records); CPU time/RSS of other processes come from the server's `proc_pidinfo` on the host pid ([VERIFY] iOS sandbox; 0 if refused), a process's own from `getrusage`/`task_info`. `/proc` and `/proc/PID[/fd,/task]` open as temp files of `linux_dirent64` records behind a 64-byte guest-path header (`LX_DEV_PROCDIR`: getdents, `openat` relative to it, fstat as a directory). | pull (server asks the owning process) needs a second request path on client connections; pushes are rare (exec/chdir/prctl) and keep the server the single source for every process. Not modelled: zombies, other processes' thread counts, VmSize and fds. |
| 2026-12-13 | GPU compositing (M6 phase 2a): a dma-buf is the dumb buffer's shared file; each process maps it and wraps it in a no-copy MTLBuffer → linear MTLTexture → ANGLE EGLImage (`EGL_ANGLE_metal_texture_client_buffer`); our libgbm allocates dumb buffers; implicit sync = `glFlush` waits for the GPU once a process imported a dma-buf. Replaces the IOSurface-over-XPC plan | fds already cross processes (SCM_RIGHTS emulation, fork) and files are already shared mappings (S5), so no new IPC; one buffer kind for CPU (pixman, present) and GPU; Metal's no-copy buffers make the file pages the texture [VERIFY on iPad: file-backed no-copy buffers, render targets on linear textures] |
| 2026-12-15 | ET_EXEC scan: column check against integer fields. Alpine cc1 crashed at `-O3` (SIGBUS in `set_option`, on the iPad and, with the driver's `-mabi=lp64`, under the harness): 36 words of `cl_options` (`flags` and `flag_var_offset`, two uint16 in one word, e.g. 0x1ec0200 for offset 0x1ec) hit the image and were rebased, so the option's variable moved past `global_options`. Rule: in a data object with a sized symbol (`.symtab`/`.dynsym` STT_OBJECT, so exact extents) the element size is the period (≤ 64 words, divides the object, explains ≥ 90% of it) of the word kinds 0 / plausible / small (\|w\| < 64 KiB) / other; a plausible word in a column where `other` outnumbers `plausible` is an integer. cc1: 44 words dropped (the 36 plus 8 packed `insn_data` counts), `-O0/2/3/s/fast` output identical to the original under the harness. Corpus with `--emit-relocs` (sqlite, lua, capstone; clang+lld and gcc+bfd): no new misses, false positives unchanged (3 in unsized `.rodata`, 1 in musl's byte table `wtable`) | Struct arrays are where packed integers sit next to pointers; with exact extents one integer-majority column is strong evidence, and small values (NULL-ish, intptr tags) are no evidence so `void *` fields that mostly hold small integers keep their pointers. shortcut: objects without sized symbols (stripped ET_EXEC) get no column check; computed-goto tables (`&&label`, lua's `disptab`) are still missed by the scan. |
| 2026-12-15 | ET_EXEC scan column check: a field is an integer when non-addresses are more than half as many as plausible words (was: more). Alpine 3.25 g++ (gcc 15.2.0): every `cc1plus` run died at startup with `internal compiler error: in init_operators, at cp/lex.cc:214` (on the iPad and under the harness). `ovl_op_info` (`.data`, sized, 116 entries of 32 bytes: identifier, name, mangled_name, then `tree_code`:16 / `ovl_op_code`:8 / `flags`:8 packed in one word, e.g. 0x2180053) has 35 packed words that read as `.rodata` addresses and 33 that do not (0x402010f above the image, 0x1060146 into `.text` but no function start), so the old majority rule kept the 35 as pointers. cc1plus: 35 more words dropped (34 in `.rodata` as before), output identical to the original cc1plus under the harness with `--stomp` (`-O0/2/3/s/fast`, a `<compare>` file and one using `<format>/<ranges>/<regex>`). cc1, lto1, collect2, lto-wrapper (also ET_EXEC): converted bytes identical to before (cc1 44 drops, lto1 40); lto1 WPA and LTRANS output identical to the original. Corpus with `--emit-relocs` (sqlite, lua, capstone, static against Alpine 3.25 musl; clang+lld and Alpine gcc+bfd): scan vs relocations identical before and after (clang: sqlite 0 false positives / 0 missed, lua 0/83, capstone 3/55; gcc: 5/2, 0/85, 5/2; the misses are computed-goto and jump tables). Regression: `ovls` in `nopie.c` (48 in-image, 32 above: the old rule fails it) | In the binaries seen, a real pointer column has at most a stray non-address (1 in 37 in cc1's tables), while packed-integer columns have about as many non-addresses as hits: ints spread over the address space, and a large image (cc1plus is 46 MiB) catches many. shortcut: a pointer field whose non-null values are more than a third non-addresses (`&&label`s, tagged unions) loses its pointers; still no column check for unsized objects. |
| 2026-12-15 | Wayland EGL window surfaces (M6 phase 2b): the app renders into an ANGLE pbuffer; eglSwapBuffers blits it (y-flipped) into a dumb-buffer dma-buf and attaches it as a linux-dmabuf wl_buffer; libEGL dlopens libwayland-client and carries its own linux-dmabuf interface tables | ANGLE cannot make a window or pbuffer surface over our Metal textures; redirecting FBO 0 means rewriting many GL calls. One GPU blit per frame in the client, zero-copy to the compositor; no link-time libwayland dependency for non-Wayland users of libEGL |
| 2026-12-15 | **Proposed** (not decided; waits for S11): optional per-process JIT mode = debugger-prepared JIT window (`brk #0xf00d` universal protocol, broker on the laptop over USB first, in the host app later), lxk-private RW alias, fault-driven per-page W/X states with `svc`/`tpidr_el0` patching at W→X, memfd path for dual-mapping guests, no x18 rewriting in JIT code. See docs/JIT.md | Only route to writable executable memory for a dev-signed app; StikDebug treats every iOS 27 device except iPad8,11/12 as TXM, so the TXM protocol is the safe common path |
| 2026-12-15 | /proc/PID/{syscall,wchan,fd/,task/} for any pid: each thread records the syscall in flight (nr, x0-x5, sp, pc; valid while `in_sys`); another process's view is asked of that process: new kernel-server request `K_PROCDBG` forwards a pipe's write end to the target, whose reader thread hands it to a short-lived thread that writes threads + fd targets as text; the asker reads to EOF (2 s poll timeout). Pipes/sockets link as `pipe:[ino]`/`socket:[ino]` | Only the target knows its threads and fds; pushing them to the server on every syscall would tax the hot path, asking costs nothing until someone looks. The reader thread must stay free for replies (a vfork child asking its own host process would deadlock on a full pipe) [VERIFY on iPad: pipe st_ino nonzero; extension processes answer while in background] |
| 2026-12-15 | Zero-copy present: the kernel server wraps the flipped dumb buffer's file in a cached no-copy MTLTexture (same path as dma-buf import) and the app blits it into the CAMetalLayer; IOSurface memcpy kept only as fallback | removes a full-frame CPU memcpy + mmap/munmap per flip with no new IPC (the fd already reaches the app); dumb buffers stay plain files, so pixman, guest mmap and gles2 import are unchanged. Not IOSurface-backed dumb buffers: guest mmap would need mach_vm_remap of IOSurface memory and an IOSurface port over XPC [VERIFY], for the same zero CPU copies |
| 2026-12-15 | Shared futexes on `os_sync_wait_on_address`/`os_sync_wake_by_address_any/all` with the `SHARED` flags (iOS 17.4+/macOS 14.4+, availability-checked; the old 1→20 ms polling stays as fallback). A non-private FUTEX_WAIT sleeps in the host kernel in ≤50 ms slices (rechecking signals/exit/deadline); FUTEX_WAKE wakes in-process condvar waiters and then host-kernel waiters (this and other processes); requeue of host-kernel waiters wakes them instead. Timers: ITIMER_REAL and POSIX timers (`timer_create` … `timer_delete`, SIGEV_SIGNAL/NONE/THREAD_ID; musl's SIGEV_THREAD via `rt_sigtimedwait` + SI_TIMER siginfo) share one timer thread; execve keeps ITIMER_REAL, drops POSIX timers; ITIMER_VIRTUAL/PROF never fire | cross-process semaphores (Python multiprocessing) were up to 20 ms late per wake; the shared wait-on-address keys on the memory object, so processes mapping one file at different addresses meet [VERIFY on iOS: between extension processes]. A wake channel through the kernel server would cost an IPC round trip per wake |
| 2026-12-16 | Stubs save their scratch registers at guest sp - `LX_STUB_SP` (128; the generic x18 stub at sp - 144), not sp - 16, and `lxk_entry` builds its 784-byte frame on the lxk stack (`lx_thread.pad[0]`, always set before guest code) instead of the guest stack. LXCONV_VERSION 6, LX_ABI_VERSION 2 (every binary reconverts) | Linux never writes below a thread's sp on a syscall and Go relies on it: runtime·clone stores m/g/fn at -8..-32 of the child's new stack, the child does `svc gettid` and reloads them; the 16-byte push overwrote them (SIGBUS on iPad). 112 bytes of untouched space covers the known patterns; the kstack frame also stops lxk from overrunning small goroutine stacks. Test: `runtime/lxk/test/guest/redzone.c` (harness without `--stomp`, whose own signal frames land below sp, and lxk) |
| 2026-12-16 | An ELF that on-device lxconv cannot convert is never run: execve and PROT_EXEC mmap of it fail with ENOEXEC (ld.so: "Exec format error"; the lxconv reason is logged once). The "failed" xattr mark is keyed by LXCONV_VERSION and the file mtime/size, so a newer converter retries | running it unconverted crashed far from the cause (raw svc, x18, tpidr reads 0: libscudo gave rustc SIGSEGV at 0x1004); Linux also refuses a binary it cannot load |
| 2026-12-15 | JIT mode phase 2 (docs/JIT.md §3.6): opt-in per process (`lxk_config.jit_mib`, `LXK_JIT`). One debugger-prepared window per process, with an lxk-private `vm_remap` RW alias. The guest address of a JIT page is the prepared RX address. Guest RWX works by switching that mapping between rw- (W) and r-x (X) on faults. W to X patches `svc #0`/`mrs/msr tpidr_el0` through the alias (`lxconv_patch_jit`, stub pool in the window). No x18 rewriting in JIT code. A self-test at init leaves JIT off if rw- to r-x does not run [VERIFY on iPad] | S11: a prepared page runs only where it was prepared (5a-5c FAIL), and protection changes on it work (5d/5e). So the guest must use window addresses, and W/X has to be switched in place, not by remapping |
| 2026-12-16 | JIT mode: window pages are only r-- or r-x on the host. Guest stores into the window fault and are emulated (decoded, patched in a buffer, written through the RW alias). This replaces the in-place rw- <-> r-x switching | iPad: a prepared page that was rw- does not run again after r-x (self-test failed). r-- <-> r-x works (S11 5d), and store emulation costs ~4-6 µs per store (S11 5g) |
| 2026-12-16 | vfork child state is per-thread: the child's fd table, signal actions and cwd live in its vfork save (`struct lx_vview`, found through `t->vfork`); fd/signal/cwd accessors pick it when the calling (or target) thread runs a vfork child, the process-wide ones are never swapped. The child skips host `chdir` and the /proc cwd push. Known limits: umask stays host-wide (put back when the parent resumes); the child's dup of an epoll fd has no registrations | Linux vfork suspends only the calling thread; swapping process-wide state let the go command's netpoller see the child's table (epoll fd closed by exec -> epoll_pwait EBADF, "netpoll failed") and would let a child's `signal(SIG_DFL)` hit the parent's other threads |
| 2026-12-17 | Non-PIE Go executables (no relocations) are refused by lxconv; the rootfs makes `go build` PIE by default (`/root/.config/go/env`: `GOFLAGS=-buildmode=pie`) | Go's internal linker emits no relocations for ET_EXEC and Go data holds pointers the rebase scan rejects (string pointers into the unterminated go:string.* blob read as ASCII, moduledata etext is no function start): rebased, an on-device `go build` program died at startup (signal 11 at an unrelocated 0x265c24). A Go PIE carries R_AARCH64_RELATIVE relocations that ld.so applies |
| 2026-12-17 | Next desktop target: Phosh (phoc + phosh + squeekboard), docs/PHOSH.md. Launched like labwc (noop libseat, libudev-zero, lxk DRM, `startphosh`), without gnome-session and logind at first; phoc runs phosh directly under `dbus-run-session`. Fingers become a multitouch touchscreen (event2) instead of left clicks on the pointer | A mobile shell is driven by touch gestures and an OSK. phoc statically links its own wlroots but uses the same DRM/libinput/libseat paths and env vars as labwc. Real elogind needs cgroupfs and seat ownership; a login1 stub is the fallback if phosh needs one [VERIFY on iPad] |
| 2026-12-17 | JIT mode phase 3 (docs/JIT.md §3.7): (1) the window is placed at the top of the guest arena (iOS: an r-x mapping lxk makes there, prepared in place, checked by the self-test while the debugger is attached; fallback: the debugger-allocated window), and the arena ends below it, so guest code is mapped right under the window; anonymous private non-fixed mmaps whose hint is within 128 MiB of the window come from the window, whatever their protection. (2) After the faulting store, lx_jit_fault interprets the guest's next instructions (`jitemu.c`, AArch64 integer subset + GPR/SIMD loads/stores) until 1024 instructions pass without a window store (64k cap) or an instruction it does not run. (3) read/pread64 into the window go through a bounce buffer and the alias. mprotect(PROT_EXEC) on anything but signed code (`LX_VMA_EXEC`) is EACCES in every mode | (1) S11: a page runs only where it was prepared, so memory that becomes executable later (LuaJIT: mmap RW near `lj_vm`, mprotect RX per trace) must have a window address from the start; the hint is the only mmap-time sign, and placing the window next to the code makes the guest's own range check pass. All anonymous memory in the window was rejected: data there is r-- with emulated stores. (2) One fault per store (~4-6 µs) made emitting 64 KiB of code cost ~80 ms; interpreting costs tens of ns per instruction and needs no new device facts. (3) syscalls write with host permissions; the window is never host-writable. mprotect +X: macOS ran raw Linux code, iOS would kill the process |
| 2026-12-22 | SA_RESTART without a stub change: when a restartable syscall ends in EINTR, the signal frame's pc is the start of the svc stub (its `stp`, 20 bytes before the return address) with the original x0-x5 and the guest sp, so rt_sigreturn makes the call again | Same as Linux backing pc up to the `svc`; every stub format so far has that five-instruction shape (lxk checks the words, else EINTR), so nothing is reconverted. Not run on macOS or iOS yet [VERIFY] |
| 2026-12-22 | MAP_SHARED across fork: anonymous shared memory is an unlinked file in the cache; the fork image records, per shared mapping, a slot in the spawn fd array that no guest fd uses (one per distinct file and access mode), and the child maps the same file. System V shared memory and semaphores are kernel-server state (`sysv.c`; SEM_UNDO and attach counts dropped when a process goes); message queues are not implemented | servers (postgres, apache, nginx) and process-shared mutexes need writes seen on both sides; no change to the spawn interface [VERIFY on iPad: MAP_SHARED of a passed fd in an extension] |
| 2026-12-22 | Replaces the per-process event fds: eventfd, timerfd and inotify instances live in the kernel server, the guest's fd is a socket tagged with the object (SO_SNDTIMEO, as pidfds) and readable while there is something to read; signalfd stays per process and is made again after fork / in an exec image | one object across dup, fork, exec and SCM_RIGHTS without per-process tables. Cost: an eventfd write or read is a request to the app. Rejected: counters in a shared mapping (needs a second fd wherever the first travels, and a cross-process lock) [VERIFY on iPad: eventfork] |
| 2026-12-22 | execve (exec.c) does every failable check first, then the new image always starts on the main host thread: other threads leave at their next syscall, or are pulled out of guest code by the KICK handler; a main thread that calls exit(2) alone parks its host thread until the last thread ends or one execs | The pid must stay and tid == pid afterwards; the main host thread carries the process (lxk_run / lxk_fork_child unwind there). Not run on macOS or iOS yet [VERIFY] |
| 2026-12-22 | The kernel server owns the process tree: fork's status pipe goes to it (one kqueue thread watches them all), it keeps zombies, answers wait4/waitid, reparents to the nearest child subreaper or pid 1 (a pseudo process outside the process table) and delivers PR_SET_PDEATHSIG. A process is told of child events and its new parent by message; getppid stays local | A subreaper must be able to wait for processes it did not start, and /proc and kill must see zombies: neither works while only the original parent holds a child's status |
| 2026-12-22 | Job control parks the guest's threads where they would take a signal; the host process is never stopped. The client decides that a stop signal's action is to stop, the server confirms it (not in an orphaned group, no newer SIGCONT) and tells the parent. tty reads, TOSTOP writes and terminal changes ask the server first (one round trip each) | lxk's own threads (kernel connection, and in the root process the server) must keep running, and only the process knows its signal actions |
| 2026-12-22 | Pending signals are a process-wide set plus one per thread, with every siginfo in one queue (signal.c); signalfd and sigwaitinfo take from it, a signalfd's socket only carries wake bytes. Resource limits are lxk's own per process (never the host's, which would hit lxk's files), and only NOFILE, FSIZE and SIGPENDING are enforced | real-time signals must queue with values and reach whichever thread waits; full list of remaining gaps in docs/SYSCALLS.md |
| 2026-12-22 | Sound is a virtual card with the kernel's ALSA interface (`snd.c`): all PCM, mixer and slave-timer state lives in the kernel server, a guest fd is a socket naming it (readiness = the socket's), the DMA buffer is a shared file, mmap of status/control is refused (alsa-lib uses SYNC_PTR, as on non-coherent machines) and read/write copy into the buffer in the calling process. The DMA pointer moves when the host takes frames (`cfg->audio_start`: Audio Queues in the app, a WAV sink in lxkrun), and on the clock while it does not (no hook, interruption, background), so guests never see SUSPENDED. Volume is applied by lxk; rate conversion is the host's. The card's driver name is `FM801` so that alsa-lib's stock configuration makes `default` dmix/dsnoop | stock alsa-lib, PipeWire and PulseAudio work unchanged; no sound server of our own and nothing configured in the guest. Rejected: a PipeWire or Pulse endpoint in the host (only its clients would have sound). Semantics checked on Linux by running `snd.c` under stock alsa-lib, PipeWire and PulseAudio; the Darwin socket behaviour it rests on is [VERIFY] |
| 2026-12-22 | A socket never travels in an SCM_RIGHTS message alone: the server keeps the socket of a reply open until the client confirms it, and holds a copy of each socket a guest sends to another process until the receiver has it (10 s at most) (`kernel.c`, "sockets on their way") | XNU's `unp_gc` runs whenever any process closes a unix socket while an fd travels, and shuts down every travelling socket that no process has open (it looks for messages only in sockets that travel themselves). New processes lost their kernel connection (EIO from the next request), passed sockets, eventfds and ttys arrived at end of file, TCP connections were reset. `runtime/lxk/test/scmgc.c` measures it on a Mac |
| 2026-12-22 | EINTR reaches the guest only when a handler ran, or where Linux gives it after a stop. A call that a KICK ended for nothing (the signal is blocked, or taken already) is made again with its old deadline | Linux does not wake a call for a signal that is not delivered; sleeps and polls were cut short |
| 2026-12-22 | seccomp filters are run for real, by an interpreter in `lxk_syscall`, instead of being refused or accepted without effect | OpenSSH 10 ends the login when its filter cannot be installed; saying yes without filtering would tell a sandbox it is one. Cost for threads without a filter: one test per syscall. Compared with the kernel's verdict and result for 60000 random programs |
| 2026-12-22 | A pty's pump never waits for one side while the other has work, and the server finds out about a pty's last slave from `PROC_FP_SHARED` on its own copy, looked at shortly after a process closed a slave or ended | An echo written into a full output queue waited for the thread that empties it (^C during a flood hung the terminal); without the last close, whoever reads a master until EIO waited forever |
| 2026-12-23 | Speed, without caches that can go stale: a guest path with no symlinks is checked with one `fstatat(AT_SYMLINK_NOFOLLOW_ANY)` instead of a `readlink` per component (probed per host process; the walk stays for links and `..`); the mount table's change count is a shared mapping (`<cache>/.mntgen`), not a `stat` per lookup; only ELF files pay the conversion check at open; readdir no longer calls `telldir` per entry; fstat remembers per fd that no mount changes the result. Measured on macos-26 against m2-lxk (c20ca6e) in one job, with a second copy of the base as a noise control (`runtime/lxk/test/speed.sh BASE.tar BASE NEW`): open 26-35 -> 11 us, stat of a deep path 17 -> 8 us, of a missing one 6 -> 2 us, readdir of 1000 entries 1.0 -> 0.4 ms; process creation unchanged. Still dominant: starting the host process (4-5 ms of 5-6 ms per exec), writing a fork image (~11 ms per 32 MiB), kernel-server requests from a child (~21 us; eventfd write+read ~55 us), per-component permission checks for non-root users. Rejected for now: a shared-memory eventfd counter (the guest's one fd cannot make itself readable, so it needs a second fd that must follow it everywhere), parallel image writes (no consistent gain). `LXK_TIMING=1` logs process-creation phases | correctness over speed: nothing remembers what a path names [VERIFY on iPad: XNU honours AT_SYMLINK_NOFOLLOW_ANY in the app sandbox (the probe falls back to the walk if not), MAP_SHARED of the counter across extension processes] |
| 2026-12-24 | A host process runs one guest process after the other, on macOS too, and the server starts and keeps them (`kernel.c`, "host processes"; replaces the recycling of 2026-12-12 and the status pipe of 2026-12-22). `lxk_config.start` only starts a process and hands it one socket; `lxk_config.spares` of them wait. Each has a request connection (datagrams, the asking thread reads its own answer) and a stream on which only the server writes: signals, child events, jobs; its end is the end of the process. A fork or execve image is one block in the job; a fork's memory goes through a file that belongs to the host process and is used again, only the pages that were touched, mapped copy-on-write | Starting even an empty process costs about 4 ms on the test Mac and about 0.1 s on the iPad; each fork also made files and waited for the file system |
| 2026-12-24 | Every program and library has one address in all processes (`struct lx_place`: file identity -> address and wrapper name, in memory all processes share and only the server writes; lower half of the arena, bottom up). Not in a process in JIT mode: a JIT asks for memory near its program, and the window is at the arena's top. A file without a place, or whose place is taken, is mapped anywhere, and a fork child whose code then meets other code goes to a host process without a past (K_NOFIT) | Signed code can be neither replaced nor unmapped on iOS, so an earlier guest's code was in the way of a fork in a used host process. Now it is the same code, taken over with one `mprotect`: no file, no signature, no mapping |
