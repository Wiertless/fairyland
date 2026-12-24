// lxk core: syscall entry from converted guests, dispatch, run/exit, fatal faults.
#include "lxk.h"
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/ucontext.h>
#include <unistd.h>

const struct lxk_config *lxk_cfg;
char lx_exe_path[1024];
static sigjmp_buf done;
static int status;
static struct lx_thread main_thr;

struct lx_thread *lx_main_thread = &main_thr;
void lx_thread_init(struct lx_thread *t);
void lxk_set_status(int s) { status = s; }
// The first exit_group's status wins (as on Linux): a thread's exit_group that got in first keeps its status. The
// main thread's own exit also wins over another thread's execve still waiting for it (LX_EXECING).
void lxk_exit_main(int s) {
	if (lx_self()) lx_self()->in_sys = 2;
	if (s != INT_MIN && atomic_exchange(&lx_exiting, 1) != 1) status = s;
	atomic_store(&lx_main_leaving, 1);
	siglongjmp(done, 1);
}

int lxk_claim_slot(void) {
	pthread_key_t k, got[LX_IOS_TSD_SLOT];
	int n = 0, ok = -1;
	while (n < LX_IOS_TSD_SLOT && !pthread_key_create(&k, NULL)) {
		if (k == LX_IOS_TSD_SLOT) { ok = 0; break; }
		if (k > LX_IOS_TSD_SLOT) { pthread_key_delete(k); break; }
		got[n++] = k;
	}
	while (n) pthread_key_delete(got[--n]);
	return ok;
}

