# Fairyland

Run Alpine Linux (aarch64) on a stock, non-jailbroken M1+ iPad at native speed, without JIT. Linux ELF binaries
are rewritten (`tools/lxconv`), signed on device, and run against a userspace Linux syscall layer
(`runtime/lxk`). Design: `docs/ARCHITECTURE.md`; plan and status: `docs/ROADMAP.md`, `docs/SPIKES.md`.

**Status:** early. M0 (feasibility spikes) and M1 (converter) are done. M2 (lxk, terminal) is in progress on
branch `m2-lxk`. The only installable app right now is the test app **FairySpikes** (`spikes/app`). It is not
a usable Linux yet.

## Install FairySpikes on your iPad

You need:
- an iPad with an M1 or newer chip;
- a free Apple ID (a paid developer account works too);
- a USB cable;
- a Linux or macOS computer.

There is no SideStore/AltStore build. The app is built and installed with [xtool](https://github.com/xtool-org/xtool).

### 1. Install the tools (once)

1. Install xtool by following its README. On Linux it is an AppImage, and it needs `usbmuxd` running.
2. Download an Xcode `.xip` from https://developer.apple.com/download/all/ (sign in with your Apple ID).
3. Install the Darwin SDK from it:
   ```
   xtool sdk install ~/Downloads/Xcode_XX.xip
   ```
4. Install the Swift toolchain version that this SDK requires, from swift.org. Xcode 27.2 needs Swift 6.4.2.
   An older Swift cannot read the SDK's modules.
5. Log in yourself. This step is interactive:
   ```
   xtool auth login
   ```
   Note your **Team ID**. It is the folder name in `~/.config/xtool/data/`.
6. You also need `openssl` and `python3`.

### 2. Build and install

1. Plug in the iPad and unlock it.
2. Tap **Trust** on the iPad.
3. Run:
   ```
   git clone -b m2-lxk https://github.com/Wiertless/fairyland && cd fairyland/spikes/app
   sh fetch_angle.sh && sh fetch_swiftterm.sh && sh fetch_capstone.sh   # once: ANGLE, SwiftTerm, Capstone (gitignored)
   sh make_p12.sh <YOUR_TEAM_ID>     # bundles your dev cert so the app can sign code on device
   PATH=/path/to/swift-6.4.2/usr/bin:$PATH xtool dev run
   ```

`make_p12.sh` writes `Sources/SpikeKit/Resources/dev.p12`. It contains **your private signing key**. It is
gitignored: never commit it, and never share an IPA built with it.

Close the app before you reinstall. The install stalls at "Verifying" while the app is open.

A free Apple ID profile expires after 7 days. Run `xtool dev run` again to renew it.

### 3. First launch

1. Turn on Developer Mode: Settings → Privacy & Security → Developer Mode. Reboot and confirm.
2. If iPadOS says the developer is untrusted, go to Settings → General → VPN & Device Management and trust your
   Apple ID.
3. Open **FairySpikes**. Each button runs one spike and logs to the screen and to `Documents/spike.log`.
   `spikes/app/README.md` explains what each spike checks.

## Develop without an iPad

```
make -C tools/lxconv test        # converter + passthrough harness (needs capstone 5, clang/lld/llvm, qemu-aarch64)
make -C runtime/lxk check        # lxk compile check against the Darwin SDK (from Linux)
sh rootfs/mkroot.sh root.tar     # converted Alpine minirootfs
make -C runtime/lxk test/lxkrun && sh runtime/lxk/test/run.sh root.tar   # on an arm64 Mac
```

CI runs all of these. The lxk tests run on a macOS arm64 runner.
