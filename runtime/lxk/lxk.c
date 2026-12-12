// lxk core: syscall entry from converted guests, dispatch, run/exit, fatal faults.
#include "lxk.h"
#include <errno.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ucontext.h>

const struct lxk_config *lxk_cfg;
char lx_exe_path[1024];
static sigjmp_buf done;
static int status;
static struct lx_thread main_thr;
struct lx_thread *lx_main_thread = &main_thr;
void lx_thread_init(struct lx_thread *t);
void lx_check_exiting(struct lx_thread *t);
struct lx_thread *lx_self(void);
void lxk_set_status(int s) { status = s; }
void lxk_exit_main(int s) { if (s >= 0) status = s; siglongjmp(done, 1); }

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

// Called by svc stubs: x16 = lx_thread*, x30 = stub return, guest x0-x8 live, guest x16/x30 at [sp], [sp+8],
// guest sp = sp + 16. Builds a struct lx_regs frame (x0-x30, sp, nzcv) on the stack, saves the SIMD registers
// the C code may clobber, calls lxk_syscall, and returns x0 with every other register restored from the frame.
void lxk_entry(void);
__asm__(
	".text\n.p2align 2\n.globl _lxk_entry\n_lxk_entry:\n"
	"  sub sp, sp, #(272 + 16*24)\n"                       // lx_regs (272) + q0-q7, q16-q31
	"  stp x0, x1, [sp, #0]\n  stp x2, x3, [sp, #16]\n  stp x4, x5, [sp, #32]\n  stp x6, x7, [sp, #48]\n"
	"  stp x8, x9, [sp, #64]\n  stp x10, x11, [sp, #80]\n  stp x12, x13, [sp, #96]\n  stp x14, x15, [sp, #112]\n"
	"  ldr x9, [sp, #(272 + 16*24)]\n  stp x9, x17, [sp, #128]\n"          // guest x16 from the stub's push
	"  stp x18, x19, [sp, #144]\n  stp x20, x21, [sp, #160]\n  stp x22, x23, [sp, #176]\n"
	"  stp x24, x25, [sp, #192]\n  stp x26, x27, [sp, #208]\n  stp x28, x29, [sp, #224]\n"
	"  ldr x9, [sp, #(272 + 16*24 + 8)]\n  str x9, [sp, #240]\n"          // guest x30
	"  add x9, sp, #(272 + 16*24 + 16)\n  str x9, [sp, #248]\n"           // guest sp
	"  mrs x9, nzcv\n  stp x9, x30, [sp, #256]\n"                         // nzcv, stub return (pad slot)
	"  add x9, sp, #272\n"
	"  stp q0, q1, [x9, #0]\n  stp q2, q3, [x9, #32]\n  stp q4, q5, [x9, #64]\n  stp q6, q7, [x9, #96]\n"
	"  stp q16, q17, [x9, #128]\n  stp q18, q19, [x9, #160]\n  stp q20, q21, [x9, #192]\n  stp q22, q23, [x9, #224]\n"
	"  stp q24, q25, [x9, #256]\n  stp q26, q27, [x9, #288]\n  stp q28, q29, [x9, #320]\n  stp q30, q31, [x9, #352]\n"
	"  mov x0, sp\n  mov x29, sp\n  bl _lxk_syscall\n  str x0, [sp, #0]\n"
	"  add x9, sp, #272\n"
	"  ldp q0, q1, [x9, #0]\n  ldp q2, q3, [x9, #32]\n  ldp q4, q5, [x9, #64]\n  ldp q6, q7, [x9, #96]\n"
	"  ldp q16, q17, [x9, #128]\n  ldp q18, q19, [x9, #160]\n  ldp q20, q21, [x9, #192]\n  ldp q22, q23, [x9, #224]\n"
	"  ldp q24, q25, [x9, #256]\n  ldp q26, q27, [x9, #288]\n  ldp q28, q29, [x9, #320]\n  ldp q30, q31, [x9, #352]\n"
	"  ldp x9, x30, [sp, #256]\n  msr nzcv, x9\n"
	"  ldp x0, x1, [sp, #0]\n  ldp x2, x3, [sp, #16]\n  ldp x4, x5, [sp, #32]\n  ldp x6, x7, [sp, #48]\n"
	"  ldp x8, x9, [sp, #64]\n  ldp x10, x11, [sp, #80]\n  ldp x12, x13, [sp, #96]\n  ldp x14, x15, [sp, #112]\n"
	"  ldr x17, [sp, #136]\n"
	"  ldp x19, x20, [sp, #152]\n  ldp x21, x22, [sp, #168]\n  ldp x23, x24, [sp, #184]\n"
	"  ldp x25, x26, [sp, #200]\n  ldp x27, x28, [sp, #216]\n  ldr x29, [sp, #232]\n"
	"  add sp, sp, #(272 + 16*24)\n  ret\n"
	".globl _lxk_enter\n_lxk_enter:\n  mov sp, x0\n  mov x16, x1\n"
	"  mov x0, #0\n  mov x1, #0\n  mov x2, #0\n  mov x3, #0\n  mov x29, #0\n  mov x30, #0\n  br x16\n");