// All lxk assembly lives between lx_asm_begin and lx_asm_end: a signal that lands there is treated as "inside lxk"
// (delivered at the next syscall return), never as guest code.
//
// lxk_entry: called by svc stubs with x16 = lx_thread*, x30 = stub return, guest x0-x8 live, guest x16/x30 at
// [sp]/[sp+8], guest sp = sp + the stub's push size (LX_STUB_SP; 16 in binaries converted before lxconv format v6,
// which stay converted on disk: read from the stub's own `ldp x16, x30, [sp], #push` at x30). Runs entirely on the lxk stack (lx_thread.pad[0], set before any guest
// code runs: lxk_run, run_job, thread_main): Linux never writes below a guest's sp, and guest stacks can be
// tiny (goroutines). Saves x0-x30, sp, nzcv (struct lx_regs) and q0-q31 (C code may clobber the upper halves of
// v8-v15 too) there, calls lxk_syscall, returns x0 with everything else restored from the frame. The guest sp may
// be misaligned (lxconv could not tell): it is only read through x9, never used as a base.
// lxk_enter(sp, pc): first jump into a guest image. lxk_resume(r): resume at the stub return with registers r
// (new threads). lx_restore(sc): load a full Linux arm64 sigcontext (x0-x30, sp, pc, nzcv, fpsimd) and jump;
// x18 (host-only, guests use the virtual one) carries the address.
#define FRAME "784"  // sizeof(struct lx_regs) + 512
__asm__(
	".text\n.p2align 2\n.globl _lx_asm_begin\n_lx_asm_begin:\n"
	".globl _lxk_entry\n_lxk_entry:\n"
	"  ldr x16, [x16, #24]\n  sub x16, x16, #" FRAME "\n"            // lx_thread.pad[0]: lxk stack top
	"  stp x0, x1, [x16, #0]\n  stp x2, x3, [x16, #16]\n  stp x4, x5, [x16, #32]\n  stp x6, x7, [x16, #48]\n"
	"  stp x8, x9, [x16, #64]\n  stp x10, x11, [x16, #80]\n  stp x12, x13, [x16, #96]\n  stp x14, x15, [x16, #112]\n"
	"  mov x9, sp\n  ldp x10, x11, [x9]\n"                              // guest x16, x30 from the stub's push
	"  stp x10, x17, [x16, #128]\n"
	"  stp x18, x19, [x16, #144]\n  stp x20, x21, [x16, #160]\n  stp x22, x23, [x16, #176]\n"
	"  stp x24, x25, [x16, #192]\n  stp x26, x27, [x16, #208]\n  stp x28, x29, [x16, #224]\n"
	"  ldr w10, [x30]\n  ubfx x10, x10, #15, #7\n"                       // the stub's ldp: push size / 8
	"  add x9, x9, x10, lsl #3\n  stp x11, x9, [x16, #240]\n"           // guest x30, guest sp
	"  mrs x9, nzcv\n  stp x9, x30, [x16, #256]\n"                     // nzcv, stub return
	"  add x9, x16, #272\n"
	"  stp q0, q1, [x9, #0]\n  stp q2, q3, [x9, #32]\n  stp q4, q5, [x9, #64]\n  stp q6, q7, [x9, #96]\n"
	"  stp q8, q9, [x9, #128]\n  stp q10, q11, [x9, #160]\n  stp q12, q13, [x9, #192]\n  stp q14, q15, [x9, #224]\n"
	"  stp q16, q17, [x9, #256]\n  stp q18, q19, [x9, #288]\n  stp q20, q21, [x9, #320]\n  stp q22, q23, [x9, #352]\n"
	"  stp q24, q25, [x9, #384]\n  stp q26, q27, [x9, #416]\n  stp q28, q29, [x9, #448]\n  stp q30, q31, [x9, #480]\n"
	"  mov sp, x16\n  mov x0, sp\n  mov x29, sp\n"
	"  bl _lxk_syscall\n"
	"1:\n  str x0, [sp, #0]\n"
	"  add x9, sp, #272\n"
	"  ldp q0, q1, [x9, #0]\n  ldp q2, q3, [x9, #32]\n  ldp q4, q5, [x9, #64]\n  ldp q6, q7, [x9, #96]\n"
	"  ldp q8, q9, [x9, #128]\n  ldp q10, q11, [x9, #160]\n  ldp q12, q13, [x9, #192]\n  ldp q14, q15, [x9, #224]\n"
	"  ldp q16, q17, [x9, #256]\n  ldp q18, q19, [x9, #288]\n  ldp q20, q21, [x9, #320]\n  ldp q22, q23, [x9, #352]\n"
	"  ldp q24, q25, [x9, #384]\n  ldp q26, q27, [x9, #416]\n  ldp q28, q29, [x9, #448]\n  ldp q30, q31, [x9, #480]\n"
	"  ldp x9, x30, [sp, #256]\n  msr nzcv, x9\n"
	"  ldr w9, [x30]\n  ubfx x9, x9, #15, #7\n"
	"  ldr x16, [sp, #248]\n  sub x16, x16, x9, lsl #3\n"              // back to the stub's push
	"  ldp x0, x1, [sp, #0]\n  ldp x2, x3, [sp, #16]\n  ldp x4, x5, [sp, #32]\n  ldp x6, x7, [sp, #48]\n"
	"  ldp x8, x9, [sp, #64]\n  ldp x10, x11, [sp, #80]\n  ldp x12, x13, [sp, #96]\n  ldp x14, x15, [sp, #112]\n"
	"  ldr x17, [sp, #136]\n"
	"  ldp x19, x20, [sp, #152]\n  ldp x21, x22, [sp, #168]\n  ldp x23, x24, [sp, #184]\n"
	"  ldp x25, x26, [sp, #200]\n  ldp x27, x28, [sp, #216]\n  ldr x29, [sp, #232]\n"
	"  mov sp, x16\n  ret\n"
	".globl _lxk_efault\n_lxk_efault:\n  mov x0, sp\n  mov x29, sp\n  bl _lxk_efault_return\n  b 1b\n"
	".globl _lxk_enter\n_lxk_enter:\n  mov sp, x0\n  mov x16, x1\n"
	"  mov x0, #0\n  mov x1, #0\n  mov x2, #0\n  mov x3, #0\n  mov x29, #0\n  mov x30, #0\n  br x16\n"
	".globl _lxk_resume_q\n_lxk_resume_q:\n  add x1, x0, #272\n"
	"  ldp q0, q1, [x1, #0]\n  ldp q2, q3, [x1, #32]\n  ldp q4, q5, [x1, #64]\n  ldp q6, q7, [x1, #96]\n"
	"  ldp q8, q9, [x1, #128]\n  ldp q10, q11, [x1, #160]\n  ldp q12, q13, [x1, #192]\n  ldp q14, q15, [x1, #224]\n"
	"  ldp q16, q17, [x1, #256]\n  ldp q18, q19, [x1, #288]\n  ldp q20, q21, [x1, #320]\n  ldp q22, q23, [x1, #352]\n"
	"  ldp q24, q25, [x1, #384]\n  ldp q26, q27, [x1, #416]\n  ldp q28, q29, [x1, #448]\n  ldp q30, q31, [x1, #480]\n"
	".globl _lxk_resume\n_lxk_resume:\n"
	"  ldr x1, [x0, #248]\n  mov sp, x1\n"
	"  ldr x1, [x0, #256]\n  msr nzcv, x1\n"
	"  ldr x16, [x0, #264]\n"
	"  ldp x2, x3, [x0, #16]\n  ldp x4, x5, [x0, #32]\n  ldp x6, x7, [x0, #48]\n"
	"  ldp x8, x9, [x0, #64]\n  ldp x10, x11, [x0, #80]\n  ldp x12, x13, [x0, #96]\n  ldp x14, x15, [x0, #112]\n"
	"  ldr x17, [x0, #136]\n  ldp x19, x20, [x0, #152]\n  ldp x21, x22, [x0, #168]\n  ldp x23, x24, [x0, #184]\n"
	"  ldp x25, x26, [x0, #200]\n  ldp x27, x28, [x0, #216]\n  ldp x29, x30, [x0, #232]\n"
	"  ldp x0, x1, [x0, #0]\n  br x16\n"
	".globl _lx_restore\n_lx_restore:\n"
	"  add x1, x0, #304\n"
	"  ldp q0, q1, [x1, #0]\n  ldp q2, q3, [x1, #32]\n  ldp q4, q5, [x1, #64]\n  ldp q6, q7, [x1, #96]\n"
	"  ldp q8, q9, [x1, #128]\n  ldp q10, q11, [x1, #160]\n  ldp q12, q13, [x1, #192]\n  ldp q14, q15, [x1, #224]\n"
	"  ldp q16, q17, [x1, #256]\n  ldp q18, q19, [x1, #288]\n  ldp q20, q21, [x1, #320]\n  ldp q22, q23, [x1, #352]\n"
	"  ldp q24, q25, [x1, #384]\n  ldp q26, q27, [x1, #416]\n  ldp q28, q29, [x1, #448]\n  ldp q30, q31, [x1, #480]\n"
	"  ldr w2, [x0, #296]\n  msr fpsr, x2\n  ldr w2, [x0, #300]\n  msr fpcr, x2\n"
	"  ldr x2, [x0, #272]\n  msr nzcv, x2\n"
	"  ldr x2, [x0, #256]\n  mov sp, x2\n"
	// x18 is the only register free to hold the frame and the jump target, and XNU may zero x18 at any context
	// switch: a fault in this window (or a jump to 0 right after it) is repaired by the fault handler from
	// t->pad[1] (signal.c, restore_fixup)
	".globl _lx_restore_x18\n_lx_restore_x18:\n"
	"  mov x18, x0\n"
	"  ldp x0, x1, [x18, #8]\n  ldp x2, x3, [x18, #24]\n  ldp x4, x5, [x18, #40]\n  ldp x6, x7, [x18, #56]\n"
	"  ldp x8, x9, [x18, #72]\n  ldp x10, x11, [x18, #88]\n  ldp x12, x13, [x18, #104]\n  ldp x14, x15, [x18, #120]\n"
	"  ldp x16, x17, [x18, #136]\n  ldr x19, [x18, #160]\n  ldp x20, x21, [x18, #168]\n  ldp x22, x23, [x18, #184]\n"
	"  ldp x24, x25, [x18, #200]\n  ldp x26, x27, [x18, #216]\n  ldp x28, x29, [x18, #232]\n  ldr x30, [x18, #248]\n"
	"  ldr x18, [x18, #264]\n  br x18\n"
	".globl _lx_restore_x18_end\n_lx_restore_x18_end:\n"
	// lx_copy(dst, src, n): a leaf without a frame, so that the fault handler can return from it
	".globl _lx_copy\n_lx_copy:\n  subs x2, x2, #32\n  b.lo 2f\n"
	"1:\n  ldp q0, q1, [x1], #32\n  stp q0, q1, [x0], #32\n  subs x2, x2, #32\n  b.hs 1b\n"
	"2:\n  adds x2, x2, #24\n  b.mi 4f\n"
	"3:\n  ldr x3, [x1], #8\n  str x3, [x0], #8\n  subs x2, x2, #8\n  b.pl 3b\n"
	"4:\n  adds x2, x2, #8\n  b.eq 6f\n"
	"5:\n  ldrb w3, [x1], #1\n  strb w3, [x0], #1\n  subs x2, x2, #1\n  b.ne 5b\n"
	"6:\n  mov x0, #0\n  ret\n.globl _lx_copy_end\n_lx_copy_end:\n"
	".globl _lx_asm_end\n_lx_asm_end:\n");
