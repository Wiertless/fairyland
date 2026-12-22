# Optional JIT mode: research, design, spike plan

Status 2026-12-17: **S11 PASS (prepare protocol)**, see `docs/SPIKES.md`. Phase 2 (lxk JIT window, §3.6) runs on
the iPad (`jit ok`, 2026-12-16). Phase 3 (§3.7: window next to the guest's code, LuaJIT's mmap-RW-then-RX pattern,
batched store emulation, read() into code memory) is implemented and tested off the device; its device run is
pending. Anything that is not in `docs/SPIKES.md` (Results table) is an assumption and is marked [VERIFY].

Goal: let guest programs that generate machine code at run time (node/V8, Firefox SpiderMonkey, LuaJIT,
OpenJDK, .NET, QEMU TCG, FEX, llvmpipe, PCRE2 JIT, CPython 3.13+ JIT) run with their JIT on, **when the user
turns JIT mode on**. Default mode stays as it is: no anonymous `PROT_EXEC` (`runtime/lxk/mem.c` returns
`EACCES`), node runs with `--jitless`, and the other JITs are off.

## 1. Summary

- On stock iOS, a sideloaded app can get executable memory it can write to in one way only: a **debugger
  attaches** to the process. The process must have `get-task-allow`, and our dev-signed app has it. An
  attached debugger sets `CS_DEBUGGED`. `MAP_JIT` needs entitlements that a free account cannot get.
  `pthread_jit_write_protect_np` is unavailable on iOS. BrowserEngineKit is for approved EU browsers only.
- Since iOS 26, devices with **TXM** (Trusted Execution Monitor) need more than an attach and detach. The
  debugger must **prepare** ("bless") every executable region before the app detaches. StikDebug's script
  does this by writing one byte through debugserver to every 16 KiB page. The app then makes an RW alias of
  the RX region with `vm_remap` and writes code through it. Regions added after the detach need a new attach.
