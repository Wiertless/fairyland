# lxk syscall coverage

The asm-generic (aarch64) list compared with lxk's dispatch (`runtime/lxk/lxk.c` and the `sys_*` handlers), as of
2026-12. The table has every call that is missing, stubbed or partial. **Every other call is dispatched and follows
Linux for what common userspace does with it** (known small deviations are the `shortcut:` comments in the code).

Priority: **high** = stock software is likely to hit it, **mid** = some software, **low** = rare, **none** = the
answer is already what a Linux kernel without the feature gives, and programs fall back.

## Missing (ENOSYS)

| Nr | Name | lxk | Used by | Priority |
|---|---|---|---|---|
| 18, 42 | lookup_dcookie, nfsservctl | ENOSYS | nothing current | none |
| 41, 472 | pivot_root, fchroot | ENOSYS | container runtimes | low |
| 60, 443 | quotactl, quotactl_fd | ENOSYS | quota tools | low |
| 128 | restart_syscall | ENOSYS (lxk restarts calls itself) | never called by programs | none |
| 217-219 | add_key, request_key, keyctl | ENOSYS | systemd, Kerberos, cryptsetup (fall back) | none |
| 234 | remap_file_pages | ENOSYS | obsolete | none |
| 235-239, 450 | NUMA memory policy | ENOSYS | numactl, databases, Chromium (fall back) | none |
| 241 | perf_event_open | ENOSYS | perf, profilers | low |
| 262, 263 | fanotify | ENOSYS | file managers, antivirus (fall back to inotify) | none |
| 264, 265 | name_to_handle_at, open_by_handle_at | ENOSYS | systemd, findmnt (fall back) | none |
| 272 | kcmp | ENOSYS | Mesa, systemd (fall back) | none |
| 280 | bpf | ENOSYS | systemd, tracing | none |
| 282 | userfaultfd | ENOSYS | JVMs, QEMU (fall back) | none |
| 288-290 | pkey_* | ENOSYS | JITs (fall back) | none |
| 292 | io_pgetevents | ENOSYS (no AIO: see 0-4) | libaio users | low |
| 425-427 | io_uring | ENOSYS | libuv, databases (fall back to epoll) | none |
| 440, 448, 451, 462 | process_madvise, process_mrelease, cachestat, mseal | ENOSYS | oomd, hardening (optional) | none |
| 444-446, 459-461 | landlock, LSM | ENOSYS | sandboxes (optional) | none |
| 449, 454-456 | futex_waitv, futex_wake/wait/requeue | ENOSYS | Wine/Proton, newest glibc (fall back to futex) | low |
| 453 | map_shadow_stack | ENOSYS | x86 only in practice | none |
| 463-471 | *xattrat, open_tree_attr, file_getattr/setattr, listns, rseq_slice_yield | ENOSYS | very new libc and tools (fall back) | none |

## Refused on purpose

| Nr | Name | lxk | Used by | Priority |
|---|---|---|---|---|
| 0-4 | io_setup and the other AIO calls | ENOSYS | PostgreSQL/MariaDB optionally, nginx `aio` | low |
| 97, 268, 220/435 with CLONE_NEW* | unshare, setns, namespace flags | EPERM, as an unprivileged process on Linux (not EINVAL as a kernel without namespaces: bubblewrap and glycin rely on EPERM to fall back) | sandboxes, containers | none |
| 438 | pidfd_getfd | EPERM, as without ptrace rights | a few debuggers | low |
| 270, 271 | process_vm_readv/writev | own process and stopped tracees; others EPERM | crash handlers, debuggers | low |
| 89, 104-106, 142, 224, 225, 273, 294 | acct, kexec, modules, reboot, swap, finit_module, kexec_file | EPERM | admin tools | low |
| 112, 170, 171, 266 | clock_settime, settimeofday, adjtimex, clock_adjtime | setting EPERM, reading works | NTP daemons | none |
| 283, 293 | membarrier, rseq | ENOSYS | liburcu, .NET, jemalloc, glibc (fall back) | low |
| 428-433, 442, 457, 458 | the new mount API | ENOSYS | util-linux, systemd (fall back to mount) | none |

## Stubbed or partial