_Static_assert(sizeof(struct lx_regs) + 512 == LX_FRAME && LX_FRAME == 784, "FRAME");

static const char *NAMES[] = {
	[17] = "getcwd", [23] = "dup", [24] = "dup3", [25] = "fcntl", [29] = "ioctl", [34] = "mkdirat", [35] = "unlinkat",
	[36] = "symlinkat", [37] = "linkat", [38] = "renameat", [39] = "umount2", [40] = "mount", [46] = "ftruncate", [48] = "faccessat", [49] = "chdir",
	[50] = "fchdir", [52] = "fchmod", [53] = "fchmodat", [56] = "openat", [57] = "close", [59] = "pipe2",
	[61] = "getdents64", [62] = "lseek", [63] = "read", [64] = "write", [65] = "readv", [66] = "writev",
	[67] = "pread64", [68] = "pwrite64", [73] = "ppoll", [78] = "readlinkat", [79] = "newfstatat", [80] = "fstat",
	[88] = "utimensat", [93] = "exit", [94] = "exit_group", [96] = "set_tid_address", [98] = "futex", [99] = "set_robust_list",
	[101] = "nanosleep", [113] = "clock_gettime", [115] = "clock_nanosleep", [123] = "sched_getaffinity",
	[129] = "kill", [130] = "tkill", [131] = "tgkill", [132] = "sigaltstack", [133] = "rt_sigsuspend",
	[134] = "rt_sigaction", [135] = "rt_sigprocmask", [136] = "rt_sigpending", [139] = "rt_sigreturn", [160] = "uname",
	[166] = "umask", [167] = "prctl", [172] = "getpid", [178] = "gettid", [214] = "brk", [215] = "munmap",
	[220] = "clone", [221] = "execve", [222] = "mmap", [226] = "mprotect", [233] = "madvise", [260] = "wait4",
	[261] = "prlimit64", [278] = "getrandom", [291] = "statx",
};

