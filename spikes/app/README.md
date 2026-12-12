# FairySpikes — M0 device spikes S1, S2, S2', S3a, S3b, S3c

One app with a button per spike, because a free Apple ID allows only 3 sideloaded apps and 10 App IDs a week.
Installed with xtool over USB (no SideStore).
Each button logs to the screen and appends to `Documents/spike.log`. The C side fsyncs every line, so the log
survives a crash. A crash is a result: reopen the app and the log shows the last step reached.

| Button | Spike | Needs the certificate |
|--------|-------|-----------------------|
| S3a | Is x18 preserved across syscalls, yields, preemption and signals? | no |
| S3b | Is TPIDR_EL0 user-writable and preserved? | no |
| S3c | Is the pthread key created first predictable, and readable via `tpidrro_el0`? | no |
| S1 | Sign a generated Mach-O dylib on device, then `dlopen` it | yes |
| S2 | Signed **ELF** + `F_ADDFILESIGS_RETURN` + `F_CHECK_LV` + `mmap(R\|X, MAP_FIXED)` + call | yes |
| S2' | Same as S2, but the file is a Mach-O that we map ourselves (no dyld) | yes |

## One-time setup on Fedora

Run every command inside the `dev` toolbox (`toolbox enter dev`).

1. Download Xcode (any recent `.xip`, e.g. Xcode 26.x) from https://developer.apple.com/download/all/ and
   sign in with your Apple ID. A free account is enough. The file is about 3–4 GB.
2. Install the Darwin SDK from it:
   ```
   xtool sdk install ~/Downloads/Xcode_XX.xip
   ```
   You can delete the `.xip` afterwards. Check with `xtool sdk status`.
   Done on 2026-12-12 with Xcode 27.2. That SDK needs Swift 6.4.2, which is installed at `~/.local/opt/swift-6.4.2`.

## Sign + install (xtool, free Apple ID, USB)

One-time setup:
- Run `~/.local/bin/xtool auth login -m password` yourself (interactive).
- Connect the iPad by USB, unlock it, and tap **Trust**.

Then, in the `dev` toolbox:
```
sudo ln -sf /run/host/run/usbmuxd /run/usbmuxd     # once per toolbox start; the iPad must be plugged in
cd ~/Projekty/fairyland/spikes/app
sh make_p12.sh <TEAMID>                            # bundles xtool's dev identity for S1/S2 (a secret, gitignored)
PATH=~/.local/opt/swift-6.4.2/usr/bin:$PATH xtool dev run
```
`xtool dev run` registers the iPad, signs the app with a development profile (get-task-allow) and installs it.
Close FairySpikes (swipe it away) before installing: the install stalls at "Verifying" while the app is open.
The profile expires after 7 days; re-run to renew. Don't share an IPA built with `dev.p12`: it holds the private key.

## On the iPad

1. The first launch may be refused. Enable Settings → Privacy & Security → **Developer Mode**, reboot, and confirm.
   If iPadOS says the developer is untrusted, go to Settings → General → VPN & Device Management → trust your Apple ID.
2. Open **FairySpikes**. It should say "Certificate imported ✓" (the bundled `dev.p12`).
3. Run the buttons **one at a time, in this order**, and reopen the app after each crash:
   1. **S3c**. Then force-quit the app (swipe up), reopen it and tap **S3c** again. Do this **3 times in total**:
      the key number must match on every launch.
   2. **S3a**
   3. **S3b** (may crash: that is a result too)
   4. **S1**
   5. **S2**
   6. **S2'**
4. Send me the log. Open Files → On My iPad → FairySpikes → `spike.log` → Share. Or copy the
   "Previous runs" text in the app. Also tell me your iPadOS version, and any crash with the button that caused it.

## Off-device check (Linux)
`sh test/run.sh` builds `Sources/Spikes/sign.c` with OpenSSL. It signs both images with a throwaway
certificate, checks the CMS signature with `openssl cms -verify`, and checks the Mach-O with `llvm-objdump`.
This proves the blobs are well-formed. It does **not** prove that iPadOS accepts them: that is what the spikes test.

## Hands-free (no taps on the iPad)
`sh devloop.sh S5[,S7,...] [wait-s] [--no-install]` in the `dev` toolbox: kills the app, installs, pushes
`Documents/autorun.txt`, launches it, prints the run's log. Needs pymobiledevice3 (`~/.local/opt/pmd3`) and the DDI
mounted once per iPad boot (`pymobiledevice3 mounter auto-mount`). The iPad must be unlocked; the app disables auto-lock.