- **Is the M1 iPad on iPadOS 27 a TXM device? Unknown [VERIFY].** On iOS 26, M1 iPads (iPad13,x) count as
  non-TXM. On iOS 27, StikDebug treats **every device except iPad8,11/8,12 as TXM** (PR #416, 2026-06-17).
  StikJIT instead reads the `TXM` key of the device tree's `/chosen/memory-map` at run time. Even so, on an
  M1 iPad with iPadOS 26.5.2, flipping an existing mapping with `mprotect` failed. Only the
  prepare-and-dual-map path worked there (XeniOS #39). **Design for the TXM protocol on every device.** It
  also works on non-TXM devices when our own broker services the breakpoints.
- **Every guest process needs its own debugger session**, because each one is a separate extension process.
  The session only has to last through lxk's JIT setup (attach, prepare one large arena, detach), so the
  limit of one debugger per process does not matter. The cost per process is the attach latency, the time
  to prepare the pages, and resident memory for the prepared pages. None of these is measured yet [VERIFY].
  Only processes that need a JIT pay this cost.
- **Guest JIT code must be scanned before it runs.** XNU treats every `svc` as an XNU system call, with the
  number in x16, so a raw Linux `svc` runs whatever XNU call x16 happens to name. No cheap trap exists for it.
  lxk therefore makes the guest's code pages execute-fault after they are written. It patches `svc #0` and
  `mrs/msr tpidr_el0` (exact encodings) into branches to stubs, then makes the page executable. Most JITs
  already keep x18 free, because they also support macOS, iOS and Windows. Each JIT is checked with the
  x18-stomp harness.
- **Feasible, with one open question that decides the design (S11 step 5):** after the detach, can a page
  of the prepared region be mapped at a **fixed guest address**, and can that mapping later be replaced by the
  RW alias and back? If yes, every JIT style works through a per-page W/X state machine. If no, only guests
  that already use two mappings (.NET, `qemu split-wx`, sljit's protected allocator) run at full speed. Guests
  that write code at the same address they run it from (V8, LuaJIT, HotSpot) then need lxk to emulate each
  faulting store, which is slow.
- The smallest first step is the S11 spike. It uses a **broker on the laptop over USB**: `pymobiledevice3
  debugserver start-server --local-port` plus a small gdb-remote client that services `brk #0xf00d`. It
  needs no new app on the iPad. After that comes an lxk JIT arena with a test JIT under the qemu harness,
  then **LuaJIT**, then node without `--jitless`. An on-device broker, so the laptop is not needed, comes last.

## 2. Executable writable memory on iPadOS (sideloaded, dev-signed)

### 2.1 What does not work without a debugger
| Mechanism | Status on iOS for us | Source |
|---|---|---|
| `mmap(PROT_EXEC)` of anonymous memory, RWX | refused unless `CS_DEBUGGED` (and RWX needs `dynamic-codesigning` even then) | Project Zero "JITSploitation" 2020; Black Hat 2021 "Hack Different" (dual mapping since iOS 10) |
| `MAP_JIT` | needs `dynamic-codesigning` (Apple-only) or the BrowserEngineKit web-content entitlement | SDK `sys/mman.h` defines it; entitlement not grantable to free accounts [VERIFY: try in S11 step 1] |
| `pthread_jit_write_protect_np` | `__API_UNAVAILABLE(ios)` in the Xcode 27.2 SDK `pthread/pthread.h`; `pthread_jit_write_with_callback_np` is `ios(17.4)` but only for `MAP_JIT` regions | SDK headers (checked 2026-12-15) |
| BrowserEngineKit (`be_memory_inline_jit_restrict_*`) | EU, approved browser engines only | SDK `BrowserEngineCore.framework/Headers/BEMemory.h`; RESEARCH.md |
| Signing each piece of JIT output (S1/S2' style) | works without a debugger but only for **write-once** code, see 2.5 | S1, S2' PASS; this doc |

### 2.2 Debugger-attached JIT, by iOS version
- **iOS ≤ 18.x, and non-TXM devices on iOS 26.** An attach sets `CS_DEBUGGED`, and a detach leaves it
  set. The process can then map anonymous RX memory and make a `vm_remap` RW alias of it. Common tools:
  - StikDebug / StikJIT: on device, debugserver over a loopback VPN with a pairing file, iOS 17.4+.
  - SideJITServer (GPL-3.0, iOS 17.0–17.3, needs a computer on the network).
  - JitStreamer-EB (archived 2025-03).
  - Xcode/lldb.
  Source: StikJIT `INTEGRATION.md` ("Non-TXM: attaching and detaching the debugger is enough").
- **TXM devices on iOS 26+.** `CS_DEBUGGED` alone is not enough. The debugger must prepare each executable
  region before the app detaches. The StikJIT/StikDebug "universal" protocol (`Scripts/universal.js`,
  header "last updated 2026-03-29") works like this:
  - The app calls `brk #0xf00d` with the selector in **x16**:
    - x16 = 0 is `JIT26Detach`.
    - x16 = 1 is `JIT26PrepareRegion(x0 = addr or 0, x1 = len)`. It returns the RX address in x0.
    - x16 = 2 is `BreakSendJITScript(x0 = text, x1 = len)`. It adds handlers.
  - The debugger script resumes at pc + 4.
  - For prepare with x0 = 0, the script sends the debugserver packet `_M<len>,rx`, which allocates RX memory
    in the inferior.
  - `prepare_memory_region` then writes **one byte (`M<page>,1:69`) to every 16 KiB page**. StikJIT's
    `ScriptRunner.swift` sends these packets in batches of 128.
  - A `brk` with no debugger script attached kills the process with SIGTRAP.
  - The order of operations in the app: wait for `CS_DEBUGGED`, prepare every initial RX region,
    `vm_remap` the writable aliases, detach, mark JIT ready.
  - A region added after the detach needs a new attach.
  - Older convention, `legacy.js`, used by the UTM/Dolphin forks: `brk #0x69`, with x0 = addr and
    x1 = len already allocated by the app.
- **Which devices have TXM.** StikDebug `ProcessInfo+TXM.swift` decides this from the model and iOS version:
  - iOS 26 (version 3.1.5, 2026-06-01): iPhone ≥ 14.2 (A15+) and iPad ≥ 14.5 (M2+). So M1 iPad13,x is
    **non-TXM** on 26.
  - iOS 27 (PR #416 "Fix TXM detection on iOS 27", merged 2026-06-17): `hardware != "iPad8,11" &&
    hardware != "iPad8,12"`. That makes **iPad13,16 TXM on 27**.
  - StikJIT (repo pushed 2026-11-08) asks the device tree instead:
    `IORegistryEntryFromPath("IODeviceTree:/chosen/memory-map")` has a `TXM` key. Our app can make this
    call itself (S11 step 1).
  - Why iOS 27 differs [VERIFY]: the table change suggests Apple turned TXM on for A14/M1 with iOS 27, or
    that StikDebug chose the safe answer. The protocol works either way.
- **Evidence for M1 specifically:** XeniOS issue #39 (opened 2026-08-01, closed 2026-11-07) reports an
  iPad13,4 on iPadOS 26.5.2 with StikDebug 3.1.6 and `universal.js`:
  - The "flip with mprotect" path seemed to work but **never made the page writable**.
  - The prepare + persistent `vm_remap` dual-mapping path **worked** (games ran), after the reporter forced
    StikDebug's "TXM (Override)".
- **iOS 26.4 / 27 tooling notes:**
  - DDIs (developer disk images) became five-file cryptexes on 26.4 (StikJIT `INTEGRATION.md`).
  - Offline (airplane-mode) StikDebug stopped working for some users on 26.4 (piunikaweb, 2026-03-26).
  - The SideStore JIT page (status 2026-06-17) says "26.6 and 27 only work with a few apps". That means apps
    that adopted the new protocol.
  - Our pymobiledevice3 11.75.0 already mounts the DDI and runs DVT services on this iPad
    (`spikes/app/devloop.sh`). debugserver comes from the same DDI. `pymobiledevice3 developer debugserver
    start-server --local-port N` uses the userspace tunnel and needs no root (checked from `--help` only,
    not run).
- **iOS 27 changes known to us:** only the TXM table change above. No other JIT-relevant change was found
  [VERIFY].

### 2.3 Dual mapping
- One set of physical pages gets two virtual addresses:
  - **X**: RX, from the prepared region.
  - **W**: RW, created with `vm_remap(mach_task_self(), &w, len, 0, VM_FLAGS_ANYWHERE, mach_task_self(), x,
    FALSE /*share*/, &cur, &max, VM_INHERIT_NONE)` and then `vm_protect(w, RW)`.
  - UTM's iOS split-wx code for QEMU does this (qemu-devel, 2020-10), as do Husk `docs/02-jit-substrate.md`
    (source reading only, not run on a device), XeniOS and MeloNX.
- `mach_vm.h` is not in the iOS SDK. Use `vm_remap`/`vm_protect` from `mach/vm_map.h`.
- After writing through W, run `sys_icache_invalidate(x, len)` before running the code.

### 2.4 Broker options (who plays the debugger)
| Broker | Where | Fit |
|---|---|---|
| **Laptop over USB**: `pymobiledevice3 developer debugserver start-server --local-port 5555` + our gdb-remote client (`spikes/jit/jitbroker.py`, ~150 lines, a Python port of `universal.js`) | Fedora laptop, iPad on USB | Best for spikes and development: no extra iPad app, no VPN, scriptable. pymobiledevice3 is GPL-3.0, so we call it as a tool and do not vendor it |
| StikDebug app, URL `stikdebug://enable-jit?bundle-id=…&pid=…&script-data=<base64>` | on device (LocalDevVPN + pairing file) | Works with nothing extra from us, but every call switches to another app. Bad for a process that starts in the middle of a session. StikDebug is AGPL-3.0, used as a separate app |
| **Built-in broker in our host app** through `idevice` (MIT, Rust FFI) or StikJIT.xcframework (MPL-2.0) | on device; the host app (kernel server) attaches to extension pids | The end state: the host already knows every pid. It still needs a pairing file and a loopback VPN [VERIFY: can our host app use LocalDevVPN's tunnel without being the VPN app?] |

### 2.5 JIT without a debugger: "signed JIT" (write-once code only)
lxk can sign a page the way it signs converted ELFs: S1 shows signing on the device works, and S2' shows a
signed Mach-O wrapper can be mapped. When a guest does `mprotect(PROT_EXEC)` on anonymous pages, lxk can:
1. copy the pages and patch them (§3);
2. wrap and sign the copy on the device;
3. map it with `MAP_FIXED` over the same address [VERIFY: replacing an anonymous mapping with a signed one].

Limits:
- The address never becomes writable again. A signed code mapping can never be replaced or reused (M2/M3
  device findings).
- Each signing costs milliseconds [VERIFY].
- Freed code leaks address space.

It suits JITs that write code once and never write it again, such as LLVM ORC (`SectionMemoryManager`) and,
probably, CPython's copy-and-patch JIT [VERIFY]. It does not suit LuaJIT, V8, HotSpot or QEMU, which write
again into pages that already hold code. We don't need llvmpipe (ANGLE covers GL), and Alpine's CPython is
built without the JIT [VERIFY]. So this path has little value now. We keep it on record as a fallback that
needs no debugger.

## 3. Running guest JIT code under lxk

### 3.1 Why there is no trap-based svc
- XNU arm64 ignores the immediate of `svc`. The x16 value selects the call: positive for BSD, negative for
  Mach traps, 0 for the indirect call through x0.
- Linux code uses x16 as a scratch register (IP0), so a raw Linux `svc` runs whatever XNU call x16 names.
- SIGSYS (BSD) and EXC_SYSCALL (Mach) are raised only for *invalid* numbers, so they cannot be used as a
  trap.
- Conclusion: guest JIT code must not run until lxk has scanned it. This is the CLAUDE.md hard fact, and it
  also holds for JIT output.
- `brk #imm` is the only safe trap. Each one costs a signal round trip (µs [VERIFY]), so it is a fallback for
  sites that no stub can reach, not the normal path.

### 3.2 What needs patching in JIT output
| Site | In JIT code? | Plan |
|---|---|---|
| `svc #0` (0xd4000001) | rare: JITs call libc instead | patch to `b stub_svc`. Exact 32-bit match, so a data word causes a false rewrite with chance 2^-32 |
| `mrs/msr Xt, tpidr_el0` (32 encodings each) | .NET 8+ inline TLS on linux-arm64 [VERIFY]; LLVM code that uses TLS | patch to the existing TLS stubs. Exact match |
| x18 | most JITs reserve it because they target Apple/Windows too: QEMU TCG (`tcg/aarch64`: X18 reserved), V8 (platform register), .NET [VERIFY each]. **HotSpot allocates r18 on Linux** (reserved only with `R18_RESERVED` on Windows/macOS) [VERIFY]. LLVM uses it on a linux target unless `+reserve-x18` | no rewriting in JIT pages: data in code makes field matches unsafe. Detect with the x18-stomp harness for each JIT. Fix by configuration or a rebuild: OpenJDK with `R18_RESERVED`, llvmpipe with `+reserve-x18` in `GALLIVM_MATTRS`, the same pattern as the GHC decision |

Stubs need a `b` within ±128 MiB. lxk keeps a stub pool inside the JIT window (§3.3), so every JIT page can
reach it. `lxconv` gets a runtime entry point that reuses `stub_svc`/`stub_mrs_tp`/`stub_msr_tp`:
```c
// Patches svc #0 and mrs/msr tpidr_el0 words in [va, va+4n), writing through rw (an alias of va).
// Stubs go to pool (also reachable from va). Returns sites patched, -1 if a stub is out of range.
int lxconv_patch_jit(uint32_t *rw, uint64_t va, size_t n, struct lxconv_stubpool *pool, struct lxconv_stats *st);
```
Stubs are keyed by site address. A page that is rewritten and scanned again reuses its stubs.

### 3.3 Mapping guest PROT_EXEC requests: the JIT window and per-page W/X states
At process start in JIT mode, lxk reserves a **JIT window** (default 256 MiB, ≤ 4 GiB VA budget per the M2
device findings). The broker prepares it once, through the `brk #0xf00d` protocol in the lxk init path,
before the guest runs. lxk keeps:
- **X**: the prepared RX region.
- **W**: one RW alias of the whole window, private to lxk. It is used for patching and for the guest's
  write views.

Guest addresses come in two cases:
- **Guest address = window address.** This is for `mmap(NULL, …, PROT_EXEC)`, or for an `mmap` with
  `PROT_EXEC` whose hint lies in the window. lxk hands out ranges of the window. LuaJIT's mcode hint (±128 MiB
  of `lj_vm`) needs the window near the LuaJIT binary. lxk places libraries itself, so it can put the window
  there.
- **Guest address chosen earlier.** For example, `mmap(RW)` and later `mprotect(RX)`: LuaJIT, LLVM, CPython,
  V8's code range reservation. This case needs a **window page remapped at a fixed guest address**
  (S11 step 5). Without that, lxk can only fail the `mprotect`, and the guest's JIT setup fails (LuaJIT falls
  back to the interpreter; V8 aborts).

Per 16 KiB guest page, lxk runs a state machine. It needs S11 step 5c: the RX mapping at a guest address can
be replaced by the RW alias and back.
- **W** (guest may write): the guest address maps the window's RW alias (not executable). The guest writes
  directly.
- **X** (guest may execute): the guest address maps the window's RX alias.
- Moving from W to X happens on an exec fault at the address, on `mprotect(…PROT_EXEC)`, or on
  `membarrier(SYNC_CORE)`. lxk takes the per-process JIT lock, runs `lxconv_patch_jit` on the page through
  the lxk alias, runs `sys_icache_invalidate`, and remaps the address to RX.
- Moving from X to W happens on a write fault (only if the guest has `PROT_WRITE`) or on
  `mprotect(…PROT_WRITE)`. lxk remaps the address to RW.
- Pages the guest maps RWX start in W.
- A page that switches more than N times a second becomes **sticky X**: it stays RX, and lxk emulates
  writes to it in the SIGBUS/SIGSEGV handler. The handler decodes the store, performs it on the RW alias,
  re-scans the 4 words around it and advances pc. This is the same handler path as `sp_align_fixup` in
  `signal.c`. It stops ping-pong for code that is patched while it runs (HotSpot call-site patching).

Guests that already use two mappings (a memfd mapped twice) fit without step 5c:
- .NET (`DOTNET_EnableWriteXorExecute=1`, the default since .NET 7).
- `qemu -accel tcg,split-wx=on`.
- sljit's protected allocator.

Here lxk backs the memfd with window pages:
- an RX mapping of it gets a window range;
- an RW mapping gets a `vm_remap` alias anywhere (no fixed address needed);
- the alias stays read-only until the first write, so lxk sees "written" (a write fault: make the RX side
  non-executable) and "about to run" (an exec fault: patch, then make it RX again);
- the toggles use `vm_protect` only, within the max protection [VERIFY: S11 step 5d].

How each guest JIT treats code memory:
| Guest JIT | Code memory on linux-arm64 | lxk path |
|---|---|---|
| LuaJIT 2.1 | mcode area RW→RX `mprotect` per trace commit (`LUAJIT_SECURITY_MCODE`=1 default), hint near `lj_vm` | state machine, step 5c; or window at hint |
| V8 (node) | code space RWX, no switching outside Apple/PKU [VERIFY for Alpine's node] | RWX → W, exec fault → X; ping-pong with concurrent compile threads, use sticky X |
| SpiderMonkey | W^X by `mprotect` toggles (default) [VERIFY] | state machine |
| OpenJDK HotSpot | RWX code cache, runtime call-site patching, **x18 allocatable** | rebuild with `R18_RESERVED` + sticky X |
| .NET 7+ | memfd double mapping (W^X default) | memfd path |
| QEMU TCG | RWX by default; `split-wx=on` uses memfd | `split-wx=on` |
| PCRE2 (sljit) | default allocator RWX `mmap` [VERIFY for Alpine build] | RWX → W/X; small and write-once |
| CPython 3.13+ JIT | `mprotect` RW→RX per executor; not built in Alpine [VERIFY] | state machine or signed JIT |
| LLVM ORC (llvmpipe) | RW → `mprotect` RX per object, write-once | state machine or signed JIT |
| FEX | large RWX code cache [VERIFY] | state machine; ROADMAP side track |

### 3.3a What S11 decided
S11 step 5 failed: a prepared page runs only at the address where it was prepared. Remapping it anywhere else,
or swapping RX and RW mappings at a fixed address, gives a page that does not run. So the per-page state machine
above cannot move pages to guest-chosen addresses. Guest executable memory must have window addresses. §3.6
describes what lxk does instead.

### 3.4 Cache maintenance and membarrier
- Linux JITs flush caches in user space (`__clear_cache`: `mrs ctr_el0`, `dc cvau`, `ic ivau`, `dsb`, `isb`).
  No syscall happens, so lxk cannot hook it. Exec faults are what tell lxk that code is about to run.
  Whether EL0 `ctr_el0`/`dc cvau`/`ic ivau` work on iOS is [VERIFY: S11 step 6]. Converted Linux binaries
  run them today without reported faults, but nobody has tested it on purpose.
- When lxk patches a page it writes through its own alias. It then runs `sys_icache_invalidate` on the
  RX address. The faulting thread resynchronizes on exception return. Other threads cannot be running the
  page, because a page in W is not executable.
- `membarrier`: lxk returns ENOSYS today (`misc.c`). In JIT mode:
  - `MEMBARRIER_CMD_PRIVATE_EXPEDITED[_SYNC_CORE]` becomes a forced IPI to every thread, the way .NET does
    it on macOS (`thread_get_register_pointer_values` on each thread), plus a W→X pass over pages
    marked dirty.
  - `QUERY` reports both commands.
  - Guests that get ENOSYS fall back (.NET uses an `mprotect` trick), so this is an optimization.

### 3.5 Testing off the device
- Everything except the prepare step runs under the qemu harness: the harness builds the window from a
  memfd mapped twice (RX + RW) on Linux.
- A new guest test, `runtime/lxk/test/guest/jit.c`, would cover each style: RWX, `mprotect` W^X, memfd
  dual mapping, code with `svc`, `mrs tpidr_el0`, and code rewritten in place. It runs with
  `--stomp` like every rewriter change.
- Then LuaJIT `-jon` against `-joff` output, and node without `--jitless` running a small test suite.

### 3.6 Implemented: lxk JIT window (phase 2, 2026-12-15)
Code: `runtime/lxk/jit.c`, `lxconv_patch_jit` in `tools/lxconv/lxconv.c`, hooks in `mem.c`, `signal.c`, `vm.c`.

**Turning it on.** Set `lxk_config.jit_mib` to the window size in MiB (`lxkrun`: environment `LXK_JIT=MiB`).
The default is 0, which keeps today's behaviour: anonymous `PROT_EXEC` gets `EACCES`. JIT mode covers the
`lxk_run` process only. Fork children do not get it.

**Window setup** (`lx_jit_init`, at `lxk_run`):
- iOS:
  1. lxk logs `JIT WAITING who=lxk pid=N` and polls `CS_DEBUGGED` for up to 60 s.
  2. It calls `JIT26PrepareRegion(0, len)` and makes the `vm_remap` RW alias while the debugger is still
     attached, as S11 did. Then it calls `JIT26Detach`.
- macOS (CI): anonymous r-x memory plus a `vm_remap` alias. There is no TXM, and the process has no hardened
  runtime.
- The layout:
  - the guest pages;
  - a 256 KiB stub pool;
  - one self-test page.
- The window is at most 128 MiB, so every page is in `b` range of the pool.

**Guest view: one address per page, the prepared one, only ever r-- or r-x.** The first version switched the
mapping between rw- and r-x in place. On the iPad (2026-12-16, iPadOS 27) a prepared page that has been rw- never
runs again: the self-test failed and JIT mode stayed off. S11 5d showed that r-- <-> r-x works, so lxk now emulates
stores:
- A page the guest may execute is r-x. Every other mapped page is r--. A page is patched (svc/tpidr through the
  alias) when it becomes executable.
- Every guest store into the window faults. `lx_jit_fault` decodes the store: str/strb/strh/stur/sttr/stp/stnp for
  GPR and SIMD registers, unsigned offset, imm9 pre/post, register offset, and `dc zva`. It then:
  1. builds the new words in a buffer;
  2. patches them there if the page is executable, so another thread running the page never sees a raw `svc`;
  3. writes them as aligned words through the RW alias;
  4. invalidates the icache;
  5. applies writeback and steps pc past the store.
- No exec faults are involved, and no W/X state machine. Code that writes into its own page works.
- Cost: one fault per store, about 3.6-5.6 µs (S11 5g). A 4-byte instruction costs a fault, so emitting 1 MiB
  of code is about 1.2 s. The upgrade path (a `shortcut:` in the code) is to emulate the run of consecutive stores
  that follows in the same fault.
- Not emulated, so the guest gets SIGSEGV and lxk logs `store not emulated`: atomics, exclusives, `st1`..`st4`.
- [VERIFY]: `dc zva` assumes 64-byte blocks.
- The self-test now checks r--, a store through the alias, r-x, run, twice.

**Guest requests served from the window:**
- `mmap` of anonymous memory with `PROT_EXEC`, including RWX. The hint is used if it is free inside the window.
- Anonymous `MAP_FIXED` inside the window. `MAP_FIXED` with `PROT_EXEC` outside it gets `EACCES`.
- `munmap` and `mprotect` of ranges inside the window.

**Patching.** `lxconv_patch_jit` patches `svc #0` and `mrs/msr tpidr_el0`, matched by exact encoding. It uses the
same stub shapes as `lxconv_convert` (iOS target), placed in the pool. Stubs are keyed by (site, word): a page that
is rewritten and patched again reuses them. It does not allocate, because it runs in the fault handler. x18 is
not rewritten (§3.2). `mrs ctr_el0` in JIT code goes through the existing SIGILL emulation.

**Tests:**
- `tools/lxconv/test/jitpatch.c` runs in `make -C tools/lxconv test`, on Linux. It maps a memfd twice (writable,
  and a read-only view standing in for RX) and checks the patched words, the stubs, stub reuse, a full pool and
  the branch range.
- `runtime/lxk/test/guest/jit.c` runs in lxk on macOS CI (`runtime/lxk/test/run.sh`). Without `LXK_JIT` it must
  print `jit off`. With `LXK_JIT=16` it must print `jit ok`. It covers:
  - getpid through a raw `svc` in RWX memory;
  - `mrs/msr tpidr_el0`;
  - code rewritten in place, with the svc at the same site and at a moved site;
  - two pages;
  - W^X through `mprotect`;
  - `MAP_FIXED` into the window.
- The same binary run under plain `qemu-aarch64` (real Linux) prints `jit ok`, which checks the test itself.
- iPad: spike `JIT`, run with `spikes/jit/run_jit.sh`.

**Limits** (each one is a `shortcut:` in the code; phase 3, §3.7, lifted the first three for the common cases):
- Anonymous memory mapped outside the window cannot become executable (mmap RW then mprotect RX). §3.7: mappings
  hinted near the window come from it.
- Syscalls that write into the window get `EFAULT` (the host mapping is never writable). §3.7: read/pread64 work.
- One fault per store. §3.7: batched.
- Fork children lose the window. `/proc/PID/maps` does not show it.
- Free pages are r--, not ---.
- No memfd dual mapping (.NET, `qemu split-wx`).
- `membarrier` still returns ENOSYS.

### 3.7 Implemented: phase 3 (2026-12-17): memory that becomes executable later, batched stores, read()
Code: `runtime/lxk/jit.c`, `runtime/lxk/jitemu.c`, hooks in `mem.c`, `vm.c`, `lxk.c`, `proc.c`.

**The problem.** Real JITs do not ask for executable memory at `mmap` time:
- LuaJIT 2.1 (`lj_mcode.c`, checked against the v2.1 branch; Alpine 3.25 ships 2.1_p20251030): `mmap(hint, 64 KiB,
  RW)` with 64 KiB-aligned random hints inside ±64 MiB of `lj_vm_exit_handler` (its branch range), drops areas out
  of that range, then `mprotect(RX)` when a trace is committed and `mprotect(RW)` to patch or emit the next one. If
  no hint lands in range it maps anywhere (hint 0) and moves its range there. A failed `mprotect` is fatal (exit).
- V8 (phase 4): reserves its code range (`PROT_NONE`, up to 128 MiB on arm64, random hint) and makes pages RWX or
  RW/RX with `mprotect`, depending on the build [VERIFY Alpine's node].

S11 says a page runs only at the address where it was prepared, so memory that becomes executable later must have a
window address from the moment it is mapped. lxk cannot tell code from data at `mmap` time. Options considered:
- All anonymous memory in the window: data pages there are r-- with emulated stores, orders of magnitude slower,
  and the window (≤ 128 MiB, prepared and resident) is too small for a heap. Rejected.
- Move pages into the window at `mprotect(+X)`: impossible, the guest address is fixed (S11 5a-5c).
- **Hint near the code** (chosen). The window is placed at the top of the guest arena; lxk maps top-down, so the
  interpreter, the executable and its libraries land right below it. A private anonymous non-fixed `mmap` whose hint
  is within 128 MiB of the window comes from the window (the hint itself if free there, else first fit), whatever
  its protection. LuaJIT's hints are all within ±64 MiB of `lj_vm`, which is a few MiB below the window, so every
  probe gets a window address inside its range. Hint-less mappings (musl malloc, thread stacks, ld.so) never do.
  If the window is full the mapping is an ordinary one, and LuaJIT's later `mprotect(RX)` fails: the window must be
  larger than the code the guest keeps (LuaJIT: `maxmcode`, 2 MiB by default in 2.1, so any window of 4 MiB or more).
- V8 under this rule: its random code-range hint is almost never near the window, so node needs a placement rule
  of its own in phase 4 (e.g. route `PROT_NONE` reservations of exactly the code-range size, or patch the hint).
- `mprotect(PROT_EXEC)` on anything that is not signed code (`LX_VMA_EXEC`) now returns `EACCES` in every mode
  (macOS made such memory executable and ran raw Linux code; iOS would kill the process on the first fetch). LuaJIT
  without JIT mode therefore exits at its first trace ("JIT protection failure"): run it with `-joff` there.

**Window placement.** `lx_jit_init` asks for the window at `arena_hi - len` and, if it gets it there, ends the arena
below it (fork children reserve the smaller arena).
- iOS: lxk maps `r-x` anonymous memory there, the debugger prepares that range (`JIT26PrepareRegion(addr, len)`,
  `jitbroker.py` writes one byte per page as for its own allocations), lxk makes the alias and runs the self-test
  **before** the detach. If any step fails, lxk restores the arena reservation and asks for a debugger-allocated
  window as in phase 2 (then LuaJIT's range rarely meets it: its probes fall back to ordinary memory, see above).
  [VERIFY on iPad: a range the app mapped itself can be prepared; S11 prepared only debugserver-allocated ones.]
- macOS (CI): the same `r-x` mapping, no prepare.

**Batched stores** (`jitemu.c`). One fault per store (~4-6 µs) made emitting 64 KiB of code cost ~80 ms. Now the
fault handler emulates the faulting store and then keeps running the guest in a small AArch64 interpreter:
- Integer data processing (immediate and register forms: add/sub/adc/logical/move wide/bitfield/extr/shifts/
  csel/ccmp/mul/div/clz/rev), branches (b, bl, b.cond, cbz, tbz, br, blr, ret), loads and stores of GPRs and SIMD
  registers (single, pair, literal; all addressing modes), `dc zva`, `dc cvau`/`ic ivau` (no-ops: window stores are
  invalidated as they land), barriers, `mrs ctr_el0` (the same value as the SIGILL emulation), `mrs/msr nzcv`.
- Memory: window pages by the guest's protection (stores go through the alias and are patched as before), arena
  pages by their mapping record (`lx_vm_prot`). Instruction fetch only from guest-executable pages. Anything else
  (host memory, the stub pool, unmapped, svc stubs' host calls, FP arithmetic, atomics, exclusives) stops the run
  **before** the instruction; the state is at an instruction boundary and the guest goes on natively there.
- It stops 1024 instructions after the last window store, or at 65536 instructions in all, so a guest that is done
  writing code returns to native speed quickly. Signals that arrive meanwhile are handled when it returns.
- Checked against the CPU: `runtime/lxk/test/jitemu.c` runs ~50,000 random instructions of every class jitemu
  takes, once in jitemu and once natively, and compares registers, flags, SIMD registers and memory (`make -C
  tools/lxconv test`: qemu-aarch64 on x86, native on the arm64 CI runner).
- Counters: `/proc/self/status` of a JIT-mode process has `LxkJit: F faults, S stores, I instructions emulated`.

Measured (`runtime/lxk/test/guest/jit.c` bench, CI macOS; numbers in the CI log `jit bench` line): emitting 16,384
instructions one call each (LuaJIT style, backwards) and a 64 KiB `memcpy` into RWX memory. Without batching each
store was a fault (16,384 and 8,192 faults); the test fails below 50 stores per fault.

**read()/pread64 into the window** go to a bounce buffer (≤ 1 MiB, a short read beyond) and are copied in through the
alias, patched when the page is executable. Permission is checked first, so no data is lost on EFAULT. Other
syscalls that write guest memory (readv, recvmsg, ...) still get EFAULT there.

**Fork** (not changed): the child is a new host process without a prepared window (preparing needs the debugger
again, §4). Its window addresses are unmapped, so copied JIT code or data there faults. Options for later: the
broker prepares children too (`K_JIT` at fork), or the child gets the window pages as plain r-- data and the
guest's JIT recompiles (LuaJIT flushes on error; V8 does not).

**Tests:** `runtime/lxk/test/guest/jit.c` (also checks itself on Linux under qemu) adds read() into RWX memory,
LuaJIT's pattern (mmap RW with a hint 32 MiB above `main`, write, mprotect RX, run, RW, patch, RX, run) and the
batching bench. `runtime/lxk/test/run.sh` runs `luajit` (CI's `FAIRY_PKGS` has it) with `-joff` and with
`LXK_JIT=32`: the hot loop must give the interpreter's result and compile at least one trace.

**iPad:** `spikes/jit/run_jit.sh` (spike JIT): `/opt/lxtest/jit` (with the bench line), then `luajit` with the same check as CI when the guest has it (`apk add luajit` once, e.g. over `spikes/app/devssh.sh`).

## 4. Processes: one debugger per process
- Each guest process is its own extension process (S5), so each needs its own attach. With the TXM
  protocol, the session lasts only through lxk's JIT setup (attach → `JIT26PrepareRegion(0, window)` →
  `vm_remap` alias → `JIT26Detach`). No debugger stays attached while the guest runs. So the limit of one
  debugger per process does not matter, and debugserver sessions run one after another, not in parallel.
- **Only processes that need it pay.** lxk asks for JIT at exec time, when the image is on the JIT list
  (node, luajit, java, dotnet, qemu-*, firefox content processes) or `LXK_JIT=1` is set. Other processes stay
  in default mode. A process that did not ask still gets `EACCES` on anonymous `PROT_EXEC`, as today. So
  configs such as `--jitless` stay correct when no broker is present.
- Flow:
  1. lxk sends `K_JIT` to the kernel server.
  2. The host asks the broker to attach to the pid.
  3. lxk polls `csops(CS_OPS_STATUS) & CS_DEBUGGED`, bounded (10 s).
  4. lxk issues the `brk` protocol. This must never happen without `CS_DEBUGGED`, or the process dies of
     SIGTRAP.
  5. If step 3 times out, the process runs without JIT: lxk sets `--jitless`-style defaults and logs a
     warning.
- **Signals while attached:** debugserver stops the process for every signal. `universal.js` passes them on
  with `vCont;S`. The session finishes before the guest starts, so lxk's own signal use (kicks, SIGBUS
  emulation) is not affected.
- **Reuse:** extension processes are already reused (M3 findings). A process that has its JIT window keeps
  it, so the pool of started processes can hold "JIT-ready" processes, prepared in the background before a
  guest needs one.
- **Cost per process (all [VERIFY], S11 measures them):**
  - attach and detach latency over USB (guess: 0.3–2 s);
  - prepare time: 16,384 `M` packets for 256 MiB, in batches of 128;
  - resident memory: each prepared page has a dirtied byte, so it is resident until the compressor takes it.
    Up to 256 MiB per JIT process; the pages are mostly zero, so they should compress well;
  - address space: the window size.
  - If preparing is slow, use a smaller window (32–64 MiB) and attach again to grow it, which is a second
    session (step 5f).
- **Extensions:** debugserver must be allowed to attach to an extension pid. The extension needs
  `get-task-allow` from its own dev profile [VERIFY: S11 step 7].

## 5. Recommended design and phases
**Design:** JIT mode is per process and opt-in.
- An lxk **JIT window**, prepared once per process through the `brk #0xf00d` universal protocol and serviced
  by a broker we control.
- An lxk-private RW alias.
- Per-page W/X states, driven by faults and by `mprotect`.
- Patching of `svc`/`tpidr_el0` sites when a page moves from W to X, through `lxconv_patch_jit`.
- A memfd path for guests that use two mappings.
- Sticky X with write emulation for pages that switch too often.
- No x18 rewriting in JIT code. JITs that use x18 are configured or rebuilt.
- The same code path on TXM and non-TXM devices.

Phases (each needs the one before it):
1. **S11 spike** (device, §6). It decides between the full state machine (if step 5c passes) and
   "window address + memfd guests only" (if it fails). No lxk changes.
2. **lxk JIT window + harness emulation** (off the device; done 2026-12-15 as §3.6, device run pending): `mem.c` accepts anonymous `PROT_EXEC` in JIT
   mode, plus the window allocator, the W/X state machine, `lxconv_patch_jit`, and `jit.c` guest tests under
   qemu with `--stomp`. Device run: the `jit.c` test in an extension with the laptop broker.
3. **LuaJIT** (first real app: small, `mprotect` W^X, easy to compare with `-joff`). Done off the device
   2026-12-17 (§3.7): window next to the code, hinted mappings from the window, batched store emulation, read().
4. **node without `--jitless`** (RWX, threads; sticky X). Measure `npm install` and a JS benchmark against
   `--jitless`.
5. **On-device broker** in the host app (idevice FFI + pairing file + loopback VPN), so JIT mode works
   without the laptop. UI toggle: "JIT mode (needs pairing)".
6. Others: SpiderMonkey, OpenJDK (rebuilt with `R18_RESERVED`), PCRE2, FEX side track.

Rejected for now:
- Trap-based `svc`: unsafe, §3.1.
- Rewriting x18 in JIT code: data in code makes it unsafe.
- A debugger kept attached for the whole run: every signal would stop in the debugger, and the session
  could be killed while the app is in the background (Husk doc).
- Signed JIT as the main path: write-once code only, §2.5.

## 6. Spike S11 (device, NOT RUN)
Artifacts (built 2026-12-15; compile-checked with `xtool dev build`, not run on the device):
- `spikes/app/Sources/Spikes/s11.c`: autorun ID / button `S11`. It runs in the app, then in one extension.
- `spikes/jit/jitbroker.py`: gdb-remote client for debugserver. It sends `vAttach;<pid>` and services
  `brk #0xf00d` (x16 = 1 prepare, x16 = 0 detach). It passes every other stop on to the process, and each
  step has a timeout. Off-device test against a fake debugserver: `python3 -I spikes/jit/test_jitbroker.py`.
- `spikes/jit/run_s11.sh`: one command for the whole run (below).

TXM status is decided by behaviour, not by the device tree. SPIKE_TXM showed that apps on iPadOS 27 see a
filtered `/chosen/memory-map`, so the `TXM` key check is inconclusive. Step 3 below tests the "plain" path:
our own anonymous r-x mapping plus an RW alias while debugged, never prepared. The plain region and the
prepared region are each called again after the detach, and the log ends with a line
`S11 VERDICT <who>: ... -> attach+detach is enough | prepare protocol needed | no JIT path worked`.

**Run** (in `dev`, iPad plugged in and unlocked, DDI mounted): `timeout 1900 sh spikes/jit/run_s11.sh`
(add `--no-install` to skip the build). The script:
- installs and launches the app with autorun `S11,N<nonce>`;
- polls `spike.log` for `S11 WAITING who=app|ext pid=N`;
- for each pid, starts `pymobiledevice3 developer debugserver start-server --local-port 5555` and runs
  jitbroker against it;
- prints this run's log. Broker logs go to `/tmp/fairyspikes-s11/`.

What the app does, step by step:
1. Before any debugger, the app logs:
   - `csops` flags (expect `CS_GET_TASK_ALLOW`, not `CS_DEBUGGED`);
   - whether `mmap(MAP_ANON|MAP_JIT, RWX)`, anonymous `mmap(RX)` and `mprotect(rw- to r-x)` fail (expect
     EPERM/EACCES).
2. The app logs `S11 WAITING who=app pid=N` and waits up to 90 s for `CS_DEBUGGED`. run_s11.sh attaches
   jitbroker.
3. Plain path, while debugged: anonymous `mmap(r-x)` plus a `vm_remap` RW alias, then write and call
   (expect 31). Also the single-mapping flip: anonymous rw-, written, `mprotect` r-x, call (expect 32).
4. Prepared path:
   1. `JIT26PrepareRegion(0, 64 MiB)` then `vm_remap` RW alias;
   2. writes `mov w0,#42; ret` through the alias, flushes the icache and calls the RX copy (expect 42);
   3. in the app only, `JIT26PrepareRegion(0, 512 MiB)`, timed, with memory before and after;
   4. `JIT26Detach`;
   5. writes 43 and calls the prepared copy again after the detach;
   6. writes 33 and calls the plain region again (step 4f).
   Record: attach time, prepare time per MiB, `os_proc_available_memory()` before and after.
5. After the detach, still in the app:
   - a. `vm_remap` an RX page anywhere, then call it;
   - b. `vm_remap` it with `VM_FLAGS_FIXED` over a `PROT_NONE` reservation at a chosen address, then call it;
   - c. replace that RX mapping with the RW alias (`VM_FLAGS_FIXED|VM_FLAGS_OVERWRITE`), write new code, replace
     it back with RX, then call it; time 10,000 round trips;
   - d. `vm_protect` the RX alias to R and back to RX, then call it; also the RW alias to R and back;
   - e. `mprotect(RX alias, RW)`: expect failure;
   - f. a fresh anonymous `mmap(RX)` after the detach (TXM: expect failure);
   - g. a write fault on an R page, emulated in a SIGBUS handler: µs per fault, 10,000 faults.
6. EL0 cache maintenance: `mrs ctr_el0`, then `dc cvau` + `ic ivau` + `dsb ish` + `isb` over the RW and RX
   aliases. No fault is expected. Log the CTR_EL0 value.
7. The app then starts one **extension** process, which runs steps 1–6 (no 512 MiB region). This checks
   that get-task-allow is present, the attach works, and prepare and alias work in an extension.
8. Each process logs `S11 VERDICT`. Send back the printed log and `/tmp/fairyspikes-s11/broker-*.txt`.

Pass criteria:
- Step 4 returns 42 before and 43 after the detach, or the plain path returns 33 after the detach, in the
  app and in the extension. That gives **S11 PASS (JIT possible)**. The VERDICT line says which path the
  device needs.
- Step 5c decides the design branch (§5 phase 1).
- Steps 4 timings and memory set the default window size.

## Sources (accessed 2026-12-15)
- StikJIT `INTEGRATION.md`, `Scripts/universal.js` ("last updated 2026-03-29"), `Scripts/legacy.js`,
  `Sources/ScriptRunner.swift` (`prepareMemoryRegion`: `$M<addr>,1:69` for each 16 KiB page, batches of 128),
  `Sources/ProcessInfo+TXM.swift` (IORegistry `TXM` key). MPL-2.0; last push 2026-11-08.
  https://github.com/StikDebug/StikJIT
- StikDebug `StikDebug/Support/ProcessInfo+TXM.swift` at 1faead2 (2026-06-01) and ef5e962 (PR #416 "Fix TXM
  detection on iOS 27", 2026-06-17). AGPL-3.0. https://github.com/StikDebug/StikDebug
- XeniOS issue #39, M1 iPad13,4, iPadOS 26.5.2: `mprotect` flip fails, prepare + `vm_remap` works (2026-08-01 →
  2026-11-07). https://github.com/xenios-jp/XeniOS/issues/39
- Husk `docs/02-jit-substrate.md` (source reading, September 2026; TXM table for iOS 27, `vm_remap` alias,
  one-shot preparation). https://github.com/Leviidev/Husk/blob/main/docs/02-jit-substrate.md
- SideStore JIT docs (status 2026-06-17). https://docs.sidestore.io/docs/advanced/jit
- PiunikaWeb, "iOS 26.4 may break JIT for sideloaded apps", 2026-03-26.
  https://piunikaweb.com/2026/03/26/ios-26-4-may-break-jit-for-sideloaded-apps/
- QEMU split-wx for iOS via `vm_remap` (UTM, qemu-devel 2020-10).
  https://lists.nongnu.org/archive/html/qemu-devel/2020-10/msg09314.html
- Black Hat USA 2021, "Hack Different: Pwning iOS 14 with Generation Z Bug" (dual-mapped JIT since iOS 10).
  https://i.blackhat.com/USA21/Wednesday-Handouts/us-21-Hack-Different-Pwning-IOS-14-With-Generation-Z-Bug-wp.pdf
- Project Zero, "JITSploitation III" (2020-09). https://projectzero.google/2020/09/jitsploitation-three.html
- V8 `src/common/code-memory-access.h` (`RwxMemoryWriteScope`: switching only on Apple arm64/PKU).
  https://chromium.googlesource.com/v8/v8/+/refs/heads/main/src/common/code-memory-access.h
- idevice (MIT, last push 2026-12-02) https://github.com/jkcoxson/idevice ·
  pymobiledevice3 (GPL-3.0) https://github.com/doronz88/pymobiledevice3 ·
  SideJITServer (GPL-3.0) https://github.com/nythepegasus/SideJITServer ·
  JitStreamer-EB (archived) https://github.com/jkcoxson/JitStreamer-EB
- Xcode 27.2 iPhoneOS SDK headers: `pthread/pthread.h`, `sys/mman.h`, `BrowserEngineCore/BEMemory.h`.
