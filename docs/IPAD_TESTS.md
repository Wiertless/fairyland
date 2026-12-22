# iPad test queue

Untested on device. Nothing below is verified until a result is recorded here.
Setup, in `dev`: `sudo ln -sf /run/host/run/usbmuxd /run/usbmuxd`, iPad plugged in and unlocked,
`~/.local/opt/pmd3/bin/pymobiledevice3 mounter auto-mount` once per iPad boot.
Run: `sh spikes/app/devloop.sh <spikes> [wait-s]`, then the lxk guest suite (`runtime/lxk/test/run.sh`, see `.github/workflows/lxk.yml`).

| # | What | Commit | How to check | Result |
|---|------|--------|--------------|--------|
| 1 | Net/process fixes: SO_PASSCRED cleared on close, ENOMEM when table full, SCM_RIGHTS MSG_CTRUNC, wait4 pgid fallback, waitid P_PID id<=0 EINVAL | 257cc28 | guest tests `creds`, `waitpg`, `passcred`, `waitsel` pass | |
| 2 | vforkmt waits for each SIGUSR1 handler | 97f374d | guest test `vforkmt` passes 5 runs in a row | |
| 3 | cgroup v1 `name=elogind` mount, stacked tmpfs on /sys/fs/cgroup, /proc/PID/cgroup v1 lines | 3fad820 | guest test `cghybrid`; then `apk add elogind`, start `elogind-daemon`, `loginctl list-sessions` | |
| 4 | Phosh gets login1 from elogind | 3fad820 | `startphosh`; no "login1" errors in the log; screenshot with `pymobiledevice3 developer dvt screenshot` | |
| 5 | Power supply, thermal, backlight sysfs | pending merge | `cat /sys/class/power_supply/BAT0/capacity`; Settings Power page shows a battery | |
| 6 | Virtual block device, Disk Capacity | pending merge | Settings About shows a disk capacity | |
| 7 | Signal fixes (sigtimedwait, sigqueueinfo, sigaltstack, SIG_IGN discards pending) | pending merge | guest test `signals2` | |
| 8 | New syscalls | pending merge | guest tests added by the syscall agent | |
| 9 | mmap/mremap/madvise fixes | pending merge | guest tests added by the memory agent | |

Known open: `SA_RESTART` unimplemented; `cgroup.subtree_control` rejects `+controller`; `SCM_CREDENTIALS` is skipped at EOF
(Linux attaches it); `WSTOPPED` alone returns EINVAL.
