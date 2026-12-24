# Phosh on the iPad

Next desktop target after labwc: **Phosh**, GNOME's mobile shell. It has three parts:
- **phoc**: the compositor, on wlroots.
- **phosh**: the shell, GTK3 with libhandy.
- **squeekboard**: the on-screen keyboard.

GNOME apps (GTK4 and libadwaita) run on top of it. Alpine aarch64 only, from the release pinned in `rootfs/mkroot.sh`
(3.25). GNOME Shell mobile is a later option.

Status 2026-12-24: the stock session runs on lxk on macOS 26 (CI: `phosh.yml`, `runtime/lxk/test/phosh.sh`, screenshots in
its artifact): greetd, PAM, an elogind session, phoc on libseat's logind backend, gnome-session with all gsd-* daemons, phosh,
squeekboard, the phrog greeter after a logout. **Nothing in this file has run on the iPad yet**: what only a device can
show is marked [VERIFY] and listed in `docs/IPAD_TESTS.md`.

The suite also runs on real Linux (`LXKRUN=` a stand-in that drives a container with the same packages): what it expects
and `test/phosh/known.txt`, the complaints that are normal, come from there. `test/phosh/gaps.txt` lists those that are lxk's:
no FUSE (xdg-document-portal), no Xwayland by our `phoc.ini` (gsd-xsettings ends), no sandbox for glycin.

Two things that are Phosh's own behaviour and look like faults: after 60 s without input the screen goes off and locks
(Settings > Power, or `gsettings set org.gnome.desktop.session idle-delay 0`; a touch wakes it: lxk reports KEY_WAKEUP, as
phoc ignores touches then), and the app grid hides apps not made for phones until "Show All Apps" is tapped.

## 1. Packages (Alpine v3.25 aarch64 APKINDEX, 2026-12-15)

| Package | Version | Notes |
|---|---|---|
| phosh | 0.59.0-r3 | `/usr/libexec/phosh`, `/usr/bin/phosh-session`, `/usr/share/phosh/phoc.ini` |
| phoc | 0.59.0-r0 | `/usr/bin/phoc`; **wlroots is linked in statically** (see below) |
| squeekboard | 1.43.1-r6 | Rust + GTK3. Provides `phosh-keyboard`, as does `stevia` (phosh-osk-stub). Name one explicitly. |
| phosh-mobile-settings | 0.59.0-r0 | +8 packages on top of phosh |
| gnome-console | 51.0 | +4 (vte3-gtk4) |
| gnome-text-editor | 51.0 | +4 (gtksourceview5) |
| gnome-calculator | 51.1 | +5 |
| nautilus | 51.2 | +44 (ffmpeg libs, exiv2, gexiv2, libportal, ...) |

### Size
`apk add phosh squeekboard libudev-zero font-dejavu` resolves to **451 packages, about 795 MiB installed**. Every ELF in
them is converted by lxconv after install, so the first install takes long.

phosh hard-depends on many packages it can run without:
- gnome-control-center, gnome-session, gnome-settings-daemon;
- evolution-data-server, which pulls in **webkit2gtk-6.0** (125 MiB);
- gst-plugins-base, which pulls in **mesa + llvm23-libs** (174 MiB);
- pipewire, wireplumber, polkit-elogind, upower, xwayland, NetworkManager and ModemManager client libs.

Trimming that would need fake "provides" packages; not worth it yet.

### wlroots
- labwc links Alpine's shared `libwlroots-0.20.so`.
- phoc has no `so:libwlroots` dependency. Its binary contains wlroots itself (`wlr_drm_backend_create`,
  `wlr_gles2_renderer_create`, `wlr_vk_renderer`, libliftoff hooks). That is phoc's pinned wlroots subproject.
  [VERIFY] whether it is 0.19.x or 0.20.x; no version string is in the binary.
- So phoc is not the same library file as labwc's. It is the same code path, though: the DRM backend with legacy-KMS
  fallback, libinput through libudev, libseat. It reads the same variables: `WLR_BACKENDS`, `WLR_RENDERER`,
  `WLR_NO_HARDWARE_CURSORS`, `WLR_DRM_NO_ATOMIC`, `WLR_LIBINPUT_NO_DEVICES`, `LIBSEAT_BACKEND` (strings in the
  binary).
- phoc links libvulkan (wlroots built with the Vulkan renderer). Without an ICD that renderer fails. Always set
  `WLR_RENDERER` (pixman or gles2).

