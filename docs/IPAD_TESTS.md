# iPad test queue

Untested on device. Nothing below is verified until a result is recorded here.
Setup, in `dev`: `sudo ln -sf /run/host/run/usbmuxd /run/usbmuxd`, iPad plugged in and unlocked,
`~/.local/opt/pmd3/bin/pymobiledevice3 mounter auto-mount` once per iPad boot.
All at once, unattended, with a report: `bash spikes/app/ipad.sh install root guest apps bench phosh sound suspend crashes` (its head explains the parts; the first time with `root`, for a new rootfs).
Single steps: `sh spikes/app/devloop.sh <spikes> [wait-s]`, then the lxk guest suite (`runtime/lxk/test/run.sh`, see `.github/workflows/lxk.yml`).

| # | What | Commit | How to check | Result |
|---|------|--------|--------------|--------|
| 1 | Net/process fixes: SO_PASSCRED cleared on close, ENOMEM when table full, SCM_RIGHTS MSG_CTRUNC, wait4 pgid fallback, waitid P_PID id<=0 EINVAL | 257cc28 | guest tests `creds`, `waitpg`, `passcred`, `waitsel` pass | |
| 2 | vforkmt waits for each SIGUSR1 handler | 97f374d | guest test `vforkmt` passes 5 runs in a row | |
| 3 | cgroup v1 `name=elogind` mount, stacked tmpfs on /sys/fs/cgroup, /proc/PID/cgroup v1 lines | 3fad820 | guest test `cghybrid`; then `apk add elogind`, start `elogind-daemon`, `loginctl list-sessions` | |
| 4 | Phosh gets login1 from elogind | 3fad820 | `startphosh`; no "login1" errors in the log; screenshot with `pymobiledevice3 developer dvt screenshot` | |
| 5 | Power supply, thermal, backlight sysfs | d62ae28 | `cat /sys/class/power_supply/BAT0/capacity`; Settings Power page shows a battery | |
| 6 | Virtual block device vda/vda1, Disk Capacity (udisksd not run) | 3b5e12f | Settings About shows a disk capacity | |
| 7 | Signal fixes (sigqueueinfo, sigaltstack, SIG_IGN, SA_NOCLDWAIT, timerfd overruns, ppoll 1024 fds) | 2cb1d46 | guest test `signals2` | |
| 8 | New syscalls (extra.c: statx, copy_file_range, preadv/pwritev, rlimit, sched, xattr ENOTSUP) | 7072597 | guest test `extra` | |
| 9 | brk, mremap, MAP_FIXED_NOREPLACE, mprotect holes, madvise, /proc/self/maps+smaps. Risk: JIT window and luajit (`sh spikes/jit/run_jit.sh`) must still work | 70017c9 | guest test `mem`; luajit JIT run |
| 11 | SA_RESTART: syscalls restart after a handler (stub pc rewind) | 6beccc7 | guest test `restart` | |
| 12 | cgroup controllers, cred at EOF, WSTOPPED alone | b6aaaa4 | guest tests `cgroup`, `cghybrid`, `passcred`, `waitsel`, `creds` | |
| 10 | Regression: smoke 65/65, M2 36/36, go build, Settings on GPU | e0390bf | devloop smoke | |
| 11 | SA_RESTART: interrupted syscalls re-enter their svc stub | see `git log runtime/lxk/test/guest/restart.c` | guest test `restart`; ^C and window resize in ash/vi still work | |
| 13 | Phosh kernel-interface audit: netlink route dumps, /proc/self/{maps,fdinfo,ns}, /proc/sys ids, /dev nodes, udev db, battery kept across refresh | this commit | guest tests `netlink`, `sysenv`, `sysfs`, `net`, `events`, `procfs`; `upower -d` shows the real battery level; `ip addr` lists en0 | |
| 14 | Brightness: guest writes set the screen, Control Center changes show in the guest; /run emptied at start | this commit | guest test `sysfs`; `echo 40 > /sys/class/backlight/apple-panel/brightness` dims the screen; Phosh slider | |
| 15 | Interface ioctls, single rtnetlink gets, /sys/class/net; uevents for battery, mains, backlight | merge after 8542983 | guest tests `netif`, `uevent`, `netlink`; plug the charger in: Phosh's battery icon changes at once | |
| 16 | Shared memory, eventfd, timerfd, inotify across fork; System V shm and semaphores | c97f962 | guest tests `shmfork`, `sysvipc`, `eventfork`; `bench sys`: `eventfd-rt` (each read and write is a request to the kernel server); Phosh and Firefox feel no slower | |
| 17 | execve, `#!` scripts, exec from threads, thread names, groups | merge of exec-threads | guest tests `execs`, `threadexec`, `exitgroup`; `su`, `nohup`, `xargs -P` in a terminal; Firefox starts and quits cleanly (exit_group now pulls threads out of guest code) | |
| 18 | Process tree and job control in the kernel server | merge of proc-tree | guest tests `proctree`, `jobctl`, `waitpg`; in a terminal: `sleep 30`, ^Z, `jobs`, `bg`, `fg`, ^C; `ps` shows PID 1 init and no lasting zombies after closing apps | |
| 19 | Record locks in the kernel server, chroot, real packages | merge of real-apps + locks.c | guest tests `locks`, `chroot`; `sqlite3`, `ssh localhost`, nginx, postgres, redis in the guest | |
| 20 | Syscall audit (docs/SYSCALLS.md): queued signals, limits, clone3, SIGIO, xattrs, memfd seals | merge of syscalls | guest tests `sigrace`, `sigqueue`, `sigio`, `rlimits`, `clone3`, `mmsg`, `seals`, `xattr`, `syscalls` (seals: do unlinked files keep attributes on the device?) | |
| 21 | Owners, set-id bits, permission checks for users other than root | merge of perms-suid | import a NEWLY built rootfs (older tars have no owners); guest test `perms`; `su`, `sudo`, `doas`, `passwd`, `login`; Phosh as a normal user | |
| 22 | Sound card: `/dev/snd`, Audio Queue output | branch `sound` | guest test `snd`; `apk add alsa-utils`, `speaker-test -c 2 -t sine -l 1` is heard cleanly on the speaker and on Bluetooth; `aplay` two files at once; `amixer sset Master 30%`; with `mpv` on a video, picture and sound stay together; app log has no `[sound]` errors | |
| 23 | Sound: interruptions, routes, background | branch `sound` | while `speaker-test` runs: a phone call or Siri, unplug headphones, connect Bluetooth, go to the home screen and back: sound returns each time, the program keeps running | |
| 24 | Sound: microphone | branch `sound` | `arecord -d 5 -f cd r.wav; aplay r.wav`: iOS asks for the microphone only at the first `arecord`, the recording is heard; with the permission refused, `arecord` records silence | |
| 25 | Sockets survive being handed over; no EINTR without a signal; pty hangup and ^C in a flood; seccomp | merge of `next` | guest tests `scmsock`, `dontwait`, `sigrace`, `ptyhup`, `seccomp`; `ssh localhost` logs in; `yes` in a terminal stops at once on ^C; `script -c ls /dev/null` ends by itself; `su` asks for a password and works | |
| 26 | Firefox's own sandbox | rootfs `MOZ_FAKE_NO_SANDBOX` | `unset MOZ_FAKE_NO_SANDBOX; firefox`: about:support shows "Seccomp-BPF: true", pages load, speed as before? If so, drop the variable from profile.d and startphosh | |
| 27 | What survives when iOS suspends the app | `suspend.c`, `spikes/app/suspend.sh` | `sh suspend.sh 120`, `sh suspend.sh --lock 300`; the same with `--keep` first (the app plays silence). Look for: "DEAD" lines (iOS takes sockets from suspended apps: which kinds?), "frozen for", whether the extension processes are still there, whether the desktop is usable afterwards | |
| 28 | Files, terminals and sockets where Darwin differs | `darwin.c`, `ttymodes.c`, `backlog.c` | guest tests `darwin`, `ttymodes`, `backlog`; `cp` of a sparse file is identical (`apk add coreutils; truncate -s 20M s; echo end >> s; cp s t; cmp s t`); type ahead two commands while `sleep 5` runs | |
| 29 | Host processes run one guest after the other, started by the server; one address for each program and library; a fork's memory through a reused file | merge of perf (2026-12-24) | `ipad.sh install guest bench`, then compare with the last `bench` before it: `fork+exit+wait`, `shell-200-cmds`, `shell-40-subsh`. In the terminal: the 20th `ls` is as fast as the 2nd; `for i in $(seq 100); do /bin/true; done` starts few extension processes (`spike.log`: count `arena` lines, one for each); no `launch failed`, no `no socket`. To find out: how much memory a waiting extension takes (`LXSPARES` 3 in `m2.c`, at most 12 idle), whether iOS ends idle ones, whether the arena's place is free in a new one (`not available in process`) | |
| 30 | Guest timerfds are strict (not batched by the host): sound through PipeWire had gaps on macOS runners | sound-gaps | guest test `events` passes; `paplay` of a tone under pipewire-pulse has no crackle. To find out: how late `sleep 0.005` and futex timeouts end on iOS (they are still batched on macOS) | |
| 31 | The stock Phosh session | `startphosh`, `docs/PHOSH.md` §3 | `startphosh` as root: lock screen, any PIN, app grid; after a minute without a touch the screen goes black and a touch brings the lock screen back (`display.m` cover layer, KEY_WAKEUP); log out: the greeter; how long until the first frame; guest tests `drm`, `input`, `net`, `extra2`, `cgroup` | |

Known open: cgroup cpu.stat omits exited processes, no memory.max limit files; `connect` is not restarted after a signal (EINTR);
SEQPACKET EOF gets a zero credential (Linux sends none).