_Static_assert(sizeof(struct lx_regs) == 272, "frame");
void lxk_enter(uint64_t sp, uint64_t pc);

void lxk_fatal_signal(int sig) {
	status = -1000 - sig;
	siglongjmp(done, 1);
}

static const char *NAMES[] = {
	[17] = "getcwd", [23] = "dup", [24] = "dup3", [25] = "fcntl", [29] = "ioctl", [34] = "mkdirat", [35] = "unlinkat",
	[36] = "symlinkat", [37] = "linkat", [38] = "renameat", [46] = "ftruncate", [48] = "faccessat", [49] = "chdir",
	[50] = "fchdir", [52] = "fchmod", [53] = "fchmodat", [56] = "openat", [57] = "close", [59] = "pipe2",
	[61] = "getdents64", [62] = "lseek", [63] = "read", [64] = "write", [65] = "readv", [66] = "writev",
	[67] = "pread64", [68] = "pwrite64", [73] = "ppoll", [78] = "readlinkat", [79] = "newfstatat", [80] = "fstat",
	[88] = "utimensat", [93] = "exit", [94] = "exit_group", [96] = "set_tid_address", [98] = "futex", [99] = "set_robust_list",
	[101] = "nanosleep", [113] = "clock_gettime", [115] = "clock_nanosleep", [123] = "sched_getaffinity",
	[129] = "kill", [131] = "tgkill", [134] = "rt_sigaction", [135] = "rt_sigprocmask", [160] = "uname",
	[166] = "umask", [167] = "prctl", [172] = "getpid", [178] = "gettid", [214] = "brk", [215] = "munmap",
	[220] = "clone", [221] = "execve", [222] = "mmap", [226] = "mprotect", [233] = "madvise", [260] = "wait4",
	[261] = "prlimit64", [278] = "getrandom", [291] = "statx",
};

long lxk_syscall(struct lx_regs *r) {
	long nr = (long)r->x[8], v;
	int h = 0;
	lx_check_exiting(lx_self());
	v = sys_thread(nr, r, &h);
	if (!h) v = sys_fs(nr, r, &h);
	if (!h) v = sys_mem(nr, r, &h);
	if (!h) v = sys_misc(nr, r, &h);
	if (!h) v = -38;
	if (lxk_cfg->strace || !h) {
		const char *n = nr >= 0 && (size_t)nr < sizeof NAMES / sizeof *NAMES && NAMES[nr] ? NAMES[nr] : "?";
		LOG("[lxk] %s(%ld)(%#llx, %#llx, %#llx, %#llx) = %ld%s", n, nr, (unsigned long long)r->x[0],
		    (unsigned long long)r->x[1], (unsigned long long)r->x[2], (unsigned long long)r->x[3], v,
		    h ? "" : " (unimplemented)");
	}
	return v;
}

static void on_fault(int sig, siginfo_t *si, void *ucv) {
	ucontext_t *uc = ucv;
	struct lx_thread *t = pthread_getspecific(LX_IOS_TSD_SLOT);
	LOG("[lxk] guest fault: signal %d at %p, tid %d, pc %#llx lr %#llx sp %#llx x0 %#llx x1 %#llx", sig, si->si_addr,
	    t ? t->tid : -1, (unsigned long long)uc->uc_mcontext->__ss.__pc, (unsigned long long)uc->uc_mcontext->__ss.__lr,
	    (unsigned long long)uc->uc_mcontext->__ss.__sp, (unsigned long long)uc->uc_mcontext->__ss.__x[0],
	    (unsigned long long)uc->uc_mcontext->__ss.__x[1]);
	lxk_fatal_signal(sig);
}

void lx_fs_init(void);

int lxk_run(const struct lxk_config *cfg, char *const argv[], char *const envp[]) {
	lxk_cfg = cfg;
	lx_fs_init();
	pthread_key_t key = LX_IOS_TSD_SLOT;
	memset(&main_thr, 0, sizeof main_thr);
	main_thr.syscall = (uint64_t)lxk_entry;
	lx_thread_init(&main_thr);
	if (pthread_setspecific(key, &main_thr)) { LOG("[lxk] TSD slot %d not claimed", LX_IOS_TSD_SLOT); return -1; }
	uint64_t entry, sp;
	snprintf(lx_exe_path, sizeof lx_exe_path, "%s", argv[0]);
	int e = lx_load(argv[0], argv, envp, &entry, &sp);
	if (e) { LOG("[lxk] load %s: error %d", argv[0], e); return -1; }

	static uint8_t altstk[64 << 10];
	stack_t as = {.ss_sp = altstk, .ss_size = sizeof altstk};
	sigaltstack(&as, NULL);
	struct sigaction sa = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK}, old[4];
	int sigs[4] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE};
	for (int i = 0; i < 4; i++) sigaction(sigs[i], &sa, &old[i]);
	signal(SIGPIPE, SIG_IGN);  // EPIPE to the guest instead
	status = -1;
	if (!sigsetjmp(done, 1)) lxk_enter(sp, entry);
	for (int i = 0; i < 4; i++) sigaction(sigs[i], &old[i], NULL);
	return status;
}