### GL
| Component | What it needs |
|---|---|
| phoc, `WLR_RENDERER=gles2` | Same as labwc: our libEGL / libGLESv2 / libgbm thunks in `/usr/lib/fairyland` win over mesa through `/etc/ld-musl-aarch64.path`. |
| phosh, squeekboard (GTK3) | Draw with cairo (software). No GL needed. |
| GTK4 / libadwaita apps | GSK picks Vulkan if it can. With no ICD it falls back to `ngl` = GLES 3 through libepoxy → our libEGL (Wayland EGL window surfaces, M6 phase 2b). [VERIFY] GTK4 ngl on our EGL. `GSK_RENDERER=cairo` is the safe fallback. |

### JIT
- No gjs or mozjs anywhere in the phosh closure. Phosh is C; squeekboard is Rust.
- webkit2gtk-6.0 (JavaScriptCore) is installed but only used by evolution-data-server's OAuth dialog. Nothing in this
  setup starts it.
- llvm23-libs belongs to mesa's llvmpipe. It is never loaded while our libEGL wins the lookup.

### Services phosh talks to
All over D-Bus, all optional unless noted.

| Service | Bus | Without it |
|---|---|---|
| dbus session bus | — | **required**: dconf/GSettings, squeekboard (`sm.puri.OSK0`), feedbackd, calendar server, notifications |
| dconf-service | session | started on demand |
| org.freedesktop.login1 (elogind) | system | phosh logs "Failed to get login1 session proxy"; no session lock/idle hints, no suspend |
| org.gnome.SessionManager (gnome-session 48) | session | no logout/reboot dialog, no autostart; phosh logs warnings |
| gnome-settings-daemon | session | no media keys, power, color/night light, etc. |
| upower | system | no battery icon |
| feedbackd | session | no haptics / LED (it needs a vibra/LED in sysfs anyway) |
| iio-sensor-proxy | system | no auto-rotate (needs IIO sysfs) |
| NetworkManager / ModemManager | system | no wifi or mobile quick settings (none exist under lxk) |
| polkit | system | no polkit agent prompts |
| gnome-session | — | not needed with the launch below; phoc runs phosh directly |

These "without it" columns are [VERIFY]: phosh's strings show it handles a missing login1 proxy with a warning, but
other paths have not been seen.

## 2. How labwc runs today, and what phoc reuses
`rootfs/overlay/usr/local/bin/startdesktop`:
- `LIBSEAT_BACKEND=noop`, `XDG_RUNTIME_DIR=/tmp/xdg`, `WLR_RENDERER=pixman|gles2`, `WLR_NO_HARDWARE_CURSORS=1`.
- No logind or seatd: the noop libseat backend opens `/dev/dri/card0` and `/dev/input/event*` directly.
- `libudev-zero` builds udev device properties from lxk's sysfs (`runtime/lxk/sysfs.c`, `input.c`). No udevd.
- Display: lxk DRM emulation (`runtime/lxk/drm.c`). It has one eDP-1 connector with one mode at the host display's
  size, and legacy KMS only (no atomic: wlroots falls back). Page flips are presented by the app (`display.m`).
- Input: evdev devices fed by the app (`display.m` → `lxk_input_event`):
  - event0: keyboard.
  - event1: absolute pointer (trackpad/mouse).
  - event2: **multitouch touchscreen**. New in this change: fingers used to be pointer clicks.

