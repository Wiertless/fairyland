// lxk: Linux syscall layer for converted guests on Darwin (iOS; macOS for CI). ARCHITECTURE §3-4.
// One guest process per host process (extension processes later, M2+). Single-threaded for now.
#ifndef LXK_H
#define LXK_H
#include "lx_abi.h"
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

// Guest register frame saved by lxk_entry (see lxk.c). x[16], x[30] hold the guest's values.
struct lx_regs {
	uint64_t x[31];
	uint64_t sp, nzcv, pad;  // pad = svc stub return address (its `ldp x16, x30, [sp], #16`)
	// followed in memory by q0-q31 (512 bytes), saved by lxk_entry
};
#define LX_REGS_V(r) ((uint8_t *)(r) + sizeof(struct lx_regs))

struct lx_thread {
	uint64_t x18, tp, syscall, pad[5];  // ABI prefix: lx_abi.h, read by signed stubs
	// pad[0] = kstack: top of the host stack lxk_entry runs lxk's C code on (lx_set_kstack); 0 = the guest's
	// pad[1] = the frame lx_restore is loading (until the next syscall): repairs a zeroed x18 (signal.c)
	// lxk-private from here
	int tid;
	uint64_t clear_child_tid;
	_Atomic uint64_t pending;   // Linux signal bits (1 << (sig-1)) sent to this thread
	uint64_t blocked;           // rt_sigprocmask
	uint64_t ss_sp, ss_size;    // guest sigaltstack
	int ss_flags;
	int saved_mask_valid;       // rt_sigsuspend: mask to put in the next frame's uc_sigmask
	uint64_t saved_mask;
	volatile int in_sys;        // inside lxk_syscall: async signals wait for the syscall's return
	void *host;                 // pthread_t
	struct lx_thread *next;     // registry (thread.c)
	void *exit_jb;              // jmp_buf in thread_main (host stack) that thread exit returns to
	uint64_t unmap_addr, unmap_len;  // munmap of the thread's own stack, deferred to its exit
	void *vfork, *vfork_done;   // process.c: vfork child running on this thread (stack of saved parents)
};
_Static_assert(offsetof(struct lx_thread, x18) == LX_THREAD_X18, "abi");
_Static_assert(offsetof(struct lx_thread, tp) == LX_THREAD_TP, "abi");
_Static_assert(offsetof(struct lx_thread, syscall) == LX_THREAD_SYSCALL, "abi");