| Nr | Name | What lxk does | Used by | Priority |
|---|---|---|---|---|
| 19-22 | eventfd, epoll | a registration ends once this process closed the file (a fork child holding it does not keep it); EPOLLEXCLUSIVE wakes all waiters | event loops | low |
| 25 | fcntl | record and OFD locks do not see each other; F_SETLEASE and F_NOTIFY are EINVAL; F_ADD_SEALS sees only the caller's mappings; F_SETPIPE_SZ is told, not set, and stops at 64 KiB | databases, Samba (leases), Wayland | low |
| 26-28 | inotify | no IN_OPEN, IN_ACCESS, IN_CLOSE_NOWRITE; IN_CLOSE_WRITE at each process's last close of an inherited file; the queue holds what 512 KiB do, not 16384 events; 8192 watches, 4096 watched files (beyond: modifications show at their close) | file managers, GLib, editors | low |
| 29 | ioctl | the tty, socket, fd and DRM/evdev ones; others ENOTTY | various | low |
| 63-66, 73, 22 | terminals | a pty that was hung up (last slave closed) cannot be opened again; closing the master signals the foreground group at once, not when the session leader ends; ^S holds ptys, not the app's own terminal; a typed NUL (^@) is dropped where lines are read, as it stands for ^D; separate opens of a slave share O_NONBLOCK | editors, serial tools | low |
| 33 | mknodat | FIFOs, sockets and files; device nodes EPERM | apk scripts | low |
| 40 | mount | the kinds in `mount.c`; no real filesystems; of the flags only MS_RDONLY has an effect (no nosuid, noexec, noatime) | init scripts, elogind | mid |
| 47 | fallocate | punching a hole writes zeros; other modes EOPNOTSUPP | databases, qemu-img | low |
| 50-55 | chmod, chown | owners and set-id bits kept in an attribute | everything | (other work) |
| 58 | vhangup | allowed to root, hangs nothing up | getty | none |
| 73 | ppoll | an entry without events, or with POLLRDHUP alone, is never reported | event loops | low |
| 76, 77 | splice, tee | splice copies; tee EINVAL | coreutils, a few servers | low |
| 98 | futex | priority inheritance without the priority: waiters get the lock as they should, its owner is not hurried, and a dead owner in another process is noticed only on robust ones; REQUEUE of shared waiters wakes them | musl PI mutexes, PipeWire | low |
| 102, 103, 107-111 | itimers, POSIX timers | CPU-time timers are polled (1-100 ms) and signal the process, not the thread that ran; no timer on another process's CPU clock | profilers | low |
| 90, 91 | capget, capset | the sets follow Linux's rules (set*id, exec, KEEPCAPS, securebits, ambient) and decide what root may do; files carry none; another process's are guessed from its user | capsh, daemons that keep one | low |
| 118-127, 274, 275 | scheduler | policies, priorities and affinity kept and told back, the host schedules; other processes' cannot be changed | taskset, chrt, PipeWire, pulseaudio | low |
| 129-138, 240 | signals | RLIMIT_SIGPENDING counted per process, not per user; a queued signal to another process that does not fit is dropped (Linux: EAGAIN); tgkill of another process's thread other than the first fails | runtimes | low |
| 140, 141 | setpriority, getpriority | processes, groups and users; a thread has its process's value | renice | low |
| 143-159 | credentials, process groups | per process; file access stays the app's | daemons | (other work) |
| 161, 162 | sethostname, setdomainname | the guest's own names | hostname | none |
| 163, 164, 261 | resource limits | kept per process; NOFILE, FSIZE, SIGPENDING, CPU, AS, DATA and, once lowered, NPROC are enforced (threads do not count), MEMLOCK call by call, not STACK; NOFILE tops out at 1024 (`fs.nr_open`) | shells, daemons, tests | low |
| 165 | getrusage | ru_maxrss is the host process's, which an earlier guest may have made large | time, make | low |
| 167 | prctl | the ones a kernel on arm64 has; dumpable changes nothing; SET_VMA names are not inherited by fork | daemons, Chromium | low |
| 277 | seccomp | filters (checked and run as the kernel's), strict mode, TSYNC; no user notification (NEW_LISTENER EINVAL), RET_TRACE is ENOSYS, the filter sees the svc stub as instruction pointer; /proc shows it for the reader's own process only | sshd, Chromium, Firefox, GNOME's indexer | low |
| 116 | syslog | a fixed boot log | dmesg, klogd | low |
| 180-185 | mq_* | no SIGEV_THREAD notification, no /dev/mqueue, poll always says writable | a few daemons, LTP | low |
| 198-212, 242, 243, 269 | sockets | AF_UNIX, INET, INET6, NETLINK (uevent, route); unix SOCK_SEQPACKET is framed over a stream (two processes using one end at once are not serialised for messages over 32 KiB; a STREAM listener accepts such a client); MSG_PEEK passes no fds (MSG_CTRUNC); write after a TCP reset is EPIPE, not ECONNRESET first; control messages: SCM_RIGHTS, SCM_CREDENTIALS (datagrams name the connected peer), packet info, TTL/hop limit, TOS/TCLASS, timestamps (no IP_TTL on send); IP_RECVERR keeps no error queue; tuning options Darwin lacks are kept and told back (per process); TCP_INFO has the first 104 bytes; the others ENOPROTOOPT | Chromium IPC, D-Bus, avahi, QUIC | low |
| 214 | brk | never grows; allocators use mmap | musl mallocng | none |
| 222-233, 284 | memory | no anonymous PROT_EXEC (JIT mode aside); mlock locks nothing (no VmLck) and most madvise are no-ops (DONTNEED, REMOVE and WIPEONFORK work); no MAP_GROWSDOWN | JITs, databases | (design) |
| 221, 281 | execve, execveat | no ETXTBSY: a file open for writing runs, a running one can be written | compilers | none |
| 220, 435 | clone, clone3 | threads, fork, vfork; no CLONE_VM without CLONE_THREAD or CLONE_VFORK; CLONE_INTO_CGROUP and newer flags EINVAL | libc | low |
| 434, 424 | pidfd_open, pidfd_send_signal | processes only, not threads (an open /proc/PID will do for the latter) | GLib, systemd | low |
| 436 | close_range | CLOSE_RANGE_UNSHARE ignored | libc | none |
| 437 | openat2 | RESOLVE_* checked before opening, not atomically | systemd, container tools | low |
| 439 | faccessat2 | root's view (any x bit); AT_EMPTY_PATH does not check X | shells | (other work) |

## ptrace

Enough for `strace -f`: TRACEME, ATTACH, SEIZE, DETACH, CONT, SYSCALL, INTERRUPT, LISTEN, KILL, syscall, signal,
group and event stops (FORK, VFORK, CLONE, EXEC, EXIT), GET_SYSCALL_INFO, GETREGSET/SETREGSET (NT_PRSTATUS,
NT_PRFPREG, NT_ARM_SYSTEM_CALL, NT_ARM_TLS), PEEK/POKEDATA, process_vm_readv/writev. **No breakpoints or single
steps** (gdb): iOS code pages are never writable, so POKETEXT into code and PTRACE_SINGLESTEP are EIO, as on a kernel
without them. Also not: registers changed at a signal-delivery stop (only a handler's frame sees them), attaching to
a process that job control stopped (it takes effect at its SIGCONT) or whose vfork child runs, the signal a tracer held
when it died, following an exec made by a thread other than the main one, seccomp stops, TracerPid in /proc.

## Extended attributes, async I/O signals

`user.*` attributes are stored on the host file (names up to 111 bytes after the host's 127-byte limit and lxk's
prefix; Linux allows 255). `security.*` and `trusted.*` are kept the same way for root, but an exec does not look at `security.capability`. ACLs answer as absent. SIGIO (O_ASYNC) comes from the process that asked
for it: once it has closed the file, others sharing it get nothing unless they are the owner; only sockets and pipes
(so ttys too) can signal.

## How this is checked: the Linux Test Project

`.github/workflows/ltp.yml` (push to `ltp` or `full/ltp`) builds LTP's system call tests and its Open POSIX tests for
aarch64 musl, runs them on the runner's own Linux, then the same binaries converted on lxk (macOS), and prints what passes
there and not here, by call. Linux there has 4 KiB pages, lxk 16 KiB. Tests that Linux skips or fails do not count.

- `runtime/lxk/test/ltp.sh ROOT.tar REFERENCE OUT [PATTERN...]` runs it on a Mac, `ltp.sh --reference LTPDIR OUT [PATTERN...]`
  on a Linux machine with docker or podman. LTP itself (GPL-2.0) is fetched by `ltp/build.sh` and not kept here.
- `ltp/expected`: tests that must pass; the run fails when one no longer does.
- `ltp/known`: tests that differ and stay so, by reason. `ltp/skip` and `ltp/nobuild`: what is not run or built, and why.
- The build of lxkrun there has `EXTRA=-DLX_LOCKCHECK` (lxk.h): it tells when a call ends with a lock held. A few guest
  tests run with it too (`ltp/guest.sh`).

Found by it and left: writes of 513 to 4096 bytes to a pipe may mix with those of others (Darwin keeps 512 together; asking
for the file's type before each write costs it 40-110 %). A wake on a futex that processes share is lost if it comes just as
the sleep ends for a signal or its time slice, unless the futex's value changed, as it does in every lock. Signals and ending
threads wake every sleeper on a shared futex of their process, whose wait then returns 0 (futex(2) allows it): `lx_futex_kick`
could interrupt those threads (SIGUSR2) instead.