phoc uses exactly this: `WLR_BACKENDS=drm,libinput` (phosh-session's default) with the noop seat.

**libudev:** both `libudev-zero` and `eudev-libs` provide `so:libudev.so.1`. Neither declares `replaces`, so both
cannot be installed at once.
- apk takes the provider that is in the world file. That is how `apk add labwc libudev-zero` works today.
- For labwc keep **libudev-zero** in the same `apk add` (as tested there). eudev's libudev works too since lxk writes the
  entries of the input devices and card0 to `/run/udev/data`: the Phosh suite uses it.
- phosh's deps also pull the `eudev` daemon package through libwacom's `udev` dependency. It is installed but never
  started; it does not depend on eudev-libs by name.
- [VERIFY] which package owns `/usr/lib/libudev.so.1` after the install (§5 step 3).

## 3. Startup sequence (`startphosh`, in the rootfs overlay)
As on a phone with Alpine, except that nobody has to run OpenRC first:
1. A normal user: the one named on the command line, else the first with uid >= 1000, else `user` is created (no password:
   `passwd user`). Phosh does not run as root any more: nautilus and others refuse root, and root's session is none of logind's.
2. The system bus, if none answers. elogind, polkit and upower are started by the bus on demand.
3. `greetd` with `vt = "none"` (lxk has no virtual terminals): it logs the user in (PAM: `pam_elogind` makes the session and
   `/run/user/UID`) and runs the stock `phosh-session`: `dbus-run-session phoc -E "gnome-session --session=phosh"`.
4. After a logout greetd starts phrog, Phosh's greeter.

`/etc/pam.d/phosh` and `/etc/pam.d/greetd` (overlay) accept any PIN, because the iPad's own lock guards the device. Delete them
for stock behaviour: then the user's password counts. libseat uses logind: elogind opens `/dev/dri/card0` and `/dev/input/event*`
and sends them to phoc. Settings for a session go into `~/.phoshdebug`, which phosh-session reads.
No sound server is started yet: stock Alpine does that with OpenRC user services (`rc-update --user`).

## 4. Gaps (lxk / rootfs / app), prioritized

What already exists, checked in `runtime/lxk`:
- epoll; eventfd; timerfd; signalfd; inotify.
- memfd_create. `F_ADD_SEALS` is accepted but not enforced; `F_GET_SEALS` returns 0. wlroots then keeps its
  SIGBUS-safe shm path, which works with labwc.
- AF_UNIX:
  - SCM_RIGHTS.
  - `SO_PEERCRED`: uid 0 and the real guest pid.
  - Abstract names, mapped to files in one directory. dbus `unix:tmpdir=` listens on an abstract name.
  - SEQPACKET as STREAM.
- `close_range`, `clone3` (ENOSYS → fallback), setuid/setgid family (no-ops), `/proc/PID/*`, DRM legacy KMS, evdev.

| # | Gap | Who needs it | Proposed fix | Size |
|---|---|---|---|---|
| 1 | **Touchscreen device** | phosh gestures (home bar, top panel drag, lock-screen swipe has `touch-only`), squeekboard, GTK kinetic scrolling and touch-mode OSK behavior | **Done in this change**: lxk `event2` (multitouch protocol B, 10 slots, `INPUT_PROP_DIRECT`, `EVIOCGPROP`, `EVIOCGMTSLOTS`, sysfs `properties`); `display.m` sends fingers/Pencil there and trackpad to `event1`. Guest test `input` covers the ioctls. [VERIFY] libudev-zero tags it `ID_INPUT_TOUCHSCREEN`; labwc's touch handling for clients without touch support (foot) | done |
| 2 | **logind** (org.freedesktop.login1) | phosh: session proxy (`/org/freedesktop/login1/session/auto`), lock/idle hints, suspend/power menu; polkit; gnome-session 48 | First try without it (phosh warns). If phosh misbehaves: a small stub on the system bus: Manager `GetSession`/`GetSessionByPID` → one session object with `Active=true`, `LockedHint`, `SetLockedHint`, `Lock`/`Unlock` signals, `Seat=seat0`, `Type=wayland`, `Class=user`. Python + py3-gobject3, or C with GDBus. Do not run real elogind: it needs cgroupfs, /run/systemd, and owning seats/VTs | M |
| 3 | `/proc/self/mountinfo` | GLib GUnixMounts via libmount (nautilus, gvfs, GtkFileChooser "Other Locations"), udisks | Generate it next to `/proc/mounts` (proc.c), same entries in mountinfo format | S |
| 4 | SCM_CREDENTIALS on recvmsg when SO_PASSCRED is set | GDBus as the *server* of a peer-to-peer connection (`g_unix_connection_receive_credentials` expects one cmsg). dbus-daemon itself uses SO_PEERCRED: not affected | net.c: remember SO_PASSCRED per socket; on recvmsg add a `struct ucred {pid, 0, 0}` cmsg (pid from LOCAL_PEERPID like SO_PEERCRED). Only if a p2p server fails | S |
| 5 | GTK4 `ngl` on our EGL | gnome-console, text editor, nautilus, phosh-mobile-settings | works on macOS (suite), [VERIFY] on the iPad; if it fails, `GSK_RENDERER=cairo` while fixing the thunk (likely missing EGL extensions: `EGL_KHR_surfaceless_context`, `EGL_KHR_no_config_context`, `EGL_EXT_buffer_age` / swap-with-damage queries) | ? |
| 6 | `pidfd_open` / `pidfd_send_signal` (ENOSYS) | GLib child watches (falls back to SIGCHLD), systemd-style code | Leave; GLib's fallback is fine | — |
| 7 | Battery | upower → phosh battery icon | sysfs `/sys/class/power_supply/BAT0` fed from `UIDevice.batteryLevel/State` (host), like the input sysfs | S-M |
| 8 | Rotation | phosh/phoc auto-rotate (iio-sensor-proxy over IIO sysfs) | Easier on the host: change the DRM mode/size on rotation (connector hotplug event) instead of faking IIO | M |
| 9 | DRM gamma (`gamma_size` 0) | phosh night light (wlr-gamma-control) | Leave (night-light quick setting shows nothing) or do it in the Metal blit | — |
| 10 | Process start cost | session startup spawns many processes (dbus activation, gsettings, squeekboard, apps); each one is an extension process (~100-200 ms) | Pre-started process pool (ROADMAP M4 open item) | M |
| 11 | Install size / time | ~800 MiB incl. webkit2gtk and llvm | Build the rootfs off-device with `FAIRY_PKGS="phosh squeekboard libudev-zero font-dejavu gnome-console"` (mkroot.sh converts it) instead of apk on the iPad. That path skips package scripts and triggers: run `glib-compile-schemas /usr/share/glib-2.0/schemas` and `addgroup -S messagebus; adduser -S -G messagebus messagebus` in the guest once | — |

Not gaps: `/run/user/UID` (`XDG_RUNTIME_DIR=/tmp/xdg` as for labwc), seat (noop backend), udev database (libudev-zero),
x18/svc/tpidr (lxconv handles all binaries alike).

## 4b. Known gaps: kernel interfaces (audit 2026-12-22)
Method: path strings and imported symbols of the Alpine 3.25 aarch64 binaries: phoc, phosh, squeekboard,
phosh-mobile-settings, gnome-control-center, gnome-settings-daemon, gnome-session, gnome-console, elogind, polkit,
upower, libudev-zero, feedbackd, iio-sensor-proxy, wireplumber, udisks2, accountsservice, colord, mutter, and the
libraries below them (glib, gio, gudev, eudev, libinput, libdrm, polkit, dbus, gtk3/4, mount, blkid, gstreamer,
webkitgtk). Each was checked against `runtime/lxk`. Static only: nothing here has run on the iPad. [VERIFY]

Closed by this audit (guest tests `netlink`, `sysenv`, `sysfs`):

| Interface | Reader | Before |
|---|---|---|
| `subsystem` link and `uevent` in the power_supply, backlight, thermal and net devices | UPower, gsd-power, mutter (through libudev) | missing: libudev could not tell the subsystem |
| Host battery values | UPower, Settings | the next guest open of the directory put the 80 % default back |
| `NETLINK_ROUTE` dumps of links, addresses, default routes (`netlink.c`) | GLib GNetworkMonitor, musl `getifaddrs`/`if_nameindex`, `ip addr` | EAFNOSUPPORT |
| uevent sockets | libudev monitors | leaked a host fd each; a forked child's could report EOF |
| `change` uevents for BAT0 (level, status), AC (online) and the backlight, on groups 1 and 4 (raw; libudev-zero's monitor uses 4) and 2 (libudev header) (guest test `uevent`) | UPower, gsd-power | nothing was ever sent: a new level showed only at the next poll |
| `/proc/self/maps`, `smaps` | Rust backtraces (squeekboard), tools | ENOENT (lost in a merge) |
| `/proc/self/fdinfo/N`, `/proc/PID/ns/*`, `uid_map`, `setgroups`, `loginuid`, `sessionid`, `oom_score_adj` | dbus, polkit, elogind, libmount | ENOENT |
| `/proc/cmdline`, `swaps`, `devices`, `/proc/sys/kernel/{hostname,cap_last_cap,random/boot_id,...}`, `/proc/sys/fs/nr_open` | gnome-session, Settings, elogind, udisks2 | ENOENT |
| `/dev/fd`, `/dev/std{in,out,err}`, `/dev/tty` stat, Linux device numbers for `/dev/null` and the like | shells, elogind, udisks2 | missing, or Darwin's numbers |
| `/run/udev/data` for the input devices and card0, `master-of-seat` tag | eudev's libudev, elogind (graphical seat0) | missing |
| `/etc/machine-id` when absent or empty | GDBus, elogind, accountsservice | only `startphosh` made it |
| Backlight writes: `brightness` is writable and sets the iPad's screen (`lx_brightness_hook`); host changes show in the file | gsd-power, elogind `SetBrightness` | EACCES (file was 0444), and each open put 128 back |
| `/run` emptied at start (files; directories stay) | every daemon with a pid file or socket | stale ones survived app restarts |
| Interface ioctls (`SIOCGIF*`; `SIOCSIF*` give EPERM), one enumeration with netlink and sysfs (`netif.c`; guest test `netif`) | musl `if_nametoindex`/`if_indextoname`, `ifconfig` | ENOTTY |
| rtnetlink gets of one link and of the route to a destination | `ip link show dev X`, `ip route get` | EOPNOTSUPP |
| `/sys/class/net` for the host's interfaces, following their changes | libudev, tools | `lo` only |
| `/proc/net/{dev,route,if_inet6}`, `IFLA_STATS64` (Darwin's counters are 32-bit) | `ifconfig`, `route`, `netstat -r`/`-i`, `ip -s link` | ENOENT |

Remaining, most important first:

| Gap | Effect |
|---|---|
| Uevents only for battery, mains and backlight | no display hotplug |
| eudev's and systemd's libudev join group 2 only if `/run/udev/control` exists (no udevd runs here) | their `udev` monitors stay silent; with libudev-zero, as installed, events arrive |
| Network change events and the default gateway rest on the host's `notify` post and routing sysctl inside the iOS sandbox [VERIFY] | without the post, a change shows within 5 s; without the sysctl, `ip route` shows no `via` |
| Sound card (`snd.c`): one stereo output and input, no jack detection, no `LINK` (streams start one by one), never `SUSPENDED` | PipeWire and PulseAudio see one analog device; an interruption is silence, not an event [VERIFY on iPad] |
| No VTs (`/dev/tty0`, `/sys/class/tty/tty0/active`) | elogind runs seat0 without VTs; phoc keeps `LIBSEAT_BACKEND=noop` |
| `/proc/sys` cannot be listed, writes there are accepted and dropped | `sysctl -a` is empty, `sysctl -w` has no effect |
| `/proc/PID/{maps,fdinfo}` of another process: EACCES | debuggers and `lsof` see less |
| Hostname is fixed (`fairyland`, `sethostname` is EPERM) and Alpine has no hostnamed | Settings cannot rename the device |

Absent on purpose, and the readers cope (a missing file means "no such hardware"): `/dev/rfkill`, `/dev/udmabuf`,
`/dev/dri/renderD*`, `/sys/class/leds`, `/sys/class/dmi`, `/sys/firmware/devicetree`, `/proc/pressure`, IIO.
`/sys/class/rtc` has no reader in this set. Audit and generic netlink sockets give EPROTONOSUPPORT, as on a kernel
without them.

## 5. iPad steps (for the user)
A rootfs with this branch's overlay is needed for `startphosh` and `/etc/phosh/phoc.ini`. Without it, copy both files
in by hand. The app needs a rebuild for the touchscreen.

1. Build and install the app from this branch: `xtool dev run`, as usual.
2. In the guest terminal, install the packages. This is the long step; watch free space, it needs about 1 GiB:
   ```
   apk add phosh squeekboard elogind greetd greetd-phrog font-dejavu adwaita-icon-theme gnome-console
   ```
3. `apk add` takes eudev's libudev, which works as well: lxk provides udev's database (`/run/udev/data`). With it no change
   events arrive while no udevd runs (the battery level updates at UPower's next poll); `libudev-zero` in the same `apk add`
   gives them.
4. Start it from the guest's root terminal: `startphosh`. It renders on the GPU; for the CPU put
   `export WLR_RENDERER=pixman` into the user's `~/.phoshdebug`.
5. What to report:
   - whether the shell appears (top bar, home bar);
   - whether the app grid opens by tapping or dragging the home bar up;
   - whether fingers work (tap, drag);
   - whether squeekboard shows when tapping a text field;
   - whether gnome-console opens from the app grid.
6. Logs: `/tmp/phosh.log` has phoc, phosh and squeekboard (stderr) in one file. Get it with `sh spikes/app/devssh.sh cat /tmp/phosh.log`, or pull the app log with devloop.
7. If no session comes up: `loginctl`, and `syslogd -O /tmp/messages` before `startphosh` shows what PAM and elogind say. If
   GTK4 apps crash or draw black, `export GSK_RENDERER=cairo` in `~/.phoshdebug`.
8. Sound: `apk add pipewire pipewire-pulse wireplumber` and start `pipewire`, `wireplumber` and `pipewire-pulse` in the
   session (`startphosh` does not yet). The volume slider and `paplay` should work; report whether they do
   (libudev-zero finds the card through `/sys/dev/char`).
9. Touch in labwc (regression check): `startdesktop`, then tap in foot. Fingers are now touch events, no longer left
   clicks. If foot or the labwc menus ignore taps, report it. The fix is labwc's `<touch mouseEmulation="yes"/>` in
   rc.xml, or an app setting.