static long finish(struct lx_thread *t, struct lx_regs *r, long nr, long v, int h);

long lxk_syscall(struct lx_regs *r) {
	long nr = (long)r->x[8], v;
	int h = 0;
	struct lx_thread *t = lx_self();
	t->pad[1] = 0;  // any lx_restore before this syscall has finished
	t->sc[0] = (uint64_t)nr;  // /proc/PID/syscall; every way out of a syscall clears in_sys
	memcpy(&t->sc[1], r->x, 6 * sizeof *r->x);
	t->sc[7] = r->sp;
	t->sc[8] = r->pad;  // shortcut: the svc stub's return address, not the guest pc after the svc; fine for wchan-style debugging, upgrade if a tool needs the exact pc
#ifdef LX_LOCKCHECK
	if (lx_locks()->n) LOG("[lxk] BUG: syscall %ld starts with %d locked (%s)", nr, lx_locks()->n, lx_locks()->at);
	lx_locks()->n = 0;
#endif
	t->in_sys = 1;
	lx_check_exiting(t);
	// calls that may block: also log the entry, so a thread stuck inside one shows what it waits on
	if (lx_strace == 1 && (nr == 22 || nr == 63 || nr == 72 || nr == 73 || nr == 98 || nr == 260 || nr == 207 || nr == 212))
		LOG("[lxk %d/%d] > %ld(%#llx, %#llx, %#llx)", lx_getpid(), t->tid, nr, (unsigned long long)r->x[0],
		    (unsigned long long)r->x[1], (unsigned long long)r->x[2]);
	if (lx_cred.u[3]) lx_perm_write(nr, r->x);  // set-id bits go when others write
	if (t->pt && lx_pt_enter(t, r)) { v = (long)r->x[0]; h = 1; }  // skipped by the tracer
	else if (t->seccomp && lx_seccomp_check(t, r, &v)) h = 1;       // answered by a filter
	else if ((nr = (long)r->x[8]), lx_jit_on && (nr == 63 || nr == 67) && r->x[2] && lx_jit_owns(r->x[1], r->x[2])) { v = lx_jit_read(nr, r); h = 1; }
	else switch (nr) {  // hot calls go straight to their handler; everything else walks the chain
	case 63: case 64: v = sys_fs(nr, r, &h); break;                                        // read, write
	case 113: case 124: case 169: case 172: v = sys_misc(nr, r, &h); break;  // clock_gettime, sched_yield, gettimeofday, getpid
	case 173: v = sys_process(nr, r, &h); break;                                           // getppid
	default: v = sys_thread(nr, r, &h);
	}
	if (!h) v = sys_signal(nr, r, &h);
	if (!h) v = sys_events(nr, r, &h);
	if (!h) v = sys_mount(nr, r, &h);
	if (!h) v = sys_fs(nr, r, &h);
	if (!h) v = sys_mem(nr, r, &h);
	if (!h) v = sys_sysv(nr, r, &h);
	if (!h) v = sys_process(nr, r, &h);
	if (!h) v = sys_net(nr, r, &h);
	if (!h) v = sys_misc(nr, r, &h);
	if (!h) v = sys_extra(nr, r, &h);
	if (!h) v = sys_extra2(nr, r, &h);
	if (!h) v = -38;
	return finish(t, r, nr, v, h);
}