typedef void (*lxk_log_fn)(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

struct lxk_config {
	const char *root;        // host directory that is the guest's "/"
	const char *cache;       // host directory for signed images (Strategy A' wrappers)
	const char *exec_cache;  // where this process maps code from; NULL = cache. iOS extensions may map executable
	                         // pages only from files in their own container, so theirs is there (filled from cache)
	int strace;              // log every syscall
	lxk_log_fn log;
	// Signs wrapped images on device: same layout as lx_signer (tools/lxconv/macho.h)
	const void *signer;
	int stdio[3];            // host fds that become guest fds 0-2 (dup'd); -1 = closed. All 0 = host 0,1,2
	int stdio_tty;           // bit i: guest fd i is the lxk tty (lxk_tty_create)
	// Starts a host process that runs lxk_fork_child(cfg', image_fd', fds', nfds, status_wfd') with copies of these
	// fds (fds[i] = host fd of guest fd i, -1 = closed). Returns the new process's pid (= guest pid) or -errno.
	// NULL: fork fails with ENOSYS.
	// kfd: the child's connection to the kernel server (lxk_fork_child's kfd).
	int (*spawn)(const struct lxk_config *cfg, int image_fd, const int *fds, int nfds, int status_wfd, int kfd);
	void *spawn_ctx;
	// Display (kernel server only): show a frame. fd: a file holding the pixels at `offset`, rows `pitch` bytes
	// apart, DRM fourcc `format` (XR24/AR24 = BGRX/BGRA in memory). Called on the presenting guest's request
	// (SETCRTC / PAGE_FLIP); the fd is only valid during the call. NULL: frames are dropped.
	void (*present)(const struct lxk_config *cfg, int fd, uint32_t w, uint32_t h, uint32_t pitch, uint32_t format,
	                uint32_t offset);
};

// Claims the fixed TSD slot (LX_IOS_TSD_SLOT); call from a constructor before other keys exist. 0 = ok.
int lxk_claim_slot(void);
// Runs `argv[0]` (guest path) to completion in this host thread. Returns the guest exit status, or
// -1000-signal for a fault, -1 for a load failure.
int lxk_run(const struct lxk_config *cfg, char *const argv[], char *const envp[]);

// Continues a forked guest in this (new) host process; returns like lxk_run. Writes the Linux wait status to
// status_wfd when the guest ends. Takes ownership of the fds.
int lxk_fork_child(const struct lxk_config *cfg, int image_fd, const int *fds, int nfds, int status_wfd, int kfd);
// After lxk_fork_child: 0 = this host process may run another lxk_fork_child (state of the last guest dropped).
// A recycled process keeps the last guest's code ranges dead (iOS: never mappable again), so it can take only
// images that choose their own layout: exec images, not fork images (which need the parent's addresses).
int lxk_child_recycle(void);
int lxk_image_is_exec(int image_fd);
// In a recycled process: can it restore this image (its memory layout clear of the dead code ranges)?
int lxk_image_fits(int image_fd);
int lx_vm_fits(uint64_t s, uint64_t e, int kind, const char *path, int64_t off, uint64_t ino);

// ---- internal ----
extern const struct lxk_config *lxk_cfg;
#define LOG(...) (lxk_cfg && lxk_cfg->log ? lxk_cfg->log(__VA_ARGS__) : (void)0)

long lxk_syscall(struct lx_regs *r);  // dispatcher (lxk.c)

// xlate.c: Darwin <-> Linux
long lx_err(int darwin_errno);                 // -> -linux_errno
int lx_open_flags(long linux_flags);           // Linux O_* -> Darwin
int lx_at_flags(long linux_flags);             // Linux AT_* -> Darwin
int lx_dirfd(long linux_dirfd);                // AT_FDCWD mapping
struct stat;
void lx_stat_out(const struct stat *st, void *linux_stat);  // -> struct stat (aarch64, 128 bytes)

// fs.c: guest paths -> host paths (root prefix). Returns 0 or -ENAMETOOLONG.
int lx_path(long dirfd, const char *guest, char *host, size_t cap);
long sys_fs(long nr, struct lx_regs *r, int *handled);

// mem.c / load.c
long sys_mem(long nr, struct lx_regs *r, int *handled);
// Maps a converted ELF's executable segment from its signed wrapper (signs + caches on first use).
// Returns the mapped address or -errno.
long lx_map_exec(int fd, uint64_t addr, size_t len, uint64_t off, int fixed);
int lx_exec_open(const char *wrapper_path, char *own_path);  // the wrapper's copy in exec_cache (made if missing)
int lx_wrapper_register(int w, const char *path, uint64_t sig_off);
int lx_load(const char *guest_path, char *const argv[], char *const envp[], uint64_t *entry, uint64_t *sp);

// vm.c: guest address space (arena + mapping records)
enum { LX_VMA_ANON, LX_VMA_EXEC, LX_VMA_SHARED, LX_VMA_DEAD };  // private (copied on fork), signed wrapper code,
                                                                // shared, unusable former code (see vm.c)
struct lx_vma { uint64_t start, end; int prot, kind; int64_t off; int fd; char *path; uint64_t sigoff, ino; };
// ino: the wrapper's inode (EXEC, and DEAD with a path: former code still mapped, see vm.c adopt)
extern uint64_t lx_arena_lo, lx_arena_hi;
extern struct lx_vma *lx_vmas;
extern int lx_nvma;
int lx_vm_init(uint64_t want, uint64_t want_size);
long lx_vm_map(uint64_t addr, uint64_t len, int prot, int shared, int fd, int64_t off, int fixed, int kind,
               const char *path);  // -> address or -errno
long lx_vm_unmap(uint64_t addr, uint64_t len);
long lx_vm_protect(uint64_t addr, uint64_t len, int prot);
void lx_vm_reset(uint64_t keep_lo, uint64_t keep_hi);
const struct lx_vma *lx_vm_find(uint64_t addr);
int lx_thread_count(void);
void lx_vm_add_dead(uint64_t start, uint64_t end);
// process.c
long sys_process(long nr, struct lx_regs *r, int *handled);
long sys_net(long nr, struct lx_regs *r, int *handled);
void lx_net_resolv_conf(void);
void lx_conv_maybe(const char *host_path);
int lx_thread_others(void);
int lx_children_pending(void);
void lx_kernel_client_fini(void);
void lx_tty_recycle(void);
void lx_signal_recycle(void);  // conv.c: convert an unconverted aarch64 ELF in place
long lx_fork(struct lx_regs *r);
long lx_vfork(struct lx_regs *r, uint64_t newsp);              // returns 0 in the child (does not return)
long lx_vfork_exec(struct lx_thread *t, const char *path, char *const argv[], char *const envp[]);  // -errno
void lx_vfork_exit(struct lx_thread *t, int status) __attribute__((noreturn));
int lx_wait_status(int status);  // exit code or -1000-signal -> Linux wait status
int lx_fork_restore(int img, const int *fds, int nfds, struct lx_thread *t, void *regs);
extern int lx_ppid;
// fs.c / signal.c state for fork
const char *lx_fs_cwd(void);
int lx_fs_set_cwd(const char *guest);
#define LX_SIGACTS_SIZE (65 * 32)
void lx_signal_save(void *out);
void lx_signal_load(const void *in);
void lx_signal_exec(void);  // execve: handled signals go back to SIG_DFL

// tty.c (UI side: lxk_tty_create/input/output/resize are public API)
int lxk_tty_create(int *guest_fd);                    // returns the UI fd; *guest_fd = the guest's end
void lxk_tty_input(const char *buf, size_t n);        // keystrokes from the terminal view
size_t lxk_tty_output(const char *in, size_t n, char *out, size_t cap);  // guest output -> terminal bytes
void lxk_tty_resize(int rows, int cols);
long lx_tty_read(int id, int fd, void *buf, size_t n);
struct iovec;
long lx_tty_readv(int id, int fd, const struct iovec *iov, int cnt);
long lx_tty_ioctl(int id, int master, int fd, unsigned long req, void *arg);
long lx_tty_ioctl_local(int id, unsigned long req, void *arg, int caller);
long lx_pty_local(int op, int id, int *fd_out);  // K_PTY, server side (tty.c)
void lx_tty_set_pgrp(int pid);
void lx_tty_eof_local(int id);
// kernel.c: cross-process state (server in the root process, clients elsewhere)
extern int lx_pid;
int lx_getpid(void);  // the caller's guest pid (a vfork child's own pid while it runs)
void lx_kernel_server_init(void);
void lx_kernel_client_init(int fd, int pid);
int lk_alloc_pid(int thread);
long lk_setpgid(int pid, int pgid);
long lk_getpgid(int pid);
long lk_setsid(void);
long lk_getsid(int pid);
long lk_kill(int pid, int sig);
void lk_exit(int pid);
void lk_pending(int pid);  // pid's process is starting: hold its signals until it connects
int lk_newconn(void);
long lk_sockop(int connect_, int fd, const void *addr, unsigned len);  // bind/connect fd in the kernel server
long lk_tty(int id, unsigned long req, void *arg, size_t len);
long lk_pty(int op, int id, int *fd_out);
long lk_drm_present(int fd, const uint32_t geo[5]);  // geo: w, h, pitch, format, offset
long lx_drm_present_local(int fd, const uint32_t geo[5]);
// drm.c
long lx_drm_open(void);
long lx_drm_ioctl(int host, unsigned long req, void *arg);
long lx_drm_mmap_fd(uint64_t off, uint64_t *file_off);
void lx_drm_set_size(uint32_t w, uint32_t h);
void lx_sysfs_init(const char *root);  // sysfs.c: the static /sys tree (root process, at startup)
void lx_sysfs_put(const char *guest_path, const char *text);
void lx_sysfs_link(const char *guest_path, const char *target);
void lx_sysfs_touch(const char *guest_path);
// input.c
#define LX_DEV_INPUT 65  // lx_file.tty of /dev/input/eventN: LX_DEV_INPUT + N
long lx_input_local(int n, int *fd_out);  // K_INPUT, server side
long lk_input(int n, int *fd_out);
long lx_input_ioctl(int n, unsigned long req, void *arg);
// events.c: epoll (kqueue), timerfd, signalfd, inotify, memfd
#define LX_DEV_TIMERFD 100  // lx_file.tty of a timerfd (reads sum expirations)
#define LX_DEV_SIGNALFD 101
#define LX_DEV_NETLINK 102   // a NETLINK_KOBJECT_UEVENT socket (net.c)
#define LX_DEV_INOTIFY 103   // reads whole struct inotify_event records
#define LX_DEV_EPOLL 104     // an epoll fd (a kqueue)
void lx_epoll_closed(int host);  // fd.c: host fd is being closed
long sys_events(long nr, struct lx_regs *r, int *handled);
long lx_timerfd_read(int host, void *buf, size_t n);
long lx_inotify_read(int host, void *buf, size_t n);
int lx_signalfd_take(int sig);  // 1: a signalfd took the (blocked) signal
void lx_events_closed(int host);
void lx_input_sysfs(void);
int lx_input_path(const char *g);
// Feeds an evdev event to /dev/input/eventN readers (host UI; the process that runs lxk_run). n: 0 keyboard,
// 1 pointer. A frame ends with lxk_input_event(n, 0, 0, 0) (SYN_REPORT).
void lxk_input_event(int n, int type, int code, int value);  // op 0: new pty (-> id, master fd), 1: its slave fd
int lk_is_server(void);
void lk_tty_signal(int pgrp, int sig);
void lk_tty_eof(int pgrp, int id);
// fd.c: guest fd table
#define LX_MAXFD 1024
struct lx_file { int host, cloexec, tty; void *dir; /* DIR* */ };
// tty: 0 a plain fd; 1..63 a tty (id + 1: 0 console, 1.. ptys); -(id + 1) a pty master; LX_DEV_DRM /dev/dri/card0
#define LX_DEV_DRM 64
extern struct lx_file lx_files[LX_MAXFD];
void lx_fd_init(const int stdio[3], int tty_mask);
int lx_fd_host(int g);  // host fd, or -1
int lx_fd_is_tty(int g);
int lx_fd_tty(int g);  // lx_file.tty of guest fd g (0: none)
long lx_fd_install(int host, int min, int at, int cloexec, int tty);  // takes ownership; -> guest fd / -errno
long lx_fd_close(int g);
long lx_fd_dup(int g, int min, int at, int cloexec);
void lx_fd_exec(void);
void lx_fd_fini(void);
void lx_fd_snapshot(struct lx_file *out);  // moves the table out, leaves dups in place (vfork child)
void lx_fd_restore(struct lx_file *in);    // replaces the table (takes ownership)
void lx_signal_process(int sig);
void lx_kick_thread(struct lx_thread *t);
struct lx_thread *lx_find_first_unblocked(uint64_t sigbit);
// proc.c
long lx_proc_open(const char *guest_path);  // fd, -errno, or 1 = not a /proc path
void lx_hwcaps(uint64_t *hwcap, uint64_t *hwcap2);
void lx_meminfo(uint64_t *total, uint64_t *avail);
const char *lx_guest_of_host(const char *host_path);
// misc.c
long sys_misc(long nr, struct lx_regs *r, int *handled);
long sys_thread(long nr, struct lx_regs *r, int *handled);  // thread.c
struct lx_thread *lx_self(void);
struct lx_thread *lx_find_thread(int tid);
void lx_futex_kick(void);                 // wake every futex waiter (they recheck signals)
void lx_exit_group(int status) __attribute__((noreturn));  // status: exit code, or -1000-signal
extern struct lx_thread *lx_main_thread;
// signal.c
long sys_signal(long nr, struct lx_regs *r, int *handled);
void lx_signal_init(void);
void lx_signal_reset(void);
void lx_signal_unblock_host(void);
void lx_signal_remote(int sig);
void lx_signal_fork_resumed(void);
void lx_signal_fini(void);
int lx_signal_deliverable(struct lx_thread *t);
// Temporary sigmask of ppoll / pselect6 / epoll_pwait: begin returns 0 to go on waiting, else the result
// (-EINTR: a signal it unblocks is pending); end(mask, result of the wait) returns the syscall result.
long lx_sigmask_begin(const uint64_t *mask, uint64_t size);
long lx_sigmask_end(const uint64_t *mask, long rc);
void lx_signal_thread(struct lx_thread *t, int sig);
void lx_on_syscall_return(struct lx_thread *t, struct lx_regs *r, long v);  // may not return (runs a handler)
// lxk.c asm
void lxk_entry(void);
// lxk code runs on the host thread's own stack below the caller's frame, not on the guest stack: a guest stack
// can be tiny (musl's posix_spawn child gets ~5 KB inside its parent's frame) and Linux never writes to it.
#define lx_set_kstack(t) ((t)->pad[0] = ((uint64_t)__builtin_frame_address(0) - 4096) & ~15ull)
void lxk_enter(uint64_t sp, uint64_t pc) __attribute__((noreturn));
void lxk_resume(const struct lx_regs *r) __attribute__((noreturn));
void lxk_resume_q(const struct lx_regs *r) __attribute__((noreturn));  // also q0-q31 from LX_REGS_V(r)
void lx_restore(const void *linux_sigcontext) __attribute__((noreturn));
extern char lx_asm_begin[], lx_asm_end[], lx_restore_x18[], lx_restore_x18_end[];
#endif