// signal.c: the call read or wrote guest memory that is not there
long lxk_efault_return(struct lx_regs *r) {
	struct lx_thread *t = lx_self();
	lx_perm_real_ids(0), lx_perm_off(0);
	if (t->saved_mask_valid) { t->blocked = t->saved_mask; t->saved_mask_valid = 0; }  // epoll_pwait, ppoll
	return finish(t, r, (long)r->x[8], -14, 1);
}

static long finish(struct lx_thread *t, struct lx_regs *r, long nr, long v, int h) {
	t->in_sys = 2;
	if (v == -11 && (nr == 64 || nr == 66 || nr == 206 || nr == 211)) lx_aio_full((int)r->x[0]);  // O_ASYNC: POLL_OUT
	// strace 2: only memory calls (mmap, munmap, mremap, mprotect, brk, madvise, ftruncate, memfd_create)
	int traced = lx_strace == 2 ? nr == 222 || nr == 215 || nr == 216 || nr == 226 || nr == 214 || nr == 233 ||
	                                        nr == 46 || nr == 279
	                                  : lx_strace;
	if (traced || !h) {
		const char *n = nr >= 0 && (size_t)nr < sizeof NAMES / sizeof *NAMES && NAMES[nr] ? NAMES[nr] : "?";
		LOG("[lxk %d/%d] %s(%ld)(%#llx, %#llx, %#llx, %#llx) = %ld%s", lx_getpid(), lx_self() ? lx_self()->tid : 0, n, nr,
		    (unsigned long long)r->x[0],
		    (unsigned long long)r->x[1], (unsigned long long)r->x[2], (unsigned long long)r->x[3], v,
		    h ? "" : " (unimplemented)");
	}
	if (!v && (nr == 49 || nr == 50) && !t->vfork) lx_proc_cwd_changed();  // chdir, fchdir: /proc/PID/cwd for other processes (a vfork child's is its own)
	if (v == -107 && (nr == 64 || nr == 66)) v = lx_send_unconnected(lx_fd_host((int)r->x[0]));
	if (v == -32 && (nr == 64 || nr == 66 || nr == 68 || nr == 75 || nr == 76)) {  // EPIPE also raises SIGPIPE
		int out = (int)r->x[nr == 76 ? 2 : 0], ty = lx_fd_tty(out);
		if (lx_fd_is_tty(out)) v = -5;  // a terminal that has been hung up: EIO and no signal
		else if (ty != LX_DEV_SEQPACKET && ty != LX_DEV_DGRAM) lx_signal_thread(t, 13);
	}
	if (t->pt) v = lx_pt_leave(t, r, v);
	lx_check_exiting(t);  // the guest ended while this call blocked: leave, do not return into a torn-down process
	lx_on_syscall_return(t, r, v);  // clears in_sys; runs a pending handler instead of returning, if any
	return v;
}

void lx_fs_init(void);

int lx_timing;

int lx_strace;  // lxk_config.strace, or the guest's LXK_STRACE at execve (lx_load)

int lxk_run(const struct lxk_config *cfg, char *const argv[], char *const envp[]) {
	lxk_cfg = cfg;
	lx_strace = cfg->strace;
	lx_timing = 0;
	for (int i = 0; envp && envp[i]; i++) if (!strcmp(envp[i], "LXK_TIMING=1")) lx_timing = 1;
	uint64_t t0 = lx_now();
	if (lx_vm_init(0, 0)) { LOG("[lxk] cannot reserve the guest arena"); return -1; }
	lx_vm_reset(0, 0);  // a previous guest in this host process
	lx_cpu_start();
	lx_rlimit_defaults(lx_rlimits());
	memset(&lx_cred, 0, sizeof lx_cred);
	lx_cred.cap[0] = lx_cred.cap[1] = LX_CAP_ALL;  // root, whatever an earlier guest in this host process had become
	if (cfg->jit_mib) lx_jit_init(cfg->jit_mib);  // logs why if JIT mode stays off
	lx_fs_init();
	lx_net_resolv_conf();
	uint64_t t1 = lx_now();
	lx_sysfs_init(cfg->root);
	uint64_t t2 = lx_now();
	lx_procsys_init();
	lx_kernel_server_init();
	static const int std012[3] = {0, 1, 2};
	const int *sio = cfg->stdio[0] | cfg->stdio[1] | cfg->stdio[2] ? cfg->stdio : std012;
	lx_fd_init(sio, cfg->stdio_tty);
	pthread_key_t key = LX_IOS_TSD_SLOT;
	memset(&main_thr, 0, sizeof main_thr);
	lx_thread_entries(&main_thr);
	lx_thread_init(&main_thr);
	if (pthread_setspecific(key, &main_thr)) { LOG("[lxk] TSD slot %d not claimed", LX_IOS_TSD_SLOT); return -1; }
	uint64_t entry, sp;
	snprintf(lx_exe_path, sizeof lx_exe_path, "%s", argv[0]);
	uint64_t t3 = lx_now();
	int e = lx_load(argv[0], argv[0], argv, envp, &entry, &sp);
	if (lx_timing)
		LOG("[lxk t] run: init %u us, sysfs %u us, server %u us, load %u us", lx_us(t0, t1), lx_us(t1, t2), lx_us(t2, t3),
		    lx_us(t3, lx_now()));
	if (e) { LOG("[lxk] load %s: error %d", argv[0], e); lx_fd_fini(); return -1; }

	main_thr.host = (void *)pthread_self();
	lx_signal_reset();
	lx_signal_init();
	status = -1;
	lx_set_kstack(&main_thr);
	if (!sigsetjmp(done, 1)) lxk_enter(sp, entry);
	lx_threads_stop();
	lx_signal_fini();
	lx_fd_fini();
	main_thr.host = NULL;
	return status;
}

// What the guest process before left behind goes, so that its host process can run another. Called again when that is
// here: a last message for the old one may have come meanwhile, and the server sends nothing for it after the job.
static void clean(void) {
	lx_signal_recycle();
	lx_signalfd_recycle();
	lx_tty_recycle();
	lx_net_recycle();
	lx_plk_recycle();
	lx_itimer_reset();
	lx_vdso_forget();
	lx_perm_off(0), lx_perm_real_ids(0);
}

static void run_job(const struct lxk_config *cfg, struct lx_job *j) {
	uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);  // the image says whether phases are logged
	int pid = j->pid;
	clean();
	lx_strace = cfg->strace;
	lx_timing = 0;
	status = -1;
	const uint64_t *used = lx_cpu_start();
	lx_fs_reset();
	lx_pt_free(main_thr.pt);  // of the last guest
	memset(&main_thr, 0, sizeof main_thr);
	lx_thread_entries(&main_thr);
	lx_pid = pid;
	lx_thread_init(&main_thr);
	static struct { struct lx_regs r; uint8_t q[512]; } regs;
	int mode = lx_image_restore(j, &main_thr, &regs);
	if (mode < 0) LOG("[lxk] guest process %d could not be set up", pid);
	else {
		uint64_t t1 = lx_now();
		main_thr.host = (void *)pthread_self();
		lx_signal_init();
		if (!mode) lx_signal_fork_resumed();  // before the hello: signals queued for us arrive with it
		lk_hello(pid, used);
		if (!mode && *main_thr.comm) lx_proc_set_comm(main_thr.comm);  // forked by a thread with its own name
		if (lx_timing)
			LOG("[lxk t] child %d (%s): image %u us, on its way %u us, restore %u us, hello %u us, total %u us", pid,
			    mode ? "exec" : "fork", lx_us(lx_t_fork, lx_t_image), lx_us(lx_t_image, t0), lx_us(t0, t1),
			    lx_us(t1, lx_now()), lx_us(lx_t_fork, lx_now()));
		lx_set_kstack(&main_thr);
		if (!sigsetjmp(done, 1)) {
			int first = lx_pt_start(&main_thr);
			if (mode == 1) lx_pt_exec(&main_thr, regs.r.pad, regs.r.sp);  // (both nothing when not traced)
			else if (first) lx_pt_first_stop(&main_thr, &regs.r);
			if (mode == 1) lxk_enter(regs.r.sp, regs.r.pad);  // exec image
			lxk_resume_q(&regs.r);
		}
		lx_threads_stop();  // before the fd table goes
		lx_signal_fini();
	}
	lx_fd_fini();
	main_thr.host = NULL;
	uint64_t cpu[3];
	lx_cpu_total(cpu);
	lk_exited(pid, lx_wait_status(status), lx_xsig, cpu);  // the server takes it from here (zombie, orphans, a session leader's pty hangs up)
}

int lxk_host(const struct lxk_config *cfg, int sock) {
	lxk_cfg = cfg;
	lx_strace = cfg->strace;
	int nice = getpriority(PRIO_PROCESS, 0), ok = 1;
	if (pthread_setspecific(LX_IOS_TSD_SLOT, &main_thr)) { LOG("[lxk] TSD slot %d not claimed", LX_IOS_TSD_SLOT); return -1; }
	if (lk_connect(sock)) return -1;
	lx_fs_init();
	for (struct lx_job j; ok && !lk_next_job(&j); lk_idle(ok)) {
		if (!lx_image_fits(&j)) {
			while (j.nfd) close(j.fds[--j.nfd]);
			free(j.fds), free(j.data);
			lk_nofit(j.pid);
			continue;
		}
		run_job(cfg, &j);
		// Another guest here? Not with threads of the last one, graphics state that is not taken down or a nice value
		// that an app cannot take back; nor with too much former code in the way
		for (int i = 0; i < 20 && lx_thread_others(); i++) usleep(10000);  // threads leaving after exit_group
		ok = !lx_thread_others() && !lx_gl_used && !lx_drm_used && getpriority(PRIO_PROCESS, 0) == nice;
		if (!ok) continue;
		clean();
		lx_vm_reset(0, 0);
		ok = lx_nvma < 500;
	}
	return 0;
}
